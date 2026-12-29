#include "harness/goal_runner.hpp"
#include "harness/policy_rules.hpp"
#include "storage/mako_store.hpp"
#include "loopback_mock_openai.hpp"

#include <barrier>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
using namespace wh;
using namespace wh::storage;
int checks = 0, failures = 0;
#define CHECK(expr) do { ++checks; if (!(expr)) { ++failures; \
    std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #expr "\n"; } } while (0)

std::string read(const fs::path& p) {
    std::ifstream file(p);
    return {std::istreambuf_iterator<char>(file), {}};
}

HarnessConfig config(const fs::path& ws) {
    fs::create_directories(ws);
    HarnessConfig cfg;
    cfg.provider = "mock";
    cfg.workspace_dir = ws.string();
    cfg.execution_mode = AgentExecutionMode::Auto;
    return cfg;
}

HookOutcome rewrite(std::string json) {
    HookOutcome out{HookAction::Rewrite};
    out.rewritten_args_json = std::move(json);
    return out;
}

HookRunner rewrites(const std::string& json) {
    HookRunner hooks;
    hooks.register_inproc_hook("pre_tool", [json](auto&, auto&, auto&) { return rewrite(json); });
    return hooks;
}

void policies(const fs::path& root) {
    fs::create_directories(root / "secrets");
    fs::create_directories(root / "migrations");
    std::ofstream(root / ".env") << "private";
    std::ofstream(root / "secrets/prod.key") << "private";
    std::ofstream(root / "migrations/a.sql") << "select 1";
    fs::create_directory_symlink(root / "secrets", root / "alias");
    std::ofstream(root / "warp-harness.toml") << R"toml(
[policy]
path_deny = [".env*", "secrets/**",
             "*.pem", 'key#1', ]
path_ask = ["migrations/**", ".env*"]
command_deny = ["terraform apply*", "docker push"]
command_ask = ["kubectl delete*", "terraform apply*"]
command_allow = ["*"]
[[policy.path_rules]]
pattern = "private/**"
action = "deny"
[[policy.path_rules]]
action = "ask"
glob = "review/**"
[[policy.path_rules]]
pattern = ".env"
action = "allow"
)toml";
    auto cfg = load_harness_config_file((root / "warp-harness.toml").string());
    cfg.workspace_dir = root.string();
    CHECK(cfg.sandbox_enabled);
    const PolicyRulesEngine rules(cfg);
    for (const auto& name : {".env", ".env.dev", "dir/../.env", "secrets/prod.key", "keys/id.pem",
                              "secrets/inner/name", "alias/prod.key", "private/data", "key#1"})
        CHECK(rules.evaluate("read_file", name, "") == PolicyDecision::Deny);
    CHECK(rules.evaluate("read_file", (root / "secrets/prod.key").string(), "") == PolicyDecision::Deny);
    CHECK(rules.evaluate("read_file", "review/t", "") == PolicyDecision::Ask);
    CHECK(rules.evaluate("read_file", "src/main.cpp", "") == PolicyDecision::Allow);
    CHECK(rules.evaluate("run_command", "", "docker push image") == PolicyDecision::Deny);
    CHECK(rules.evaluate("run_command", "", "  terraform   apply -auto-approve") == PolicyDecision::Deny);
    CHECK(rules.evaluate("run_command", "", "cd src && env X=1 /bin/terraform apply") == PolicyDecision::Deny);
    CHECK(rules.evaluate("run_command", "", "sh -c 'terraform apply'") == PolicyDecision::Deny);
    CHECK(rules.evaluate("run_command", "", "echo terraform apply") == PolicyDecision::Allow);
    CHECK(rules.evaluate("run_command", "", "kubectl delete pod") == PolicyDecision::Ask);
    ToolRegistry registry(cfg);
    SafetyPolicy safety(cfg);
    int prompts = 0;
    ToolRegistry::ApprovalFn approve = [&](const ApprovalRequest& r) {
        ++prompts;
        CHECK(r.target == "migrations/a.sql");
        return ApprovalDecision::AllowOnce;
    };
    CHECK(registry.execute({"a", "read_file", R"({"path":".env"})"}, &safety, nullptr, false,
                           nullptr, &approve).exit_code == 2);
    CHECK(prompts == 0);
    CHECK(registry.execute({"b", "read_file", R"({"file":"secrets/prod.key"})"}).exit_code == 2);
    CHECK(registry.execute({"c", "run_command", R"({"command":"terraform apply"})"}).exit_code == 2);
    CHECK(registry.execute({"d", "run_command", R"({"cmd":"kubectl delete pod"})"}).exit_code == 3);
    CHECK(registry.execute({"e", "run_command", R"({"cmd":"env rm -rf /tmp/x"})"}).exit_code == 3);
    ToolCall ask{"f", "read_file", R"({"file_path":"migrations/a.sql"})"};
    CHECK(registry.execute(ask, &safety).exit_code == 3);
    std::set<std::string> cached{"read_file"};
    CHECK(registry.execute(ask, &safety, nullptr, false, nullptr, &approve, &cached).exit_code == 0);
    CHECK(prompts == 1);
    auto restricted = rewrites(R"({"path":".env"})");
    CHECK(registry.execute(ask, &safety, &restricted, false, nullptr, &approve).exit_code == 2);
    CHECK(prompts == 1);
}

