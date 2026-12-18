// Comprehensive unit tests for Workstream R3:
//   - Inter-pane Agent Message Bus (direct, broadcast "*"/"all", inbox delivery, unread count,
//     500-message ring bound, /send & /broadcast slash parser, thread safety)
//   - Cross-Family Dual-Author Review Selector & Strictly Blind Review Prompt
//   - Paperclip Budget Governance & Pi Overseer Role Tool Permissions
//   - Opt-In Bubblewrap OS Sandbox Command Wrapper (exact argv, zero shell injection, passthrough)
//   - Opt-In Zero-Overhead OpenTelemetry / Langfuse JSONL Trace Exporter

#include "harness/agent_bus.hpp"
#include "harness/json.hpp"
#include "harness/sandbox_otel.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int g_tests_run    = 0;
int g_tests_passed = 0;
int g_tests_failed = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_tests_run;                                                                   \
        if (cond) {                                                                      \
            ++g_tests_passed;                                                            \
        } else {                                                                         \
            ++g_tests_failed;                                                            \
            std::fprintf(stderr, "[FAIL] %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, \
                         #cond);                                                         \
        }                                                                                \
    } while (0)

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const std::string& tag) {
        const auto base = std::filesystem::temp_directory_path();
        const auto uniq = std::to_string(static_cast<long long>(::getpid())) + "_" +
                          std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        path = base / ("wh_r3_" + tag + "_" + uniq);
        std::filesystem::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

bool is_lower_hex(const std::string& s) {
    if (s.empty()) return false;
    bool any_nonzero = false;
    for (unsigned char c : s) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) return false;
        if (c != '0') any_nonzero = true;
    }
    return any_nonzero;
}

std::vector<std::string> read_lines(const std::filesystem::path& p) {
    std::vector<std::string> lines;
    std::ifstream ifs(p);
    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) lines.push_back(line);
    }
    return lines;
}

// ============================================================================
// 1. Inter-Pane Agent Message Bus
// ============================================================================

void test_agent_bus_direct_and_broadcast() {
    wh::AgentBus bus;

    // Direct message p1 -> p2
    const uint64_t id1 = bus.send("p1", "p2", "review", "verifica o diff");
    CHECK(id1 == 1);
    CHECK(bus.unread_count("p2") == 1);
    CHECK(bus.unread_count("p1") == 0);
    CHECK(bus.unread_count("p3") == 0);

    // Peek without marking delivered
    const auto peeked = bus.poll_inbox("p2", false);
    CHECK(peeked.size() == 1);
    CHECK(peeked[0].id == 1);
    CHECK(peeked[0].from_pane == "p1");
    CHECK(peeked[0].to_pane == "p2");
    CHECK(peeked[0].topic == "review");
    CHECK(peeked[0].body == "verifica o diff");
    CHECK(peeked[0].timestamp_ms > 0);
    CHECK(!peeked[0].delivered);
    CHECK(bus.unread_count("p2") == 1);

    // Deliver to p2
    const auto delivered = bus.poll_inbox("p2", true);
    CHECK(delivered.size() == 1);
    CHECK(delivered[0].id == 1);
    CHECK(delivered[0].delivered);
    CHECK(bus.unread_count("p2") == 0);
    CHECK(bus.poll_inbox("p2", true).empty());

    // Broadcast "*" from p1 -> visible to p2 and p3 independently, NOT to p1
    const uint64_t id2 = bus.send("p1", "*", "sync", "pausar testes");
    const uint64_t id3 = bus.send("p1", "all", "sync", "retomar testes");
    CHECK(id2 == 2);
    CHECK(id3 == 3);
    CHECK(bus.unread_count("p1") == 0);
    CHECK(bus.unread_count("p2") == 2);
    CHECK(bus.unread_count("p3") == 2);

    // p2 polls -> p2 unread becomes 0, p3 STILL has 2 unread!
    const auto p2_bcast = bus.poll_inbox("p2", true);
    CHECK(p2_bcast.size() == 2);
    CHECK(p2_bcast[0].body == "pausar testes");
    CHECK(p2_bcast[1].body == "retomar testes");
    CHECK(bus.unread_count("p2") == 0);
    CHECK(bus.unread_count("p3") == 2);

    const auto p3_bcast = bus.poll_inbox("p3", true);
    CHECK(p3_bcast.size() == 2);
    CHECK(p3_bcast[0].id == 2);
    CHECK(p3_bcast[1].id == 3);
    CHECK(bus.unread_count("p3") == 0);

    // History returns chronological tail
    const auto h2 = bus.history(2);
    CHECK(h2.size() == 2);
    CHECK(h2[0].id == 2);
    CHECK(h2[1].id == 3);
    CHECK(bus.history(0).empty());
}

