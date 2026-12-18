// MAKO Harness v4 — Wave 6 Interactive Tools, Execution Modes, Live tok/s & WarpGrid SPEC-15A Suite
// Tests:
//  1. write_file: schema separation (5 base vs extended), atomic create + parent dirs, diff preview,
//     overwrite, symlink & workspace escape hard rejection
//  2. Natural LLM parameter aliases (list_files/path, grep_search/query+path, run_command/command,
//     edit_file/old_string+new_string/old_text+new_text, read_file/file_path+file, write_file/file_path+text)
//  3. Interactive ApprovalFn across Plan / Manual / Auto / SafeMode / Restricted / PreToolUse Defer
//     (Deny, AllowOnce, AllowSessionTool persistence + clear_session_approvals)
//  4. Live on_live_tokens phase transitions (prefill -> thinking -> generating -> tool) with tok_per_sec > 0
//     + cooperative Esc stream cancellation via cancel_flag
//  5. Defensive Qwen/XML <tool_call>{...}</tool_call> fallback extraction & tag stripping
//  6. Real WarpGrid SPEC-15A nested /status JSON parsing (telemetry_client + AgentEngine::poll_warpgrid_status)
//  7. Dynamic AgentEngine::set_workspace_dir(subdir) re-rooting list_files & run_command("pwd")