void hook_tests(const fs::path& root) {
    auto cfg = config(root);
    std::ofstream(root / "a.txt") << "original";
    std::ofstream(root / "b.txt") << "effective";
    std::ofstream(root.parent_path() / "outside.txt") << "outside";
    fs::create_symlink(root.parent_path() / "outside.txt", root / "link");
    ToolRegistry reg(cfg);
    SafetyPolicy policy(cfg);
    const ToolCall call{"read", "read_file", R"({"path":"a.txt","token":"original-secret"})"};
    auto hooks = rewrites(R"({"path":"b.txt","api_key":"effective-secret"})");
    const auto audit_file = root / "audit";
    FILE* audit = std::fopen(audit_file.c_str(), "w");
    const int saved = ::dup(STDERR_FILENO);
    if (!audit || saved < 0 || ::dup2(fileno(audit), STDERR_FILENO) < 0) {
        CHECK(false);
        return;
    }
    const auto result = reg.execute(call, &policy, &hooks);
    std::fflush(stderr);
    ::dup2(saved, STDERR_FILENO);
    ::close(saved);
    std::fclose(audit);
    const auto log = read(audit_file);
    CHECK(result.exit_code == 0 && result.output.find("effective") != std::string::npos);
    CHECK(log.find("[hook-rewrite] tool=read_file original=sha256:") != std::string::npos);
    CHECK(log.find(" effective=sha256:") != std::string::npos && log.find("secret") == std::string::npos);

    for (auto args : {R"({"path":"../outside.txt"})", R"({"file_path":"link"})", "[1]", "null", "", "{bad"}) {
        auto bad = rewrites(args);
        CHECK(reg.execute(call, nullptr, &bad).exit_code == 2);
    }
    auto shell = rewrites(R"({"command":"env rm -rf /tmp/x"})");
    ToolCall safe{"shell", "run_command", R"({"cmd":"echo ok"})"};
    CHECK(reg.execute(safe, &policy, &shell).exit_code == 3);
    auto normal = rewrites(R"({"cmd":"echo effective"})");
    int prompts = 0;
    ToolRegistry::ApprovalFn approve = [&](const ApprovalRequest& req) {
        ++prompts;
        CHECK(req.target == "echo effective" && req.tool_call_id == safe.id);
        CHECK(req.arguments_json == R"({"cmd":"echo effective"})");
        return ApprovalDecision::AllowOnce;
    };
    std::set<std::string> cached{"run_command"};
    auto executed = reg.execute(safe, &policy, &normal, false, nullptr, &approve, &cached, AgentExecutionMode::Manual);
    CHECK(executed.exit_code == 0 && executed.output == "effective\n" && prompts == 1);
    reg.set_security_mode(SecurityMode::Restricted);
    CHECK(reg.execute(safe, &policy, &normal, false, nullptr, &approve).exit_code == 2 && prompts == 1);
    reg.set_security_mode(SecurityMode::Standard);

    int attempts = 0;
    hooks.register_inproc_hook("pre_tool", [&](auto&, auto&, const Json& args) {
        ++attempts;
        CHECK(args.get("path").as_str() == "b.txt");
        return rewrite(R"({"path":"a.txt"})");
    });
    CHECK(reg.execute(call, &policy, &hooks).exit_code == 2 && attempts == 1);
    HookRunner veto;
    veto.register_inproc_hook("pre_tool", [](auto&, auto&, auto&) { return HookOutcome{HookAction::Block}; });
    veto.register_inproc_hook("pre_tool", [&](auto&, auto&, auto&) { ++attempts; return rewrite("{}"); });
    CHECK(reg.execute(call, &policy, &veto).exit_code == 2 && attempts == 1);
    auto chained = rewrites(R"({"path":"b.txt"})");
    chained.set_pre_tool_hook(R"(echo '{"decision":"deny"}')");
    CHECK(reg.execute(call, &policy, &chained).exit_code == 2);
    HookRunner external;
    external.set_pre_tool_hook(R"(echo '{"decision":"rewrite","arguments":{"path":"b.txt"}}')");
    CHECK(reg.execute(call, &policy, &external).output.find("effective") != std::string::npos);
    external.set_pre_tool_hook(R"(echo '{"decision":"rewrite","arguments":[]}' )");
    CHECK(reg.execute(call, &policy, &external).exit_code == 2);
    external.set_pre_tool_hook(R"(echo '{"decision":"rewrite","arguments":bad}')");
    CHECK(reg.execute(call, &policy, &external).exit_code == 2);
    external.set_pre_tool_hook(R"(echo '{"decision":"rewrite","tool":"run_command","arguments":{"cmd":"echo bad"}}')");
    CHECK(reg.execute(call, &policy, &external).exit_code == 2);
}

