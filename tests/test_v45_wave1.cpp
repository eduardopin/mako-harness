#include "daemon/daemon_client.hpp"
#include "daemon/daemon_rss.hpp"
#include "daemon/mako_daemon.hpp"
#include "harness/agent_loop.hpp"
#include "harness/diagnostics.hpp"
#include "harness/harness_compare.hpp"
#include "harness/loop_guard.hpp"
#include "harness/platform.hpp"
#include "storage/mako_store.hpp"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
using namespace wh;
int checks = 0, failures = 0;
#define CHECK(expr) do { ++checks; if (!(expr)) { ++failures; \
    std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #expr "\n"; } } while (0)

std::string read_file(const fs::path& p) {
    std::ifstream in(p);
    return {std::istreambuf_iterator<char>(in), {}};
}

IsolatedProcessResult cli(const fs::path& root, const std::vector<std::string>& args) {
    return run_process_isolated(fs::absolute("./mako").string(), args, root.string(),
                                {{"HOME", root.string()}, {"XDG_STATE_HOME", root.string()}}, {}, "");
}

void diagnostics() {
    auto check = [](const std::string& text, std::string_view file, int line, std::string_view message) {
        const auto items = extract_error_diagnostics(text);
        CHECK(items.size() == 1);
        if (items.empty()) return;
        CHECK(items[0].file == file && items[0].line == static_cast<uint32_t>(line));
        CHECK(items[0].message.find(message) != std::string::npos);
    };
    check("src/a.cc:7:9: error: missing token\nsrc/a.cc:7:4: error: missing token\n",
          "src/a.cc", 7, "missing token");
    check("\033[31mfoo.c:22:1: fatal error: header missing\033[0m", "foo.c", 22, "header missing");
    check("test.cpp:32: undefined reference to 'foo'", "test.cpp", 32, "foo");
    check("/usr/bin/ld: app.o:(.text+0x4): undefined reference to 'bar'", "app.o", 0, "bar");
    check("Traceback (most recent call last):\n  File \"outer.py\", line 3, in outer\n"
          "  File \"my file.py\", line 18, in foo\n    run()\nValueError: skipped\n",
          "my file.py", 18, "ValueError: skipped");
    check("error[E0308]: mismatched types\n --> src/main.rs:6:8\n  |\n",
          "src/main.rs", 6, "error[E0308]");
    check("hello.go:15: undefined: Println", "hello.go", 15, "undefined: Println");
    check("FAIL src/test.ts\nAssertionError: bad value\n    at fn (src/test.ts:55:9)",
          "src/test.ts", 55, "bad value");
    check("FAIL test.js\nError: no result\n", "test.js", 0, "no result");
    check("Error: no result\n    at /app/main.js:4:11", "/app/main.js", 4, "no result");
    check("2: [FAIL] unexpected size (tests/test_x.cpp:17)", "tests/test_x.cpp", 17, "unexpected size");
    check("[FAIL] lib/test.cpp:37: expected true", "lib/test.cpp", 37, "expected true");
    std::string errors = "foo.c:1:2: error: bad\nbar.c:5:2: error: bad";
    auto one = extract_error_diagnostics(errors, 1);
    CHECK(one.size() == 1 && one[0].column == 2);
    const auto block = format_error_diagnostics_block(one);
    CHECK(block.starts_with("[ERROR_DIAGNOSTICS]\nfoo.c:1: error: bad\n"));
    CHECK(format_error_diagnostics_block(extract_error_diagnostics(errors, 10, block.size())) == block);
    CHECK(extract_error_diagnostics(errors, 10, block.size() - 1).empty());
    CHECK(extract_error_diagnostics(errors, 0).empty());
    CHECK(extract_error_diagnostics("foo.cpp:1:2: warning: info\n[PASS] ok").empty());
    CHECK(extract_error_diagnostics(std::string(500000, ':') + std::string(200000, '8')).empty());
}

ToolCall shell(const std::string& cmd) {
    return {"run", "run_command", "{\"cmd\":" + Json::escape(cmd) + "}"};
}