void test_agent_bus_ring_bound_and_threads() {
    wh::AgentBus bus;
    CHECK(bus.capacity() == 500u);

    // Push 620 messages -> ring retains strictly the latest 500 (IDs 121..620)
    for (int i = 1; i <= 620; ++i) {
        const uint64_t id = bus.send("p1", "p2", "tick", "msg-" + std::to_string(i));
        CHECK(id == static_cast<uint64_t>(i));
    }

    CHECK(bus.size() == 500u);
    CHECK(bus.unread_count("p2") == 500u);

    const auto all_hist = bus.history(1000);
    CHECK(all_hist.size() == 500u);
    CHECK(all_hist.front().id == 121u);
    CHECK(all_hist.front().body == "msg-121");
    CHECK(all_hist.back().id == 620u);
    CHECK(all_hist.back().body == "msg-620");

    const auto last_50 = bus.history(50);
    CHECK(last_50.size() == 50u);
    CHECK(last_50.front().id == 571u);
    CHECK(last_50.back().id == 620u);

    // Multi-threaded stress test
    wh::AgentBus mt_bus;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&mt_bus, t]() {
            for (int i = 0; i < 150; ++i) {
                mt_bus.send("p" + std::to_string(t), (i % 5 == 0) ? "*" : "p9", "mt", "payload");
            }
        });
    }
    for (auto& th : threads) th.join();
    CHECK(mt_bus.size() == 500u);
    const auto polled = mt_bus.poll_inbox("p9", true);
    CHECK(polled.size() == 500u);
    CHECK(mt_bus.unread_count("p9") == 0u);
}

void test_parse_slash_send() {
    std::string target;
    std::string body;

    CHECK(wh::parse_slash_send("/send @p2 verifica o diff", target, body));
    CHECK(target == "p2");
    CHECK(body == "verifica o diff");

    CHECK(wh::AgentBus::parse_slash_send("  /SEND   p3   rodar testes unitarios  ", target, body));
    CHECK(target == "p3");
    CHECK(body == "rodar testes unitarios");

    CHECK(wh::parse_slash_send("/broadcast pausar testes", target, body));
    CHECK(target == "*");
    CHECK(body == "pausar testes");

    CHECK(wh::parse_slash_send("/BROADCAST   sync agora  ", target, body));
    CHECK(target == "*");
    CHECK(body == "sync agora");

    // Invalid forms must fail cleanly and clear outputs
    CHECK(!wh::parse_slash_send("", target, body));
    CHECK(target.empty() && body.empty());
    CHECK(!wh::parse_slash_send("hello world", target, body));
    CHECK(!wh::parse_slash_send("/help @p2 msg", target, body));
    CHECK(!wh::parse_slash_send("/send", target, body));
    CHECK(!wh::parse_slash_send("/send @p2", target, body));
    CHECK(!wh::parse_slash_send("/send @p2    ", target, body));
    CHECK(!wh::parse_slash_send("/send @ mensagem", target, body));
    CHECK(!wh::parse_slash_send("/broadcast", target, body));
    CHECK(!wh::parse_slash_send("/broadcast    ", target, body));
}

// ============================================================================
// 2. Cross-Family Dual-Author Review Selector & Blind Review Prompt
// ============================================================================