void spending(const fs::path& root) {
    using Outcome = GoalSpendOutcome;
    MakoStore first, second;
    GoalSpendResult spend;
    CHECK(first.record_goal_spend("goal", 1, 0, &spend) == Outcome::DbError && !spend.found);
    auto path = (root / "budget.db").string();
    CHECK(first.open(path) && second.open(path));
    CHECK(first.record_goal_spend("missing", 0, 0) == Outcome::DbError);
    GoalRecord goal;
    goal.id = "goal";
    goal.max_tokens = 10;
    goal.max_usd = 0.25;
    goal.max_wall_sec = 5;
    goal.started_ms = 10000;
    CHECK(first.create_goal(goal));
    CHECK(first.record_goal_spend(goal.id, -1, 0) == Outcome::DbError);
    CHECK(first.record_goal_spend(goal.id, 0, std::numeric_limits<double>::quiet_NaN()) == Outcome::DbError);
    CHECK(first.record_goal_spend(goal.id, 10, 0.25, &spend, 14999) == Outcome::Ok);
    CHECK(first.record_goal_spend(goal.id, 1, 0.01, &spend, 15000) == Outcome::BudgetExceeded);
    CHECK(spend.tokens_exceeded && spend.usd_exceeded && spend.wall_exceeded);
    auto stored = second.get_goal(goal.id);
    CHECK(stored && stored->status == "budget_exceeded" && stored->used_tokens == 10 && stored->used_usd == 0.25);
    CHECK(second.record_goal_spend(goal.id, 0, 0, &spend, 14999) == Outcome::BudgetExceeded);

    goal.id = "concurrent";
    goal.max_wall_sec = 0;
    CHECK(first.create_goal(goal));
    std::barrier start(2);
    Outcome other = Outcome::DbError;
    std::thread worker([&] { start.arrive_and_wait(); other = second.record_goal_spend(goal.id, 6, .1); });
    start.arrive_and_wait();
    const auto one = first.record_goal_spend(goal.id, 6, .1);
    worker.join();
    CHECK((one == Outcome::Ok && other == Outcome::BudgetExceeded) ||
          (one == Outcome::BudgetExceeded && other == Outcome::Ok));
    stored = first.get_goal(goal.id);
    CHECK(stored && stored->used_tokens == 6 && stored->used_usd == .1);
}