HarnessConfig test_config(const fs::path& root) {
    HarnessConfig cfg;
    cfg.workspace_dir = root.string();
    cfg.provider = "mock";
    cfg.safety_mode = SafetyMode::AutoWorktree;
    cfg.execution_mode = AgentExecutionMode::Auto;
    return cfg;
}

void ingestion(const fs::path& root) {
    for (int mode : {0, 1, 2, 3}) {
        auto cfg = test_config(root);
        cfg.prune_threshold_tokens = mode == 1 ? 5 : 10000;
        std::string data;
        if (mode == 0 || mode == 3)
            for (int i = 0; i < 100; ++i) data += "ordinary build output\n";
        if (mode == 2) data += std::string(2500, 'a') + "\n";
        data += "src/broken.go:123: unknown symbol\n";
        if (mode == 0 || mode == 3)
            for (int i = 0; i < 100; ++i) data += "more output\n";
        std::ofstream(root / "build.log") << data;
        auto mock = std::make_shared<MockProvider>();
        mock->enqueue_tool_calls({shell(mode == 3 ? "cat build.log" : "cat build.log; exit 1")});
        mock->enqueue_text("Done");
        AgentEngine engine(cfg, mock);
        auto res = engine.run_turn("Check build log");
        CHECK(res.ok && mock->call_count() == 2);
        if (mock->call_count() != 2) continue;
        const auto& msg = mock->recorded_requests()[1].back();
        CHECK(msg.role == Role::Tool);
        if (mode == 3) {
            CHECK(msg.content.find("[ERROR_DIAGNOSTICS]") == std::string::npos);
            continue;
        }
        CHECK(msg.content.starts_with("[ERROR_DIAGNOSTICS]\nsrc/broken.go:123: unknown symbol"));
        CHECK(msg.content.find("[ERROR_DIAGNOSTICS]", 1) == std::string::npos);
        if (mode != 2) {
            CHECK(msg.pruned && !msg.artifact_id.empty());
            CHECK(read_file(root / ".mako/artifacts" / (msg.artifact_id + ".txt")) == data);
        } else CHECK(!msg.pruned);
    }
}

void loop_guard(const fs::path& root) {
    LoopGuard guard;
    const auto a = shell("exit 1");
    ToolCall b{"other", "run_command", R"({ "cmd" : "exit 1" })"};
    auto observe = [&](const ToolCall& c, int code) {
        guard.observe_round({c});
        return guard.observe_result(c, "varies " + std::to_string(code), code);
    };
    observe(a, 1);
    observe(b, 2);
    CHECK(!guard.repeated_failure_wrapup());
    CHECK(observe(a, 3).find("3 vezes consecutivas") != std::string::npos);
    CHECK(guard.repeated_failure_wrapup());
    observe({"x", "edit_file", "{}"}, 0);
    CHECK(!guard.repeated_failure_wrapup());
    observe(a, 1);
    observe(a, 1);
    observe({"w", "write_file", "{}"}, 0);
    observe(a, 1);
    CHECK(!guard.repeated_failure_wrapup());
    observe(a, 0);
    observe(a, 1);
    observe(shell("exit 2"), 1);
    CHECK(!guard.repeated_failure_wrapup());

    for (auto cmd : {"sleep 1", "wait 12", "gh run watch 1", "kubectl rollout status deployment/api",
                     "docker wait builder", "sleep 2 && tail -n 2 build.log"}) {
        CHECK(is_poll_shell_command(cmd));
        LoopGuard poll;
        const auto c = shell(cmd);
        for (uint32_t round = 1; round <= LoopGuard::kMaxPollRounds; ++round) {
            auto v = poll.observe_round({c});
            CHECK(v.force_wrapup == (round == LoopGuard::kMaxPollRounds));
            const std::string output = std::string(cmd).starts_with("gh") ? std::to_string(round) : "";
            CHECK(poll.observe_result(c, output, 0).empty() && !poll.identical_wrapup());
        }
    }
    CHECK(!is_poll_shell_command("sleep 1; touch file"));
    CHECK(!is_poll_shell_command("echo 'docker wait abc'"));
    CHECK(!is_poll_shell_command("gh run watcher"));
    for (bool waiting : {false, true}) {
        auto mock = std::make_shared<MockProvider>();
        const int count = waiting ? 12 : 3;
        for (int i = 0; i < count; ++i) mock->enqueue_tool_calls({shell(waiting ? "sleep 0" : "exit 1")});
        mock->enqueue_text("Stopped");
        AgentEngine engine(test_config(root), mock);
        const auto res = engine.run_turn("Check");
        CHECK(res.ok && res.stop_reason == TurnStopReason::LoopGuardWrapup);
        CHECK(res.tool_calls_executed == static_cast<unsigned>(count));
        if (mock->call_count() == static_cast<unsigned>(count + 1)) {
            const auto& last = mock->recorded_requests().back().back();
            CHECK(last.content.find(waiting ? "12 rodadas" : "3 vezes") != std::string::npos);
        }
    }
}