void test_cross_family_dual_author_review() {
    wh::AccountProfile claude_cli;
    claude_cli.id             = "claude-work";
    claude_cli.kind           = wh::ProfileKind::ClaudeCli;
    claude_cli.model          = "claude-sonnet-4";
    claude_cli.detected_ready = true;

    wh::AccountProfile openrouter_claude;
    openrouter_claude.id             = "or-claude";
    openrouter_claude.kind           = wh::ProfileKind::OpenRouter;
    openrouter_claude.model          = "anthropic/claude-opus-4";
    openrouter_claude.detected_ready = true;

    wh::AccountProfile codex_cli;
    codex_cli.id             = "codex-gpt";
    codex_cli.kind           = wh::ProfileKind::CodexCli;
    codex_cli.model          = "gpt-5-codex";
    codex_cli.detected_ready = true;

    wh::AccountProfile google_gemini;
    google_gemini.id             = "gemini-pro";
    google_gemini.kind           = wh::ProfileKind::GoogleAIStudio;
    google_gemini.model          = "gemini-2.5-pro";
    google_gemini.detected_ready = true;

    wh::AccountProfile deepseek_prof;
    deepseek_prof.id             = "deepinfra-ds";
    deepseek_prof.kind           = wh::ProfileKind::DeepInfra;
    deepseek_prof.model          = "deepseek-ai/DeepSeek-V3";
    deepseek_prof.detected_ready = true;

    wh::AccountProfile qwen_prof;
    qwen_prof.id             = "or-qwen";
    qwen_prof.kind           = wh::ProfileKind::OpenRouter;
    qwen_prof.model          = "qwen/qwen2.5-coder-32b";
    qwen_prof.detected_ready = true;

    wh::AccountProfile meta_prof;
    meta_prof.id             = "or-llama";
    meta_prof.kind           = wh::ProfileKind::OpenRouter;
    meta_prof.model          = "meta-llama/Llama-3.3-70B-Instruct";
    meta_prof.detected_ready = true;

    wh::AccountProfile local_prof;
    local_prof.id             = "local-wg";
    local_prof.kind           = wh::ProfileKind::WarpGrid;
    local_prof.model          = "local-slm";
    local_prof.detected_ready = true;

    wh::AccountProfile other_prof;
    other_prof.id             = "or-mistral";
    other_prof.kind           = wh::ProfileKind::OpenRouter;
    other_prof.model          = "mistralai/mistral-large";
    other_prof.detected_ready = true;

    // Canonical model family classification
    CHECK(wh::model_family_of(claude_cli) == "anthropic");
    CHECK(wh::model_family_of(openrouter_claude) == "anthropic");
    CHECK(wh::model_family_of(codex_cli) == "openai");
    CHECK(wh::model_family_of(google_gemini) == "google");
    CHECK(wh::model_family_of(deepseek_prof) == "deepseek");
    CHECK(wh::model_family_of(qwen_prof) == "qwen");
    CHECK(wh::model_family_of(meta_prof) == "meta");
    CHECK(wh::model_family_of(local_prof) == "local");
    CHECK(wh::model_family_of(other_prof) == "other");

    // Claude author -> skips both Claude CLI and OpenRouter-Claude, picks OpenAI/Google
    {
        const auto picked = wh::select_cross_family_reviewer(
            claude_cli, {claude_cli, openrouter_claude, codex_cli, google_gemini});
        CHECK(picked.has_value());
        CHECK(picked->id == "codex-gpt");
        CHECK(wh::model_family_of(*picked) != "anthropic");
    }

    // Claude author with Codex NOT ready -> picks ready Google Gemini
    {
        wh::AccountProfile codex_offline = codex_cli;
        codex_offline.detected_ready     = false;
        const auto picked = wh::select_cross_family_reviewer(
            claude_cli, {claude_cli, openrouter_claude, codex_offline, google_gemini});
        CHECK(picked.has_value());
        CHECK(picked->id == "gemini-pro");
        CHECK(wh::model_family_of(*picked) == "google");
    }

    // Only same-family candidates ready -> NEVER self-review, returns std::nullopt gracefully
    {
        wh::AccountProfile gemini_offline = google_gemini;
        gemini_offline.detected_ready     = false;
        const auto picked = wh::select_cross_family_reviewer(
            claude_cli, {claude_cli, openrouter_claude, gemini_offline});
        CHECK(!picked.has_value());
    }

    // Empty candidate list -> std::nullopt
    CHECK(!wh::select_cross_family_reviewer(claude_cli, {}).has_value());

    // Blind review prompt: includes diff + files + criteria, NEVER author narrative
    {
        const std::string diff =
            "--- a/src/foo.cpp\n+++ b/src/foo.cpp\n@@ -1,2 +1,2 @@\n-int x = 1;\n+int x = 2;\n";
        const std::vector<std::string> files = {"src/foo.cpp", "include/foo.hpp"};
        const std::string criteria           = "x must equal 2 and compile with zero warnings";
        const std::string prompt = wh::build_blind_review_prompt(diff, files, criteria);

        CHECK(prompt.find("Independent Blind Code Review") != std::string::npos);
        CHECK(prompt.find("src/foo.cpp") != std::string::npos);
        CHECK(prompt.find("include/foo.hpp") != std::string::npos);
        CHECK(prompt.find("+int x = 2;") != std::string::npos);
        CHECK(prompt.find(criteria) != std::string::npos);
        CHECK(prompt.find("No author commentary is provided") != std::string::npos);
        CHECK(prompt.find("Author narrative") == std::string::npos);
        CHECK(prompt.find("Author explanation") == std::string::npos);
    }
}