const std::string verify = "python3 -c 'import app; assert app.add(2,3)==5'";
const std::string broken = "def add(a,b): return a-b\n";
const std::string wrong = R"({"path":"app.py","target":"a-b","replacement":"a*b"})";
const std::string fix = R"({"path":"app.py","target":"a*b","replacement":"a+b"})";

void goals(const fs::path& root) {
    const auto cfg = config(root);
    MakoStore store;
    CHECK(store.open(":memory:"));
    std::ofstream(root / "app.py") << broken;
    auto mock = std::make_shared<MockProvider>();
    UsageStats usage;
    usage.prompt_tokens = 25;
    usage.cached_tokens = 10;
    usage.completion_tokens = 5;
    usage.billed_usd = 0.01;
    mock->enqueue_tool_calls({{"wrong", "edit_file", wrong}}, "", "", usage);
    mock->enqueue_text("Done", "", usage);
    mock->enqueue_tool_calls({{"fix", "edit_file", fix}}, "", "", usage);
    mock->enqueue_text("Done", "", usage);
    AgentEngine engine(cfg, mock);
    GoalOptions opts{"Fix app.py", verify};
    opts.max_usd = .05;
    opts.max_wall_sec = 10;
    engine.hooks().register_inproc_hook("pre_tool", [&](auto&, auto&, auto&) {
        opts.verify = "false"; // caller mutations cannot replace the snapshotted command
        return HookOutcome{};
    });
    auto result = run_goal(engine, store, opts);
    if (!result.passed()) std::cerr << result.reason << '\n';
    CHECK(result.passed() && result.verify_attempts == 2 && mock->call_count() == 4);
    CHECK(result.tokens == 120 && result.usd == .04 && !result.unknown_cost);
    auto stored = store.get_goal(result.id);
    CHECK(stored && stored->used_tokens == 120 && stored->status == "passed");
    if (mock->recorded_requests().size() >= 3) {
        const auto& prompt = mock->recorded_requests()[2].back().content;
        CHECK(prompt.find("[ERROR_DIAGNOSTICS]") != std::string::npos);
        CHECK(prompt.find("AssertionError") != std::string::npos);
    }
    CHECK(read(root / "app.py") == "def add(a,b): return a+b\n");

    auto sandbox = run_goal_verifier(cfg, "python3 -c 'print(\"x\"*100000)'");
    CHECK(sandbox.sandbox_applied && sandbox.landlock_abi >= 1 && sandbox.seccomp_applied && !sandbox.fallback_used);
    CHECK(sandbox.exit_code == 0 && sandbox.stdout_output.size() == 65536);
    CHECK(run_goal_verifier(cfg, "cat ../outside.txt").exit_code != 0);
    CHECK(run_goal_verifier(cfg, "touch expired", std::chrono::steady_clock::now()).timed_out);
    CHECK(!fs::exists(root / "expired"));

    // Mandatory sandbox invariant: --no-sandbox must never bypass Landlock + Seccomp on --goal-verify.
    auto unsandboxed = cfg;
    unsandboxed.sandbox_enabled = false;
    auto blocked_verifier = run_goal_verifier(unsandboxed, "touch unsandboxed_ran");
    CHECK(blocked_verifier.exit_code == 126);
    CHECK(blocked_verifier.error.find("--no-sandbox") != std::string::npos);
    CHECK(!fs::exists(root / "unsandboxed_ran"));
    auto no_sandbox_provider = std::make_shared<MockProvider>();
    AgentEngine no_sandbox_engine(unsandboxed, no_sandbox_provider);
    auto refused_goal = run_goal(no_sandbox_engine, store, GoalOptions{"Should refuse", "true"});
    CHECK(refused_goal.stop_reason == TurnStopReason::Error);
    CHECK(refused_goal.reason.find("--no-sandbox") != std::string::npos);
    CHECK(no_sandbox_provider->call_count() == 0 && refused_goal.verify_attempts == 0);

    // Exhaustion within a multi-request turn must stop before even the first proposed write.
    const ToolCall write{"write", "write_file", R"({"path":"blocked","content":"no"})"};
    for (const auto& cap : {"tokens_exceeded", "usd_exceeded", "unknown cost under --max-usd cap"}) {
        auto provider = std::make_shared<MockProvider>();
        AgentEngine limited(cfg, provider);
        GoalOptions limits{"Try to write", "touch should_not_verify"};
        UsageStats bill = usage;
        if (std::string(cap) == "tokens_exceeded") {
            limits.max_tokens = 100000;
            bill.prompt_tokens = 100000;
        } else {
            limits.max_usd = .05;
            if (std::string(cap) == "usd_exceeded") bill.billed_usd = .06;
            else bill.billed_usd.reset();
        }
        provider->enqueue_tool_calls({write}, "", "", bill);
        auto stopped = run_goal(limited, store, limits);
        CHECK(stopped.stop_reason == TurnStopReason::BudgetExceeded && stopped.reason == cap);
        CHECK(provider->call_count() == 1 && stopped.verify_attempts == 0);
        auto row = store.get_goal(stopped.id);
        CHECK(row && row->status == "budget_exceeded");
        CHECK(!fs::exists(root / "blocked") && !fs::exists(root / "should_not_verify"));
    }

    auto provider = std::make_shared<MockProvider>();
    provider->enqueue_tool_calls({{"delay", "run_command", R"({"cmd":"sleep 5"})"}, write});
    AgentEngine delayed(cfg, provider);
    GoalOptions wall{"Run tools", "true"};
    wall.max_wall_sec = 1;
    auto expired = run_goal(delayed, store, wall);
    CHECK(expired.stop_reason == TurnStopReason::BudgetExceeded && expired.reason == "wall_exceeded");
    CHECK(expired.wall_ms < 4000 && !fs::exists(root / "blocked") && expired.verify_attempts == 0);
    CHECK(provider->call_count() == 1);
    MakoStore closed;
    CHECK(run_goal(delayed, closed, wall).stop_reason == TurnStopReason::Error);
}