void rss(const fs::path& root) {
    using namespace wh::daemon;
    auto sample = sample_daemon_rss(getpid(), {getpid(), -1, getpid()});
    CHECK(sample.available && sample.daemon_rss_kib > 0);
    CHECK(!sample.sampled_children && sample.total_rss_kib == sample.daemon_rss_kib);
    CHECK(!sample_daemon_rss(-1, {}).available);
    auto frame = make_status_res(1, getpid(), 5, 1, 2, 1, sample);
    CHECK(frame.get("type").as_str() == "status.res" && frame.get("rss_available").as_bool());
    CHECK(frame.get("rss_per_pane_kib").as_int() == static_cast<int64_t>(sample.total_rss_kib / 2));
    CHECK(!make_status_res(1, 1, 1, 1, 0, 1).get("rss_available").as_bool());

    DaemonConfig cfg;
    cfg.socket_path = (root / "daemon/mako.sock").string();
    cfg.enable_store = cfg.handle_signals = false;
    MakoDaemon daemon(cfg);
    std::string err;
    CHECK(daemon.start(&err));
    if (!daemon.is_started()) return;
    std::thread reactor([&] { daemon.run(); });
    DaemonClient client;
    CHECK(client.connect(cfg.socket_path, "rss-test", 80, 24, nullptr, &err));
    std::string space, pane;
    int pid = -1;
    CHECK(client.create_space("test", root.string(), "test", space, &err));
    CHECK(client.create_pane(space, "rss", {"/bin/sh"}, root.string(), 80, 24, {}, pane, pid, &err));
    CHECK(client.send_input(pane, "echo ready\n", &err));
    bool ready = false;
    for (int i = 0; i < 20 && !ready; ++i) {
        client.poll_events(50, [&](const DaemonEvent& event) {
            if (event.data.find("ready") != std::string::npos) ready = true;
        });
    }
    const auto live = sample_daemon_rss(getpid(), {pid, pid, getpid(), -1});
    CHECK(live.sampled_children == 1 && live.children_rss_kib > 0);
    CHECK(live.total_rss_kib == live.daemon_rss_kib + live.children_rss_kib);
    StatusInfo info, next;
    CHECK(client.get_status(info, &err) && info.rss_available && info.daemon_rss_kib > 0);
    CHECK(info.panes == 1 && info.children_rss_kib > 0);
    CHECK(info.rss_per_pane_kib == info.daemon_rss_kib + info.children_rss_kib);
    CHECK(client.get_status(next, &err) && next.daemon_rss_kib == info.daemon_rss_kib);
    client.disconnect();
    daemon.request_stop();
    reactor.join();
    daemon.stop();
}