// ============================================================================
// 3. Paperclip Budget & Pi Overseer Role Governance
// ============================================================================

void test_role_and_budget_governance() {
    // Role tool permissions
    const std::vector<wh::AgentRoleKind> restricted_roles = {
        wh::AgentRoleKind::ReadOnly,
        wh::AgentRoleKind::Reviewer,
        wh::AgentRoleKind::Architect,
    };
    for (wh::AgentRoleKind role : restricted_roles) {
        const auto d_edit = wh::check_role_tool_permission(role, "edit_file");
        CHECK(!d_edit.allowed);
        CHECK(!d_edit.warning_only);
        CHECK(!d_edit.reason.empty());

        const auto d_write = wh::check_role_tool_permission(role, "write_file");
        CHECK(!d_write.allowed);
        CHECK(!d_write.reason.empty());

        const auto d_cmd = wh::check_role_tool_permission(role, "run_command");
        CHECK(!d_cmd.allowed);

        // Read/search/diff tools must be permitted
        CHECK(wh::check_role_tool_permission(role, "read_file").allowed);
        CHECK(wh::check_role_tool_permission(role, "grep_search").allowed);
        CHECK(wh::check_role_tool_permission(role, "list_files").allowed);
        CHECK(wh::check_role_tool_permission(role, "git_diff").allowed);
        CHECK(wh::check_role_tool_permission(role, "git_status").allowed);
    }

    // Coder and Full allow both read and write/exec tools
    for (wh::AgentRoleKind role : {wh::AgentRoleKind::Coder, wh::AgentRoleKind::Full}) {
        CHECK(wh::check_role_tool_permission(role, "edit_file").allowed);
        CHECK(wh::check_role_tool_permission(role, "write_file").allowed);
        CHECK(wh::check_role_tool_permission(role, "run_command").allowed);
        CHECK(wh::check_role_tool_permission(role, "read_file").allowed);
        CHECK(wh::check_role_tool_permission(role, "grep_search").allowed);
    }

    // Empty tool name rejected
    CHECK(!wh::check_role_tool_permission(wh::AgentRoleKind::Full, "").allowed);

    // Budget governance: unlimited cap (0)
    {
        wh::SpaceGovernance gov;
        gov.weighted_budget_cap = 0;
        gov.hard_stop_on_cap    = true;
        const auto d = wh::check_budget_governance(gov, 1000000);
        CHECK(d.allowed);
        CHECK(!d.warning_only);
        CHECK(d.reason.empty());
    }

    // Budget governance: < 80% OK, 85% soft warning, >= 100% soft vs hard stop
    {
        wh::SpaceGovernance soft_gov;
        soft_gov.weighted_budget_cap = 1000;
        soft_gov.hard_stop_on_cap    = false;

        const auto d_low = wh::check_budget_governance(soft_gov, 799);
        CHECK(d_low.allowed);
        CHECK(!d_low.warning_only);
        CHECK(d_low.reason.empty());

        const auto d_warn = wh::check_budget_governance(soft_gov, 850);
        CHECK(d_warn.allowed);
        CHECK(d_warn.warning_only);
        CHECK(d_warn.reason.find("85%") != std::string::npos);

        const auto d_over_soft = wh::check_budget_governance(soft_gov, 1050);
        CHECK(d_over_soft.allowed);
        CHECK(d_over_soft.warning_only);
        CHECK(!d_over_soft.reason.empty());

        wh::SpaceGovernance hard_gov = soft_gov;
        hard_gov.hard_stop_on_cap    = true;

        const auto d_warn_hard = wh::check_budget_governance(hard_gov, 850);
        CHECK(d_warn_hard.allowed);
        CHECK(d_warn_hard.warning_only);

        const auto d_cap_hard = wh::check_budget_governance(hard_gov, 1000);
        CHECK(!d_cap_hard.allowed);
        CHECK(!d_cap_hard.warning_only);
        CHECK(!d_cap_hard.reason.empty());

        const auto d_over_hard = wh::check_budget_governance(hard_gov, 1200);
        CHECK(!d_over_hard.allowed);
        CHECK(!d_over_hard.warning_only);
    }
}