#include "harness/agent_loop.hpp"
#include "harness/hooks.hpp"
#include "harness/provider.hpp"
#include "harness/tools.hpp"
#include "harness/types.hpp"
#include "warpgrid/telemetry_client.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (cond) {                                                                           \
            ++g_passed;                                                                       \
        } else {                                                                              \
            ++g_failed;                                                                       \
            std::fprintf(stderr, "[FAIL] %s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond);     \
        }                                                                                     \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                                 \
    do {                                                                                      \
        const double _va = static_cast<double>(a);                                            \
        const double _vb = static_cast<double>(b);                                            \
        if (std::fabs(_va - _vb) <= static_cast<double>(eps)) {                               \
            ++g_passed;                                                                       \
        } else {                                                                              \
            ++g_failed;                                                                       \
            std::fprintf(stderr, "[FAIL] %s:%d: CHECK_NEAR(%.4f, %.4f, eps=%.4f)\n",          \
                         __FILE__, __LINE__, _va, _vb, static_cast<double>(eps));             \
        }                                                                                     \
    } while (0)

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(const std::string& tag) {
        static std::atomic<uint64_t> seq{0};
        path = std::filesystem::temp_directory_path() /
               ("mako_w6_" + tag + "_" + std::to_string(::getpid()) + "_" +
                std::to_string(seq.fetch_add(1)));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::string read_str(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_str(const std::filesystem::path& p, const std::string& s) {
    std::error_code ec;
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
}

// ============================================================================
// 1. write_file: schema, atomic write, diff preview, workspace confinement
// ============================================================================
void test_write_file_and_confinement() {
    std::cout << "[TEST 1] write_file create, atomic write, diff preview & escape rejection...\n";
    ScopedTempDir root("wf");
    const auto ws      = root.path / "ws";
    const auto outside = root.path / "outside";
    std::filesystem::create_directories(ws);
    std::filesystem::create_directories(outside);
    write_str(outside / "secret.txt", "do-not-touch\n");
    std::filesystem::create_symlink(outside / "secret.txt", ws / "bad_link.txt");

    wh::ToolRegistry reg(ws.string());

    // Base schemas stay at original 5 tools for backward compatibility with test_b3_runtime
    auto base_schemas = reg.get_tool_schemas(false);
    CHECK(base_schemas.size() == 5);

    // Extended schemas include write_file
    auto ext_schemas = reg.get_tool_schemas(true);
    bool has_write_schema = false;
    for (const auto& [name, schema] : ext_schemas) {
        if (name == "write_file") {
            has_write_schema = (schema.find("\"path\"") != std::string::npos &&
                                schema.find("\"content\"") != std::string::npos);
        }
    }
    CHECK(has_write_schema);

    // Preview mode generates diff without touching disk
    wh::FileDiff prev_diff;
    wh::ToolCall tc_prev{"c1", "write_file", R"({"path":"nested/dir/hello.txt","content":"alpha\nbeta\n"})"};
    auto tr_prev = reg.execute(tc_prev, nullptr, nullptr, /*preview_edits=*/true, &prev_diff);
    CHECK(tr_prev.exit_code == 0);
    CHECK(prev_diff.path == "nested/dir/hello.txt");
    CHECK(prev_diff.added == 2 && prev_diff.removed == 0);
    CHECK(!prev_diff.hunks.empty());
    CHECK(!std::filesystem::exists(ws / "nested/dir/hello.txt"));

    // Apply mode creates parent dirs and writes atomically
    wh::FileDiff apply_diff;
    auto tr_apply = reg.execute(tc_prev, nullptr, nullptr, /*preview_edits=*/false, &apply_diff);
    CHECK(tr_apply.exit_code == 0);
    CHECK(std::filesystem::exists(ws / "nested/dir/hello.txt"));
    CHECK(read_str(ws / "nested/dir/hello.txt") == "alpha\nbeta\n");

    // Overwrite existing file produces accurate diff
    wh::FileDiff ow_diff;
    wh::ToolCall tc_ow{"c2", "write_file", R"({"path":"nested/dir/hello.txt","content":"alpha\ngamma\n"})"};
    auto tr_ow = reg.execute(tc_ow, nullptr, nullptr, /*preview_edits=*/false, &ow_diff);
    CHECK(tr_ow.exit_code == 0);
    CHECK(ow_diff.added == 1 && ow_diff.removed == 1);
    CHECK(read_str(ws / "nested/dir/hello.txt") == "alpha\ngamma\n");

    // Workspace escapes and symlink overwrites are HARD BLOCKED even when approval_fn always allows!
    int approval_calls = 0;
    wh::ToolRegistry::ApprovalFn allow_all = [&](const wh::ApprovalRequest&) {
        ++approval_calls;
        return wh::ApprovalDecision::AllowOnce;
    };

    auto tr_esc1 = reg.execute(
        wh::ToolCall{"c3", "write_file", R"({"path":"../outside/pwned.txt","content":"x"})"},
        nullptr, nullptr, false, nullptr, &allow_all, nullptr, wh::AgentExecutionMode::Auto);
    CHECK(tr_esc1.exit_code == 2);
    CHECK(!std::filesystem::exists(outside / "pwned.txt"));
    CHECK(approval_calls == 0);

    auto tr_esc2 = reg.execute(
        wh::ToolCall{"c4", "write_file", R"({"file_path":"bad_link.txt","text":"overwritten"})"},
        nullptr, nullptr, false, nullptr, &allow_all, nullptr, wh::AgentExecutionMode::Auto);
    CHECK(tr_esc2.exit_code != 0);
    CHECK(read_str(outside / "secret.txt") == "do-not-touch\n");
    CHECK(approval_calls == 0);
}

// ============================================================================
// 2. Parameter Aliases across all built-in tools
// ============================================================================
void test_parameter_aliases() {
    std::cout << "[TEST 2] Natural LLM tool parameter aliases...\n";
    ScopedTempDir td("aliases");
    write_str(td.path / "sub/code.cpp", "int alpha = 1;\nint needle_token = 42;\n");

    wh::ToolRegistry reg(td.path.string());

    // list_files with "path" instead of "dir"
    auto r_list = reg.execute(wh::ToolCall{"a1", "list_files", R"({"path":"sub"})"});
    CHECK(r_list.exit_code == 0);
    CHECK(r_list.output.find("sub/code.cpp") != std::string::npos);

    // grep_search with "query" and "path"
    auto r_grep = reg.execute(wh::ToolCall{"a2", "grep_search", R"({"query":"needle_token","path":"sub"})"});
    CHECK(r_grep.exit_code == 0);
    CHECK(r_grep.output.find("sub/code.cpp:2:int needle_token = 42;") != std::string::npos);

    // run_command with "command" instead of "cmd"
    auto r_cmd = reg.execute(wh::ToolCall{"a3", "run_command", R"({"command":"printf alias-ok"})"});
    CHECK(r_cmd.exit_code == 0);
    CHECK(r_cmd.output == "alias-ok");

    // read_file with "file_path" and "file"
    auto r_rf1 = reg.execute(wh::ToolCall{"a4", "read_file", R"({"file_path":"sub/code.cpp","start_line":1,"end_line":1})"});
    CHECK(r_rf1.exit_code == 0);
    CHECK(r_rf1.output.find("int alpha = 1;") != std::string::npos);

    auto r_rf2 = reg.execute(wh::ToolCall{"a5", "read_file_hashline", R"({"file":"sub/code.cpp","start_line":2,"end_line":2})"});
    CHECK(r_rf2.exit_code == 0);
    CHECK(r_rf2.output.find("needle_token") != std::string::npos);

    // edit_file with "file_path" + "old_string" + "new_string"
    auto r_ed1 = reg.execute(
        wh::ToolCall{"a6", "edit_file",
                     R"({"file_path":"sub/code.cpp","old_string":"int alpha = 1;","new_string":"int alpha = 7;"})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(r_ed1.exit_code == 0);
    CHECK(read_str(td.path / "sub/code.cpp").find("int alpha = 7;") != std::string::npos);

    // edit_file with "file" + "old_text" + "new_text"
    auto r_ed2 = reg.execute(
        wh::ToolCall{"a7", "edit_file",
                     R"({"file":"sub/code.cpp","old_text":"int needle_token = 42;","new_text":"int needle_token = 99;"})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(r_ed2.exit_code == 0);
    CHECK(read_str(td.path / "sub/code.cpp").find("int needle_token = 99;") != std::string::npos);

    // write_file with "file_path" + "text"
    auto r_wf = reg.execute(
        wh::ToolCall{"a8", "write_file", R"({"file_path":"sub/new.txt","text":"via-alias\n"})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(r_wf.exit_code == 0);
    CHECK(read_str(td.path / "sub/new.txt") == "via-alias\n");
}

// ============================================================================
// 3. Interactive ApprovalFn in Plan, Manual, Auto, SafeMode, Restricted & Hooks
// ============================================================================
void test_interactive_approval_modes() {
    std::cout << "[TEST 3] Interactive ApprovalFn across Plan / Manual / Auto / SafeMode / Restricted...\n";
    ScopedTempDir td("approval");
    write_str(td.path / "doc.txt", "v0\n");

    wh::ToolRegistry reg(td.path.string());
    wh::SafetyPolicy ask_policy(wh::SafetyMode::AskWrites, td.path.string());
    std::set<std::string> session_ok;
    std::vector<wh::ApprovalRequest> prompts;

    // --- PLAN MODE ---
    {
        wh::ApprovalDecision next_dec = wh::ApprovalDecision::Deny;
        wh::ToolRegistry::ApprovalFn fn = [&](const wh::ApprovalRequest& req) {
            prompts.push_back(req);
            return next_dec;
        };

        // Read-only tool does NOT prompt in Plan mode
        auto r_ro = reg.execute(wh::ToolCall{"p1", "read_file", R"({"path":"doc.txt"})"},
                                &ask_policy, nullptr, false, nullptr, &fn, &session_ok, wh::AgentExecutionMode::Plan);
        CHECK(r_ro.exit_code == 0);
        CHECK(prompts.empty());

        // Mutating tool in Plan mode prompts with mode_label="PLAN"; Deny blocks write
        auto r_deny = reg.execute(wh::ToolCall{"p2", "write_file", R"({"path":"plan_out.txt","content":"nope"})"},
                                  &ask_policy, nullptr, false, nullptr, &fn, &session_ok, wh::AgentExecutionMode::Plan);
        CHECK(r_deny.exit_code == 3);
        CHECK(r_deny.output.find("Denied by user") != std::string::npos);
        CHECK(prompts.size() == 1 && prompts.back().mode_label == "PLAN" && prompts.back().target == "plan_out.txt");
        CHECK(!std::filesystem::exists(td.path / "plan_out.txt"));

        // AllowOnce lets the single mutating tool through in Plan mode
        next_dec = wh::ApprovalDecision::AllowOnce;
        auto r_once = reg.execute(wh::ToolCall{"p3", "write_file", R"({"path":"plan_out.txt","content":"ok\n"})"},
                                  &ask_policy, nullptr, false, nullptr, &fn, &session_ok, wh::AgentExecutionMode::Plan);
        CHECK(r_once.exit_code == 0);
        CHECK(prompts.size() == 2);
        CHECK(read_str(td.path / "plan_out.txt") == "ok\n");

        // Headless Plan mode (approval_fn == nullptr) strictly blocks mutating tools
        auto r_hl = reg.execute(wh::ToolCall{"p4", "write_file", R"({"path":"plan_hl.txt","content":"no"})"},
                                &ask_policy, nullptr, false, nullptr, nullptr, nullptr, wh::AgentExecutionMode::Plan);
        CHECK(r_hl.exit_code == 3);
        CHECK(!std::filesystem::exists(td.path / "plan_hl.txt"));
    }

    // --- MANUAL MODE (AllowOnce vs AllowSessionTool persistence) ---
    {
        prompts.clear();
        session_ok.clear();
        wh::ApprovalDecision next_dec = wh::ApprovalDecision::AllowOnce;
        wh::ToolRegistry::ApprovalFn fn = [&](const wh::ApprovalRequest& req) {
            prompts.push_back(req);
            return next_dec;
        };

        // 1st call: AllowOnce -> prompts
        auto m1 = reg.execute(wh::ToolCall{"m1", "write_file", R"({"path":"m.txt","content":"1\n"})"},
                              &ask_policy, nullptr, false, nullptr, &fn, &session_ok, wh::AgentExecutionMode::Manual);
        CHECK(m1.exit_code == 0);
        CHECK(prompts.size() == 1 && prompts.back().mode_label == "MANUAL");
        CHECK(session_ok.empty());

        // 2nd call: still prompts because 1st was AllowOnce; now return AllowSessionTool!
        next_dec = wh::ApprovalDecision::AllowSessionTool;
        auto m2 = reg.execute(wh::ToolCall{"m2", "write_file", R"({"path":"m.txt","content":"2\n"})"},
                              &ask_policy, nullptr, false, nullptr, &fn, &session_ok, wh::AgentExecutionMode::Manual);
        CHECK(m2.exit_code == 0);
        CHECK(prompts.size() == 2);
        CHECK(session_ok.count("write_file") == 1);

        // 3rd call to write_file: NO RE-PROMPT!
        auto m3 = reg.execute(wh::ToolCall{"m3", "write_file", R"({"path":"m.txt","content":"3\n"})"},
                              &ask_policy, nullptr, false, nullptr, &fn, &session_ok, wh::AgentExecutionMode::Manual);
        CHECK(m3.exit_code == 0);
        CHECK(prompts.size() == 2); // unchanged!
        CHECK(read_str(td.path / "m.txt") == "3\n");

        // Different tool (run_command) still prompts!
        next_dec = wh::ApprovalDecision::Deny;
        auto m4 = reg.execute(wh::ToolCall{"m4", "run_command", R"({"cmd":"echo hi"})"},
                              &ask_policy, nullptr, false, nullptr, &fn, &session_ok, wh::AgentExecutionMode::Manual);
        CHECK(m4.exit_code == 3);
        CHECK(prompts.size() == 3 && prompts.back().tool_name == "run_command");
    }

    // --- AUTO MODE ---
    {
        prompts.clear();
        session_ok.clear();
        wh::ToolRegistry::ApprovalFn deny_fn = [&](const wh::ApprovalRequest& req) {
            prompts.push_back(req);
            return wh::ApprovalDecision::Deny;
        };

        // Safe workspace edit + write auto-approve in AUTO mode even with AskWrites policy!
        auto a1 = reg.execute(wh::ToolCall{"au1", "write_file", R"({"path":"auto.txt","content":"auto\n"})"},
                              &ask_policy, nullptr, false, nullptr, &deny_fn, &session_ok, wh::AgentExecutionMode::Auto);
        CHECK(a1.exit_code == 0);
        CHECK(prompts.empty());
        CHECK(read_str(td.path / "auto.txt") == "auto\n");

        auto a2 = reg.execute(wh::ToolCall{"au2", "run_command", R"({"cmd":"printf safe-auto"})"},
                              &ask_policy, nullptr, false, nullptr, &deny_fn, &session_ok, wh::AgentExecutionMode::Auto);
        CHECK(a2.exit_code == 0 && a2.output == "safe-auto");
        CHECK(prompts.empty());

        // Dangerous shell command prompts EVEN in AUTO mode!
        auto a3 = reg.execute(wh::ToolCall{"au3", "run_command", R"({"cmd":"rm -rf /tmp/never_run_this_mako"})"},
                              &ask_policy, nullptr, false, nullptr, &deny_fn, &session_ok, wh::AgentExecutionMode::Auto);
        CHECK(a3.exit_code == 3);
        CHECK(prompts.size() == 1 && prompts.back().mode_label == "AUTO");
    }

    // --- SafeMode prompts with SAFE-MODE; Restricted hard-blocks without prompting ---
    {
        prompts.clear();
        wh::ToolRegistry safe_reg(td.path.string(), wh::SecurityMode::SafeMode);
        wh::ToolRegistry::ApprovalFn allow_once = [&](const wh::ApprovalRequest& req) {
            prompts.push_back(req);
            return wh::ApprovalDecision::AllowOnce;
        };
        auto sm = safe_reg.execute(wh::ToolCall{"sm1", "write_file", R"({"path":"safe.txt","content":"ok\n"})"},
                                   &ask_policy, nullptr, false, nullptr, &allow_once, nullptr, wh::AgentExecutionMode::Auto);
        CHECK(sm.exit_code == 0);
        CHECK(prompts.size() == 1 && prompts.back().mode_label == "SAFE-MODE");

        prompts.clear();
        wh::ToolRegistry restr_reg(td.path.string(), wh::SecurityMode::Restricted);
        auto rr = restr_reg.execute(wh::ToolCall{"rr1", "run_command", R"({"cmd":"echo no"})"},
                                    &ask_policy, nullptr, false, nullptr, &allow_once, nullptr, wh::AgentExecutionMode::Auto);
        CHECK(rr.exit_code == 2);
        CHECK(prompts.empty()); // Hard block NEVER prompts!
    }

    // --- PreToolUse Defer hook prompts approval_fn ---
    {
        prompts.clear();
        wh::HookRunner hooks;
        hooks.register_inproc_hook("pre_tool", [](const std::string&, const std::string&, const wh::Json&) {
            wh::HookOutcome o;
            o.action = wh::HookAction::Defer;
            o.reason = "Custom hook asks confirmation";
            return o;
        }, "defer_test");

        wh::ToolRegistry::ApprovalFn allow_once = [&](const wh::ApprovalRequest& req) {
            prompts.push_back(req);
            return wh::ApprovalDecision::AllowOnce;
        };
        auto hr = reg.execute(wh::ToolCall{"h1", "write_file", R"({"path":"hook_ok.txt","content":"yes\n"})"},
                              nullptr, &hooks, false, nullptr, &allow_once, nullptr, wh::AgentExecutionMode::Auto);
        CHECK(hr.exit_code == 0);
        CHECK(prompts.size() == 1 && prompts.back().reason == "Custom hook asks confirmation");
    }
}

// ============================================================================
// 4. Live on_live_tokens phase transitions + cooperative cancel_flag
// ============================================================================
void test_live_tokens_and_cancellation() {
    std::cout << "[TEST 4] Live on_live_tokens (prefill -> thinking -> generating -> tool) & cancel_flag...\n";
    ScopedTempDir td("live_tok");
    write_str(td.path / "hello.txt", "hello world\n");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.safety_mode    = wh::SafetyMode::AutoWorktree;
    cfg.execution_mode = wh::AgentExecutionMode::Auto;

    auto mock = std::make_shared<wh::MockProvider>();
    mock->enqueue_tool_calls(
        {{"tc_ls", "list_files", R"({"path":"."})"}},
        "Checking workspace files now.",
        "First I should inspect the workspace directory.",
        wh::UsageStats{256, 128, 32, 45.0f, 300.0f});
    mock->enqueue_text("Found hello.txt in the workspace.", "Summarizing results.");

    wh::AgentEngine eng(cfg, mock);
    std::vector<wh::LiveTokenStats> events;
    wh::AgentEngine::TurnCallbacks cb;
    cb.on_live_tokens = [&](const wh::LiveTokenStats& st) {
        events.push_back(st);
    };

    auto res = eng.run_turn("List files please", cb, 4, false);
    CHECK(res.ok);
    CHECK(res.tool_calls_executed == 1);

    int idx_prefill = -1, idx_thinking = -1, idx_generating = -1, idx_tool = -1;
    float max_tps = 0.0f;
    std::string seen_tool;
    for (size_t i = 0; i < events.size(); ++i) {
        if (events[i].phase == "prefill" && idx_prefill < 0)       idx_prefill = static_cast<int>(i);
        if (events[i].phase == "thinking" && idx_thinking < 0)     idx_thinking = static_cast<int>(i);
        if (events[i].phase == "generating" && idx_generating < 0) idx_generating = static_cast<int>(i);
        if (events[i].phase == "tool" && idx_tool < 0) {
            idx_tool  = static_cast<int>(i);
            seen_tool = events[i].active_tool;
        }
        if (events[i].tok_per_sec > max_tps) max_tps = events[i].tok_per_sec;
    }
    CHECK(idx_prefill >= 0);
    CHECK(idx_thinking > idx_prefill);
    CHECK(idx_generating > idx_thinking);
    CHECK(idx_tool > idx_generating);
    CHECK(seen_tool == "list_files");
    CHECK(max_tps > 0.0f);

    // Cooperative cancellation via cancel_flag mid-stream
    mock->enqueue_text(std::string(512, 'X'), "", wh::UsageStats{}, /*chunk_size=*/16);
    std::atomic<bool> cancel{false};
    int chunks_before_cancel = 0;
    wh::AgentEngine::TurnCallbacks cancel_cb;
    cancel_cb.cancel_flag = &cancel;
    cancel_cb.on_content_delta = [&](const std::string&) {
        ++chunks_before_cancel;
        if (chunks_before_cancel >= 2) cancel.store(true);
    };
    auto cres = eng.run_turn("Generate long text", cancel_cb, 2, false);
    CHECK(!cres.ok);
    CHECK(cres.error.find("Cancelled") != std::string::npos);
    CHECK(chunks_before_cancel == 2);
}

// ============================================================================
// 5. Defensive Qwen/XML <tool_call>{...}</tool_call> Fallback Extraction
// ============================================================================
void test_qwen_xml_tool_call_fallback() {
    std::cout << "[TEST 5] Defensive Qwen/XML <tool_call> fallback extraction...\n";
    ScopedTempDir td("xml_tc");
    write_str(td.path / "notes.txt", "SECRET_QWEN_FALLBACK_LINE\n");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.safety_mode    = wh::SafetyMode::AutoWorktree;
    cfg.execution_mode = wh::AgentExecutionMode::Auto;

    auto mock = std::make_shared<wh::MockProvider>();
    // Round 0: model outputs raw Qwen XML <tool_call> text instead of structured tool_calls!
    mock->enqueue_text(
        "Let me read that file.\n"
        "<tool_call>\n"
        "{\"name\":\"read_file\",\"arguments\":{\"file_path\":\"notes.txt\"}}\n"
        "</tool_call>");
    // Round 1: final answer after tool result is injected
    mock->enqueue_text("The file contains SECRET_QWEN_FALLBACK_LINE.");

    wh::AgentEngine eng(cfg, mock);
    std::string tool_out;
    wh::AgentEngine::TurnCallbacks cb;
    cb.on_tool_done = [&](const wh::ToolResult& tr) {
        if (tr.name == "read_file") tool_out = tr.output;
    };

    auto res = eng.run_turn("Read notes.txt", cb, 4, false);
    CHECK(res.ok);
    CHECK(res.tool_calls_executed == 1);
    CHECK(tool_out.find("SECRET_QWEN_FALLBACK_LINE") != std::string::npos);
    // assistant_text keeps the prose of every round (the <tool_call> markup is stripped)
    CHECK(res.assistant_text == "Let me read that file.\nThe file contains SECRET_QWEN_FALLBACK_LINE.");

    // Verify raw <tool_call> tag was stripped from the assistant message stored in history!
    bool found_clean_asst = false;
    for (const auto& m : eng.history()) {
        if (m.role == wh::Role::Assistant && !m.tool_calls.empty()) {
            found_clean_asst = (m.content.find("<tool_call>") == std::string::npos &&
                                m.content.find("Let me read that file.") != std::string::npos &&
                                m.tool_calls[0].name == "read_file");
        }
    }
    CHECK(found_clean_asst);
}

// ============================================================================
// 6. Real WarpGrid SPEC-15A Nested /status JSON Parsing
// ============================================================================
void test_warpgrid_spec15a_nested_status() {
    std::cout << "[TEST 6] Real WarpGrid SPEC-15A nested /status JSON parsing...\n";
    const std::string live_spec15a_json = R"({
      "kv_cache": {"blocks_total": 4096, "blocks_used": 85, "utilization_pct": 2.075},
      "latency": {"decode_tok_per_sec": 13.98, "live_tok_per_sec": 15.93, "ttft_p50_ms": 8983.1, "ttft_p95_ms": 16485.5},
      "tokens": {"cache_hit_ratio": 0.42, "cached_total": 1000, "generated_total": 2552, "prompt_total": 55474},
      "runtime_profile": {"vram_total_mib": 5770.8, "weight_format": "Q3_G32+NVFP4+FP8-PLE"},
      "slots": [{"active": true, "generated": 73, "parse_mode": "thinking", "pos": 5410}]
    })";

    // Direct telemetry_client parser check
    wh::WarpGridSnapshot snap{};
    std::string err;
    CHECK(wh::warpgrid::parse_warpgrid_snapshot_json(live_spec15a_json, snap, &err));
    CHECK(snap.online);
    CHECK(snap.kv_blocks_used == 85);
    CHECK(snap.kv_blocks_total == 4096);
    CHECK_NEAR(snap.decode_tps, 15.93f, 0.02f); // prefers live_tok_per_sec over decode_tok_per_sec
    CHECK_NEAR(snap.ttft_ms_p50, 8983.1f, 0.2f);
    CHECK_NEAR(snap.ttft_ms_p95, 16485.5f, 0.2f);
    CHECK_NEAR(snap.prefix_cache_hit_rate, 0.42f, 0.005f);
    CHECK(snap.vram_used_mib == 5770);
    CHECK(snap.tc_dtype == "Q3_G32+NVFP4+FP8-PLE");
    CHECK(snap.slot_active && snap.slot_generated == 73 && snap.slot_parse_mode == "thinking");
    CHECK(snap.slot_tool_buf_bytes == 0 && snap.slot_cached_tokens == 0); // absent on older servers

    wh::WarpGridSnapshot tool_snap{};
    CHECK(wh::warpgrid::parse_warpgrid_snapshot_json(
        R"({"kv_cache": {"blocks_total": 4096, "blocks_used": 85},
            "slots": [{"active": true, "generated": 812, "parse_mode": "tool_json", "pos": 76000,
                       "tool_buf_bytes": 3174, "cached_tokens": 74000}]})", tool_snap, &err));
    CHECK(tool_snap.slot_parse_mode == "tool_json" && tool_snap.slot_generated == 812);
    CHECK(tool_snap.slot_tool_buf_bytes == 3174 && tool_snap.slot_cached_tokens == 74000);

    // Fallback to decode_tok_per_sec when live_tok_per_sec == 0
    const std::string idle_spec15a_json = R"({
      "kv_cache": {"blocks_total": 4096, "blocks_used": 10},
      "latency": {"decode_tok_per_sec": 13.98, "live_tok_per_sec": 0.0}
    })";
    wh::WarpGridSnapshot idle_snap{};
    CHECK(wh::warpgrid::parse_warpgrid_snapshot_json(idle_spec15a_json, idle_snap, &err));
    CHECK_NEAR(idle_snap.decode_tps, 13.98f, 0.02f);

    // AgentEngine::poll_warpgrid_status populates CockpitSnapshot from live SPEC-15A JSON
    ScopedTempDir td("wg_poll");
    wh::HarnessConfig cfg;
    cfg.provider      = "mock";
    cfg.workspace_dir = td.path.string();
    auto mock = std::make_shared<wh::MockProvider>();
    mock->set_status_json(live_spec15a_json);

    wh::AgentEngine eng(cfg, mock);
    eng.poll_warpgrid_status();
    auto csnap = eng.cockpit().snapshot();
    CHECK(csnap.warpgrid_connected);
    CHECK(csnap.kv_blocks_used == 85);
    CHECK(csnap.kv_blocks_total == 4096);
    CHECK_NEAR(csnap.decode_tok_s, 15.93f, 0.02f);
    CHECK(csnap.backend_name == "Q3_G32+NVFP4+FP8-PLE");
}

// ============================================================================
// 7. AgentEngine::set_workspace_dir(subdir)
// ============================================================================
void test_set_workspace_dir() {
    std::cout << "[TEST 7] AgentEngine::set_workspace_dir(subdir) re-roots list_files & run_command...\n";
    ScopedTempDir td("set_ws");
    const auto sub = td.path / "project_b";
    std::filesystem::create_directories(sub);
    write_str(td.path / "root_only.txt", "root\n");
    write_str(sub / "inside_sub.txt", "sub\n");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.safety_mode    = wh::SafetyMode::AutoWorktree;
    cfg.execution_mode = wh::AgentExecutionMode::Auto;

    auto mock = std::make_shared<wh::MockProvider>();
    mock->enqueue_tool_calls({
        {"tc_ls",  "list_files",  R"({"dir":"."})"},
        {"tc_pwd", "run_command", R"({"cmd":"pwd"})"}
    });
    mock->enqueue_text("Workspace switched cleanly.");

    wh::AgentEngine eng(cfg, mock);
    eng.set_workspace_dir(sub.string());
    CHECK(eng.config().workspace_dir == sub.string());
    CHECK(eng.tools().workspace_dir() == sub.string());

    std::string ls_out, pwd_out;
    wh::AgentEngine::TurnCallbacks cb;
    cb.on_tool_done = [&](const wh::ToolResult& tr) {
        if (tr.name == "list_files")  ls_out  = tr.output;
        if (tr.name == "run_command") pwd_out = tr.output;
    };

    auto res = eng.run_turn("Check new workspace", cb, 4, false);
    CHECK(res.ok);
    CHECK(ls_out.find("inside_sub.txt") != std::string::npos);
    CHECK(ls_out.find("root_only.txt") == std::string::npos);
    const std::string sub_canon = std::filesystem::weakly_canonical(sub).string();
    CHECK(pwd_out.find(sub_canon) != std::string::npos || pwd_out.find("project_b") != std::string::npos);
}

// ============================================================================
// 8. AgentEngine end-to-end: ExecutionMode + ApprovalFn + memory_store + write_file preview
// ============================================================================
void test_agent_engine_approval_and_write_preview() {
    std::cout << "[TEST 8] AgentEngine E2E: Manual AllowSessionTool, clear_session_approvals, memory_store & write_file preview...\n";
    ScopedTempDir td("eng_e2e");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.safety_mode    = wh::SafetyMode::AskWrites;
    cfg.execution_mode = wh::AgentExecutionMode::Manual;

    auto mock = std::make_shared<wh::MockProvider>();
    // Round 0: two write_file calls + one memory_store call
    mock->enqueue_tool_calls({
        {"w1", "write_file",   R"({"path":"sub/a.txt","content":"hello A\n"})"},
        {"w2", "write_file",   R"({"path":"sub/b.txt","content":"hello B\n"})"},
        {"m1", "memory_store", R"({"title":"TestFact","content":"Remember W6","kind":"fact"})"}
    });
    mock->enqueue_text("All done.");

    wh::AgentEngine eng(cfg, mock);
    CHECK(eng.execution_mode() == wh::AgentExecutionMode::Manual);

    std::vector<std::string> prompted_tools;
    std::vector<std::string> pending_paths;
    wh::AgentEngine::TurnCallbacks cb;
    cb.on_approval_request = [&](const wh::ApprovalRequest& req) {
        prompted_tools.push_back(req.tool_name);
        if (req.tool_name == "write_file") return wh::ApprovalDecision::AllowSessionTool;
        if (req.tool_name == "memory_store") return wh::ApprovalDecision::Deny;
        return wh::ApprovalDecision::AllowOnce;
    };
    cb.on_pending_diff = [&](const wh::FileDiff& d) {
        pending_paths.push_back(d.path);
    };

    auto res = eng.run_turn("Create files and store memory", cb, 4, /*preview_edits=*/true);
    CHECK(res.ok);
    // write_file prompted ONCE (w1 -> AllowSessionTool, w2 skipped prompt!), memory_store prompted ONCE (denied)
    CHECK(prompted_tools.size() == 2);
    CHECK(prompted_tools[0] == "write_file");
    CHECK(prompted_tools[1] == "memory_store");
    CHECK(pending_paths.size() == 2);
    CHECK(!std::filesystem::exists(td.path / "sub/a.txt"));

    // Accept hunk and apply_pending_diff creates parent dir & writes new file atomically
    CHECK(eng.pending_diffs().size() == 2);
    eng.pending_diffs()[0].hunks[0].decision = wh::HunkDecision::Accepted;
    std::string aerr;
    CHECK(eng.apply_pending_diff("sub/a.txt", &aerr));
    CHECK(read_str(td.path / "sub/a.txt") == "hello A\n");

    // clear_session_approvals() forces Manual mode to re-prompt on write_file
    eng.clear_session_approvals();
    mock->enqueue_tool_calls({{"w3", "write_file", R"({"path":"sub/c.txt","content":"hello C\n"})"}});
    mock->enqueue_text("Done C.");
    prompted_tools.clear();
    auto res2 = eng.run_turn("Create C", cb, 4, /*preview_edits=*/false);
    CHECK(res2.ok);
    CHECK(prompted_tools.size() == 1 && prompted_tools[0] == "write_file");
    CHECK(read_str(td.path / "sub/c.txt") == "hello C\n");

    // Switching execution_mode to Plan updates both engine & config
    eng.set_execution_mode(wh::AgentExecutionMode::Plan);
    CHECK(eng.execution_mode() == wh::AgentExecutionMode::Plan);
    CHECK(eng.config().execution_mode == wh::AgentExecutionMode::Plan);
}

} // namespace

int main() {
    test_write_file_and_confinement();
    test_parameter_aliases();
    test_interactive_approval_modes();
    test_live_tokens_and_cancellation();
    test_qwen_xml_tool_call_fallback();
    test_warpgrid_spec15a_nested_status();
    test_set_workspace_dir();
    test_agent_engine_approval_and_write_preview();

    std::printf("\n[W6-Interactive-Tools] %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