void costs(const fs::path& root) {
    using namespace wh::storage;
    const auto db = (root / "costs.db").string();
    MakoStore store;
    CHECK(store.open(db));
    UsageStats u{1000, 200, 20};
    u.billed_usd = provider_billed_usd(Json::parse(R"({"cost_usd":0.123456789})"));
    CHECK(store.record_turn_cost("a", "cloud", "gpt-4o", u));
    u.billed_usd = 0.0;
    CHECK(store.record_turn_cost("a", "cloud", "gpt-4o", u));
    u.billed_usd = provider_billed_usd(Json::parse(R"({"cost":25,"estimated_usd":42})"));
    CHECK(!u.billed_usd);
    CHECK(store.record_turn_cost("a", "cloud", "gpt-4o", u));
    const auto expected = CockpitEngine::estimate_turn_cost_usd("gpt-4o", 1000, 200, 20);
    CHECK(expected > 0 && store.summarize_costs("a").unknown_cost_tokens == 0);
    CHECK(store.record_turn_cost("b", "local", "gpt-4o", u));
    CHECK(store.record_turn_cost("b", "cloud", "unpriced", u));
    u.measured = false;
    CHECK(store.record_turn_cost("b", "cloud", "gpt-4o", u));
    u.billed_usd = -1;
    CHECK(!store.record_turn_cost("a", "cloud", "gpt-4o", u));
    auto total = store.summarize_costs();
    CHECK(total.measured_usd == 0.123456789 && total.estimated_usd == expected);
    CHECK(total.unknown_cost_tokens == 3060 && total.per_model.size() == 3);
    CHECK(total.per_model.size() == 3 && total.per_model[0].unknown_cost_tokens == 1020 &&
          total.per_model[0].measured_usd == 0.123456789 && total.per_model[0].estimated_usd == expected);
    auto stats = cli(root, {"stats", "--json", "--db", db});
    Json j;
    CHECK(stats.exit_code == 0 && Json::try_parse(stats.stdout_data, j));
    CHECK(j.get("measured_usd").as_num() == 0.123456789 && j.get("estimated_usd").as_num() == expected);
    CHECK(j.get("unknown_cost_tokens").as_int() == 3060 && j.get("per_model").as_arr().size() == 3);
    auto headless = cli(root, {"--mock", "--db", db, "--prompt", "Review files"});
    CHECK(headless.exit_code == 0);
    CHECK(store.summarize_costs().unknown_cost_tokens == 3060 + 256 + 24);
}

void compare_runs(const fs::path& root) {
    HarnessConfig a = test_config(root), b = a;
    a.model_name = "baseline";
    b.model_name = "candidate";
    int created = 0;
    auto factory = [&](const HarnessConfig& cfg) {
        ++created;
        auto mock = std::make_shared<MockProvider>();
        if (cfg.model_name == "baseline")
            mock->enqueue_tool_calls({{"ls", "list_files", R"({"path":"."})"}}, "", "", {120, 20, 15});
        mock->enqueue_text("Done", "", {50, 30, 10});
        return mock;
    };
    auto report = compare_harness_configs(a, b, "Inspect workspace", factory);
    CHECK(created == 2 && report.baseline.ok && report.candidate.ok);
    CHECK(report.baseline.rounds == 2 && report.baseline.uncached_tokens == 145);
    CHECK(report.baseline.cached_tokens == 50 && report.candidate.cached_tokens == 30);
    CHECK(report.winner == "candidate" && report.candidate.uncached_tokens == 30);
    CHECK(report.candidate.wall_ms >= 0 && report.candidate.stop_reason == "Completed");
    CHECK(compare_harness_configs(b, b, "same", factory).winner == "tie");
    auto bad = compare_harness_configs(a, b, "test", [](const HarnessConfig& cfg) {
        auto mock = std::make_shared<MockProvider>();
        if (cfg.model_name == "candidate") mock->enqueue_error("failure");
        return mock;
    });
    CHECK(bad.winner == "baseline" && !bad.candidate.ok && bad.candidate.stop_reason == "Error");
    std::ofstream(root / "a.toml") << "[model]\nname = \"a\"\n";
    std::ofstream(root / "b.toml") << "[model]\nname = \"b\"\n";
    const auto proc = cli(root, {"harness-compare", "--baseline", "a.toml", "--candidate",
                                 "b.toml", "--prompt", "Inspect workspace", "--mock", "--json"});
    Json j;
    CHECK(proc.exit_code == 0 && Json::try_parse(proc.stdout_data, j));
    CHECK(j.get("winner").as_str() == "tie" && j.get("candidate").get("ok").as_bool());
    for (const auto* key : {"rounds", "uncached_tokens", "cached_tokens", "wall_ms", "supervisor_alerts"})
        CHECK(j.get("baseline").get(key).is_number() && j.get("candidate").get(key).is_number());
    CHECK(j.get("baseline").get("stop_reason").as_str() == "Completed");
    CHECK(cli(root, {"harness-compare", "--baseline", "missing", "--candidate", "b.toml",
                     "--prompt", "test", "--mock"}).exit_code != 0);
}