// ============================================================================
// 4. Opt-In OS Sandbox Command Wrapper (Bubblewrap)
// ============================================================================

void test_sandbox_command_wrapper() {
    // Passthrough when SandboxBackend::None
    {
        wh::SandboxConfig cfg;
        cfg.backend       = wh::SandboxBackend::None;
        cfg.workspace_dir = "/tmp/ws";
        const auto w = wh::wrap_command_in_sandbox(cfg, "git", {"status", "--short"});
        CHECK(!w.sandboxed);
        CHECK(w.executable == "git");
        CHECK(w.args.size() == 2);
        CHECK(w.args[0] == "status");
        CHECK(w.args[1] == "--short");
    }

    // Bubblewrap with default read_only_root=true & block_network=true
    {
        wh::SandboxConfig cfg;
        cfg.backend        = wh::SandboxBackend::Bubblewrap;
        cfg.block_network  = true;
        cfg.read_only_root = true;
        cfg.workspace_dir  = "/work/my repo";

        // Include shell metacharacters in args to prove zero shell interpolation
        const std::vector<std::string> inner_args = {"-c", "echo hi; $(id)", "arg with spaces"};
        const auto w = wh::wrap_command_in_sandbox(cfg, "/usr/bin/env", inner_args);

        CHECK(w.sandboxed);
        CHECK(w.executable == "bwrap");

        const std::vector<std::string> expected = {
            "--die-with-parent",
            "--ro-bind", "/", "/",
            "--dev", "/dev",
            "--proc", "/proc",
            "--tmpfs", "/tmp",
            "--bind", "/work/my repo", "/work/my repo",
            "--chdir", "/work/my repo",
            "--unshare-net",
            "--",
            "/usr/bin/env",
            "-c", "echo hi; $(id)", "arg with spaces"
        };
        CHECK(w.args == expected);
    }

    // Bubblewrap with network allowed & writable root
    {
        wh::SandboxConfig cfg;
        cfg.backend        = wh::SandboxBackend::Bubblewrap;
        cfg.block_network  = false;
        cfg.read_only_root = false;
        cfg.workspace_dir  = "/work/ws";

        const auto w = wh::wrap_command_in_sandbox(cfg, "make", {"test"});
        CHECK(w.sandboxed);
        CHECK(w.executable == "bwrap");
        bool has_unshare_net = false;
        bool has_ro_bind     = false;
        for (const auto& a : w.args) {
            if (a == "--unshare-net") has_unshare_net = true;
            if (a == "--ro-bind") has_ro_bind = true;
        }
        CHECK(!has_unshare_net);
        CHECK(!has_ro_bind);
        CHECK(w.args.size() >= 3);
        CHECK(w.args[w.args.size() - 3] == "--");
        CHECK(w.args[w.args.size() - 2] == "make");
        CHECK(w.args[w.args.size() - 1] == "test");
    }

    // detect_available_sandbox consistency with PATH lookup
    {
        const wh::SandboxBackend detected = wh::detect_available_sandbox();
#if defined(__linux__)
        const bool has_bwrap = !wh::find_executable_in_path("bwrap").empty();
        CHECK(detected == (has_bwrap ? wh::SandboxBackend::Bubblewrap : wh::SandboxBackend::None));
#else
        CHECK(detected == wh::SandboxBackend::None);
#endif
    }
}