void cli(const fs::path& root) {
    fs::create_directories(root);
    auto run = [&](std::vector<std::string> args) {
        args.insert(args.end(), {"--workspace", root.string(), "--db", ":memory:"});
        auto r = run_process_isolated(fs::absolute("./mako").string(), args, root.string(),
            {{"HOME", root.string()}, {"XDG_STATE_HOME", root.string()}}, {}, "", nullptr, 15000);
        CHECK(!r.timed_out && !r.spawn_failed);
        return r;
    };
    LoopbackMockOpenAIServer server;
    if (!server.start()) { CHECK(false); return; }
    auto invoke = [&] {
        return run({"--goal", "Fix app.py", "--goal-verify", verify, "--endpoint", server.base_url(),
                    "--model", "local-test", "--max-verify-retries", "1"});
    };
    std::ofstream(root / "app.py") << broken;
    server.enqueue({"", "first", "edit_file", R"({"path":"app.py","target":"a-b","replacement":"a+b"})"});
    server.enqueue({"Done", "", "", ""});
    auto ok = invoke();
    if (ok.exit_code != 0) std::cerr << ok.stderr_data << ok.stdout_data;
    CHECK(ok.exit_code == 0 && ok.stdout_data.find("[goal] status=PASSED") != std::string::npos);
    CHECK(ok.stdout_data.find("verify_attempts=1") != std::string::npos);
    CHECK(read(root / "app.py") == "def add(a,b): return a+b\n");
    server.clear_requests();
    std::ofstream(root / "app.py") << broken;
    server.enqueue({"", "wrong", "edit_file", wrong});
    server.enqueue({"Done", "", "", ""});
    server.enqueue({"", "fix", "edit_file", fix});
    server.enqueue({"Done", "", "", ""});
    auto retry = invoke();
    const auto requests = server.chat_requests();
    CHECK(retry.exit_code == 0 && retry.stdout_data.find("verify_attempts=2") != std::string::npos);
    CHECK(requests.size() == 4 && requests[2].body.find("[ERROR_DIAGNOSTICS]") != std::string::npos &&
          requests[2].body.find("AssertionError") != std::string::npos);
    CHECK(read(root / "app.py") == "def add(a,b): return a+b\n");
    server.stop();

    auto failure = [&](const std::string& flag, const std::string& value, const std::string& reason) {
        auto r = run({"--mock", "--goal", "check", "--goal-verify",
                      flag == "--max-wall-sec" ? "sleep 5" : "true", flag, value});
        CHECK(r.exit_code == 1 && r.stdout_data.find("[goal] status=BUDGET_EXCEEDED") != std::string::npos);
        CHECK(r.stdout_data.find("stop_reason=BudgetExceeded") != std::string::npos);
        CHECK(r.stdout_data.find(reason) != std::string::npos);
    };
    failure("--max-tokens", "1", "tokens_exceeded");
    failure("--max-usd", "0.05", "unknown cost under --max-usd cap");
    failure("--max-wall-sec", "1", "wall_exceeded");
    auto rejected = run({"--mock", "--goal", "check", "--goal-verify", "exit 7", "--max-verify-retries", "-3"});
    CHECK(rejected.exit_code == 1 && rejected.stdout_data.find("[goal] status=FAILED") != std::string::npos);
    CHECK(rejected.stdout_data.find("verify_attempts=1 reason=verifier exit=7") != std::string::npos);
    auto defaults = run({"--mock", "--goal", "check", "--goal-verify", "false"});
    CHECK(defaults.exit_code == 1 && defaults.stdout_data.find("verify_attempts=3") != std::string::npos);
    auto clamped = run({"--mock", "--goal", "check", "--goal-verify", "false", "--max-verify-retries", "99"});
    CHECK(clamped.exit_code == 1 && clamped.stdout_data.find("verify_attempts=11") != std::string::npos);
    CHECK(run({"--mock", "--goal", "check", "--goal-verify", "true", "--max-usd", "nan"}).exit_code == 1);
    CHECK(run({"--mock", "--goal", "check", "--goal-verify", "true", "--max-tokens", "2x"}).exit_code == 1);
    CHECK(run({"--mock", "--goal", "check"}).exit_code == 1);
    auto no_sb_cli = run({"--no-sandbox", "--mock", "--goal", "check", "--goal-verify", "true"});
    CHECK(no_sb_cli.exit_code == 1);
    CHECK(no_sb_cli.stdout_data.find("[goal] status=FAILED") != std::string::npos);
    CHECK(no_sb_cli.stdout_data.find("--no-sandbox") != std::string::npos);
}
} // namespace

int main() {
    char tmp[] = "/tmp/mako-wave2-XXXXXX";
    if (!::mkdtemp(tmp)) return 1;
    ::setenv("HOME", tmp, 1);
    const fs::path root(tmp);
    policies(root / "policy");
    hook_tests(root / "hooks");
    spending(root);
    goals(root / "goals");
    cli(root / "cli");
    fs::remove_all(root);
    std::cout << "Wave 2: " << checks - failures << "/" << checks << " passed, " << failures << " failures\n";
    return failures ? 1 : 0;
}