void drafts(const fs::path& root) {
    using namespace wh::storage;
    const auto db = (root / "drafts.db").string();
    MakoStore store;
    CHECK(store.open(db));
    auto append = [&](std::string role, std::string content) {
        TurnRecord t;
        t.session_id = "demo";
        t.role = role;
        t.content = content;
        CHECK(store.append_turn(t));
    };
    append("user", "Repair parser\nAPI_KEY=private-value");
    append("assistant", "[FAIL] noise");
    append("assistant", "   \nRead input\nAuthorization: Bearer private-value\n"
                        "sk-test-private-value\n{\"token\":\"private-value\"}\n"
                        "-----BEGIN PRIVATE KEY-----\nprivate-value\n-----END PRIVATE KEY-----");
    append("tool", "untrusted tool output");
    append("assistant", "Verify with tests\n[PASS] tests passed");
    const auto out = root / "draft-output";
    auto draft = crystallize_session_draft(store, "demo", "repair-parser", out);
    CHECK(draft.ok && draft.path == out / "repair-parser/SKILL.md");
    auto body = read_file(draft.path);
    CHECK(body.starts_with("---\nname: repair-parser\nstatus: draft\nreview_required: true\n---\n"));
    for (const char* marker : {"## Goal", "## Steps", "## Verification", "Repair parser", "Read input", "<REDACTED>"})
        CHECK(body.find(marker) != std::string::npos);
    for (const char* marker : {"noise", "private-value", "untrusted tool output", "sk-test-"})
        CHECK(body.find(marker) == std::string::npos);
    CHECK(!crystallize_session_draft(store, "demo", "repair-parser", out).ok);
    for (auto slug : {"../evil", ".", "a/b", "..", "a\\b", "", "a b", "foo\nstatus: active"})
        CHECK(!crystallize_session_draft(store, "demo", slug, out).ok);
    CHECK(!crystallize_session_draft(store, "missing", "x", out).ok);
    CHECK(!crystallize_session_draft(store, "demo", "x", root / ".mako/skills").ok);
    fs::create_directory_symlink(root, out / "redirect");
    CHECK(!crystallize_session_draft(store, "demo", "redirect", out).ok);
    fs::create_directories(out / "linked");
    fs::create_symlink(root / "other", out / "linked/SKILL.md");
    CHECK(!crystallize_session_draft(store, "demo", "linked", out).ok && !fs::exists(root / "other"));
    CHECK(cli(root, {"skill", "crystallize", "--db", db, "--name", "demo"}).exit_code == 0);
    CHECK(fs::exists(root / ".mako/skills-drafts/demo/SKILL.md") && !fs::exists(root / ".mako/skills"));
    CHECK(cli(root, {"skill", "crystallize", "--session", "demo", "--name", "../evil", "--db", db}).exit_code != 0);
}
} // namespace

int main() {
    char tmp[] = "/tmp/mako-wave1-XXXXXX";
    if (!::mkdtemp(tmp)) return 1;
    const fs::path root(tmp);
    ::setenv("HOME", tmp, 1);
    diagnostics();
    ingestion(root);
    loop_guard(root);
    rss(root);
    costs(root);
    compare_runs(root);
    drafts(root);
    fs::remove_all(root);
    std::cout << "Wave 1: " << checks - failures << "/" << checks << " passed, " << failures << " failures\n";
    return failures ? 1 : 0;
}