// ============================================================================
// 5. Opt-In OTel / Langfuse JSONL Trace Exporter
// ============================================================================

void test_jsonl_trace_exporter() {
    // Trace/Span ID generators
    {
        const std::string t1 = wh::generate_trace_id();
        const std::string t2 = wh::generate_trace_id();
        const std::string s1 = wh::generate_span_id();
        const std::string s2 = wh::generate_span_id();
        CHECK(t1.size() == 32u && is_lower_hex(t1));
        CHECK(t2.size() == 32u && is_lower_hex(t2));
        CHECK(t1 != t2);
        CHECK(s1.size() == 16u && is_lower_hex(s1));
        CHECK(s2.size() == 16u && is_lower_hex(s2));
        CHECK(s1 != s2);
    }

    TempDir tmp("otel");

    // Disabled by default -> zero I/O, no file created!
    {
        const auto disabled_path = tmp.path / "never_created" / "traces.jsonl";
        wh::JsonlTraceExporter default_exp;
        CHECK(!default_exp.is_enabled());

        wh::JsonlTraceExporter exp(disabled_path.string(), false);
        CHECK(!exp.is_enabled());

        wh::TraceSpan sp;
        sp.name              = "llm.turn";
        sp.model             = "claude-sonnet-4";
        sp.start_ms          = 1000;
        sp.end_ms            = 1250;
        sp.prompt_tokens     = 100;
        sp.completion_tokens = 50;

        CHECK(!default_exp.record_span(sp));
        CHECK(!exp.record_span(sp));
        CHECK(exp.spans_written() == 0u);
        CHECK(!std::filesystem::exists(disabled_path));
        CHECK(!std::filesystem::exists(disabled_path.parent_path()));
    }

    // Enabled -> valid OTel/Langfuse JSONL lines parsed back via wh::Json::try_parse
    {
        const auto trace_path = tmp.path / ".harness" / "traces.jsonl";
        wh::JsonlTraceExporter exp;
        exp.enable(trace_path.string());
        CHECK(exp.is_enabled());

        wh::TraceSpan s1;
        s1.trace_id          = wh::generate_trace_id();
        s1.span_id           = wh::generate_span_id();
        s1.parent_span_id    = "";
        s1.name              = "gen_ai.chat";
        s1.model             = "claude-sonnet-4";
        s1.profile_id        = "claude-work";
        s1.start_ms          = 1700000001000LL;
        s1.end_ms            = 1700000001425LL;
        s1.prompt_tokens     = 2400;
        s1.cached_tokens     = 1800;
        s1.completion_tokens = 320;
        s1.verdict           = "OK";
        s1.ok                = true;

        wh::TraceSpan s2;
        s2.name              = "gen_ai.review";
        s2.model             = "gpt-5-codex";
        s2.profile_id        = "codex-gpt";
        s2.parent_span_id    = s1.span_id;
        s2.start_ms          = 1700000002000LL;
        s2.end_ms            = 1700000002150LL;
        s2.prompt_tokens     = 900;
        s2.cached_tokens     = 0;
        s2.completion_tokens = 40;
        s2.verdict           = "HANDOFF";
        s2.ok                = false;
        s2.error             = "timeout waiting for stream";

        CHECK(exp.record_span(s1));
        CHECK(exp.record_span(s2));
        CHECK(exp.spans_written() == 2u);

        // Disable stops further writes
        exp.disable();
        CHECK(!exp.is_enabled());
        CHECK(!exp.record_span(s1));
        CHECK(exp.spans_written() == 2u);

        CHECK(std::filesystem::exists(trace_path));
        const auto lines = read_lines(trace_path);
        CHECK(lines.size() == 2u);

        wh::Json j1;
        CHECK(wh::Json::try_parse(lines[0], j1));
        CHECK(j1.is_object());
        CHECK(j1.get("trace_id").as_str() == s1.trace_id);
        CHECK(j1.get("span_id").as_str() == s1.span_id);
        CHECK(j1.get("name").as_str() == "gen_ai.chat");
        CHECK(j1.get("profile_id").as_str() == "claude-work");
        CHECK(j1.get("duration_ms").as_int() == 425);
        CHECK(j1.get("status").as_str() == "OK");
        CHECK(j1.get("verdict").as_str() == "OK");
        CHECK(j1.get("gen_ai.request.model").as_str() == "claude-sonnet-4");
        CHECK(j1.get("gen_ai.usage.input_tokens").as_int() == 2400);
        CHECK(j1.get("gen_ai.usage.cache_read_input_tokens").as_int() == 1800);
        CHECK(j1.get("gen_ai.usage.output_tokens").as_int() == 320);
        CHECK(j1.get("attributes").get("gen_ai.request.model").as_str() == "claude-sonnet-4");
        CHECK(j1.get("attributes").get("gen_ai.usage.cache_read_input_tokens").as_int() == 1800);

        wh::Json j2;
        CHECK(wh::Json::try_parse(lines[1], j2));
        CHECK(j2.is_object());
        CHECK(j2.get("trace_id").as_str().size() == 32u); // auto-generated when empty
        CHECK(j2.get("span_id").as_str().size() == 16u);
        CHECK(j2.get("parent_span_id").as_str() == s1.span_id);
        CHECK(j2.get("duration_ms").as_int() == 150);
        CHECK(j2.get("status").as_str() == "ERROR");
        CHECK(j2.get("error").as_str() == "timeout waiting for stream");
        CHECK(j2.get("gen_ai.request.model").as_str() == "gpt-5-codex");
        CHECK(j2.get("gen_ai.usage.input_tokens").as_int() == 900);
        CHECK(j2.get("gen_ai.usage.output_tokens").as_int() == 40);
    }

    // Thread-safe concurrent JSONL appending
    {
        const auto mt_path = tmp.path / "mt_traces.jsonl";
        wh::JsonlTraceExporter exp(mt_path.string(), true);
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&exp, t]() {
                for (int i = 0; i < 20; ++i) {
                    wh::TraceSpan s;
                    s.name              = "worker_" + std::to_string(t) + "_" + std::to_string(i);
                    s.model             = "gemini-2.5-pro";
                    s.start_ms          = 1000 + i;
                    s.end_ms            = 1010 + i;
                    s.prompt_tokens     = static_cast<uint32_t>(100 + i);
                    s.completion_tokens = 25;
                    exp.record_span(s);
                }
            });
        }
        for (auto& w : workers) w.join();

        CHECK(exp.spans_written() == 80u);
        const auto lines = read_lines(mt_path);
        CHECK(lines.size() == 80u);
        size_t parsed_ok = 0;
        for (const auto& l : lines) {
            wh::Json parsed;
            if (wh::Json::try_parse(l, parsed) &&
                parsed.get("gen_ai.request.model").as_str() == "gemini-2.5-pro" &&
                parsed.get("duration_ms").as_int() == 10) {
                ++parsed_ok;
            }
        }
        CHECK(parsed_ok == 80u);
    }
}

} // namespace

int main() {
    test_agent_bus_direct_and_broadcast();
    test_agent_bus_ring_bound_and_threads();
    test_parse_slash_send();
    test_cross_family_dual_author_review();
    test_role_and_budget_governance();
    test_sandbox_command_wrapper();
    test_jsonl_trace_exporter();

    std::printf("[test_r3_bus_governance] %d/%d checks passed (%d failed)\n",
                g_tests_passed, g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
