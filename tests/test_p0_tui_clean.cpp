// MAKO Harness v4 — Sprint P0 Group D Regression Test Suite
// Verifies:
//  1. Real disk persistence on TUI Diff Accept ([a] / [A]) — writes after_content, never before_content!
//  2. Multi-hunk partial accept ([a] + [r]), full reject ([r]), and never logging "applied" on conflict/escape error!
//  3. Approved MANUAL turn writes immediately to disk (preview_edits=false) and diff confirm avoids false conflict!
//  4. Automatic auto_pickup_latest_handoff() on LiveTuiRuntime startup!
//  5. SQLite MakoStore turn persistence & /resume session restoration across fresh TUI restart!
//  6. Dead [+ Claude] [+ Codex] [+ Gemini] / +Claude +Codex +Gemini buttons completely absent from Demo & Live TUI!
//  7. Wave 1: cockpit refreshed mid-turn from the engine (any provider); turn toast without the badge

#include "../src/cli/cli_internal.hpp"
#include "../src/cli/cli_tui_internal.hpp"

#include "harness/auto_discover.hpp"
#include "harness/profiles.hpp"
#include "harness/provider.hpp"
#include "harness/tools.hpp"
#include "tui/app.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond, msg)                                                                        \
    do {                                                                                        \
        if (cond) {                                                                             \
            ++g_passed;                                                                         \
        } else {                                                                                \
            ++g_failed;                                                                         \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));              \
        }                                                                                       \
    } while (0)

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(const std::string& tag) {
        static std::atomic<uint64_t> seq{0};
        path = std::filesystem::temp_directory_path() /
               ("mako_p0_tui_" + tag + "_" + std::to_string(::getpid()) + "_" +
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

void write_file_str(const std::filesystem::path& p, const std::string& s) {
    std::error_code ec;
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
}

std::string read_file_str(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool wait_until(const std::function<bool()>& pred, int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

bool any_log_contains(const std::vector<std::string>& logs, const std::string& needle) {
    for (const auto& l : logs) {
        if (l.find(needle) != std::string::npos) return true;
    }
    return false;
}

bool any_msg_contains(const std::vector<wh::Message>& msgs, const std::string& needle) {
    for (const auto& m : msgs) {
        if (m.content.find(needle) != std::string::npos) return true;
    }
    return false;
}

// ============================================================================
// 1. Staged PendingDiff + TUI [a] Accept writes NEW content to disk (NOT old!)
// ============================================================================
void test_diff_accept_persists_new_content_to_disk() {
    std::cout << "[TEST 1] Staged PendingDiff [a] Accept actually persists new content to disk...\n";
    ScopedTempDir td("diff_accept");
    const auto target = td.path / "hello.txt";
    write_file_str(target, "old\n");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.execution_mode = wh::AgentExecutionMode::Manual;

    wh::cli::CliOptions opts;
    opts.mock_mode = true;
    opts.workspace = td.path.string();

    wh::ProfileManager pm(cfg);
    wh::DiscoveryResult disc;
    disc.ready_count = 1;
    std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"diff_ws", td.path.string(), "", true}};

    wh::tui::TuiApp app;
    wh::cli::LiveTuiRuntime rt(app, opts, cfg, pm, disc, spaces);

    // Stage a real FileDiff (before="old\n", after="new\n", all hunks Pending)
    wh::FileDiff diff = wh::compute_file_diff("hello.txt", "old\n", "new\n");
    CHECK(!diff.hunks.empty(), "compute_file_diff generated hunk for old -> new");
    app.state().pending_diffs.push_back(diff);
    app.state().active_diff_idx = 0;
    app.state().active_hunk_idx = 0;
    app.state().focused_pane    = 1;

    // Trigger TUI Accept via 'a' key
    app.handle_event(wh::tui::InputEvent{wh::tui::Key::Char, "a", 0, 0, 0, 0, 0});

    const std::string disk_after = read_file_str(target);
    CHECK(disk_after == "new\n", "disk file MUST contain 'new\\n' after TUI [a] Accept (not 'old\\n'!)");
    CHECK(app.state().pending_diffs.empty(), "pending_diffs cleared after successful apply");
    CHECK(any_log_contains(app.state().terminal_logs, "[diff] applied"),
          "terminal log records '[diff] applied' after verified write");
}

// ============================================================================
// 2. Multi-hunk [A] Accept All, Partial [a]+[r], Reject All, and Error Safety
// ============================================================================
void test_multihunk_accept_all_partial_and_error_safety() {
    std::cout << "[TEST 2] Multi-hunk [A] Accept All, partial [a]+[r], reject [r], conflict & escape safety...\n";
    ScopedTempDir td("diff_multi");
    const auto target = td.path / "multi.txt";

    auto make_20_lines = [](const std::string& first, const std::string& last) {
        std::ostringstream oss;
        oss << first << "\n";
        for (int i = 2; i <= 19; ++i) oss << "line_" << i << "\n";
        oss << last << "\n";
        return oss.str();
    };
    const std::string orig      = make_20_lines("HEAD_OLD", "TAIL_OLD");
    const std::string both_new  = make_20_lines("HEAD_NEW", "TAIL_NEW");
    const std::string head_only = make_20_lines("HEAD_NEW", "TAIL_OLD");
    write_file_str(target, orig);

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.execution_mode = wh::AgentExecutionMode::Manual;

    wh::cli::CliOptions opts;
    opts.mock_mode = true;
    opts.workspace = td.path.string();

    wh::ProfileManager pm(cfg);
    wh::DiscoveryResult disc;
    disc.ready_count = 1;
    std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"multi_ws", td.path.string(), "", true}};

    wh::tui::TuiApp app;
    wh::cli::LiveTuiRuntime rt(app, opts, cfg, pm, disc, spaces);

    // 2a. Accept All [A] persists BOTH hunks atomically
    wh::FileDiff d2 = wh::compute_file_diff("multi.txt", orig, both_new);
    CHECK(d2.hunks.size() == 2, "20-line head+tail edit produces 2 distinct hunks");
    app.state().pending_diffs = {d2};
    app.state().active_diff_idx = 0;
    app.state().active_hunk_idx = 0;
    app.state().focused_pane    = 1;
    app.handle_event(wh::tui::InputEvent{wh::tui::Key::Char, "A", 0, 0, 0, 0, 0});
    CHECK(read_file_str(target) == both_new, "[A] Accept All writes both hunks to disk");
    CHECK(app.state().pending_diffs.empty(), "pending_diffs cleared after [A]");

    // 2b. Partial accept: [a] hunk 0 then [r] hunk 1 -> writes ONLY hunk 0
    write_file_str(target, orig);
    app.state().pending_diffs = {d2};
    app.state().active_diff_idx = 0;
    app.state().active_hunk_idx = 0;
    app.handle_event(wh::tui::InputEvent{wh::tui::Key::Char, "a", 0, 0, 0, 0, 0});
    CHECK(!app.state().pending_diffs.empty(), "multi-hunk diff remains staged while hunk 1 is still Pending");
    CHECK(app.state().active_hunk_idx == 1, "active_hunk_idx advanced to hunk 1");
    app.handle_event(wh::tui::InputEvent{wh::tui::Key::Char, "r", 0, 0, 0, 0, 0});
    CHECK(read_file_str(target) == head_only, "partial [a]+[r] persists ONLY hunk 0 and preserves hunk 1 original");
    CHECK(app.state().pending_diffs.empty(), "pending_diffs cleared once all hunks decided");

    // 2c. Full reject -> disk untouched
    write_file_str(target, orig);
    wh::FileDiff d1 = wh::compute_file_diff("multi.txt", orig, head_only);
    app.state().pending_diffs = {d1};
    app.state().active_diff_idx = 0;
    app.state().active_hunk_idx = 0;
    app.handle_event(wh::tui::InputEvent{wh::tui::Key::Char, "r", 0, 0, 0, 0, 0});
    CHECK(read_file_str(target) == orig, "[r] Reject leaves disk file completely untouched");
    CHECK(app.state().pending_diffs.empty(), "rejected diff removed from pending_diffs");

    // 2d. Conflict safety: external modification since preview -> MUST NOT log "applied", MUST preserve external bytes
    write_file_str(target, "EXTERNAL_CHANGE\n");
    app.state().terminal_logs.clear();
    app.state().pending_diffs = {d1};
    app.state().active_diff_idx = 0;
    app.state().active_hunk_idx = 0;
    app.handle_event(wh::tui::InputEvent{wh::tui::Key::Char, "a", 0, 0, 0, 0, 0});
    CHECK(read_file_str(target) == "EXTERNAL_CHANGE\n", "conflict check preserves externally modified file");
    CHECK(!any_log_contains(app.state().terminal_logs, "applied"),
          "failed conflict apply MUST NEVER log 'applied'");
    CHECK(any_log_contains(app.state().terminal_logs, "conflict"),
          "failed conflict apply logs real conflict error");

    // 2e. Path escape safety: "../p0_escape.txt" MUST fail and NEVER write outside workspace
    const auto escaped_path = td.path.parent_path() / ("p0_escape_" + std::to_string(::getpid()) + ".txt");
    std::error_code ec;
    std::filesystem::remove(escaped_path, ec);
    app.state().terminal_logs.clear();
    wh::FileDiff bad = wh::compute_file_diff("../" + escaped_path.filename().string(), "", "pwned\n");
    app.state().pending_diffs = {bad};
    app.state().active_diff_idx = 0;
    app.state().active_hunk_idx = 0;
    app.handle_event(wh::tui::InputEvent{wh::tui::Key::Char, "a", 0, 0, 0, 0, 0});
    CHECK(!std::filesystem::exists(escaped_path), "escape path MUST NOT be created outside workspace");
    CHECK(!any_log_contains(app.state().terminal_logs, "applied"),
          "escape path error MUST NEVER log 'applied'");
}

// ============================================================================
// 3. Approved MANUAL turn persists immediately (preview_edits=false) + clean confirm
// ============================================================================
void test_approved_manual_turn_persists_immediately() {
    std::cout << "[TEST 3] Approved MANUAL turn writes immediately to disk & diff confirm has zero false conflict...\n";
    ScopedTempDir td("manual_apply");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.safety_mode    = wh::SafetyMode::AskWrites;
    cfg.execution_mode = wh::AgentExecutionMode::Manual;

    wh::cli::CliOptions opts;
    opts.mock_mode = true;
    opts.workspace = td.path.string();

    wh::ProfileManager pm(cfg);
    wh::DiscoveryResult disc;
    disc.ready_count = 1;
    std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"man_ws", td.path.string(), "", true}};

    wh::tui::TuiApp app;
    wh::cli::LiveTuiRuntime rt(app, opts, cfg, pm, disc, spaces);

    auto mock = std::make_shared<wh::MockProvider>();
    mock->enqueue_tool_calls(
        {{"tc_p0_1", "write_file", R"({"path":"created.txt","content":"persisted immediately\n"})"}},
        "Writing created.txt",
        "");
    mock->enqueue_text("Done creating created.txt.");
    rt.set_active_provider_for_test(mock);

    app.on_submit_prompt("Create created.txt");
    CHECK(wait_until([&]() {
        app.on_poll_tick(app.state());
        return app.state().approval.visible;
    }), "ApprovalModal popped for write_file in MANUAL mode");

    app.on_resolve_approval(1); // AllowOnce
    CHECK(wait_until([&]() {
        app.on_poll_tick(app.state());
        return !rt.is_turn_running() && !app.state().live.active;
    }), "turn finished cleanly after approval");

    const auto created = td.path / "created.txt";
    CHECK(std::filesystem::exists(created), "approved write_file persisted immediately to disk");
    CHECK(read_file_str(created) == "persisted immediately\n", "created.txt contains exact new content");

    // If diff is visible in Diff Viewer, pressing [a] confirms cleanly with zero false conflict
    if (!app.state().pending_diffs.empty()) {
        app.state().terminal_logs.clear();
        app.state().focused_pane = 1;
        app.handle_event(wh::tui::InputEvent{wh::tui::Key::Char, "a", 0, 0, 0, 0, 0});
        CHECK(read_file_str(created) == "persisted immediately\n", "confirming already-applied diff preserves content");
        CHECK(!any_log_contains(app.state().terminal_logs, "conflict"),
              "confirming already-applied diff produces zero false conflict error");
        CHECK(app.state().pending_diffs.empty(), "confirmed diff cleared from pending_diffs");
    }
}

// ============================================================================
// 4. auto_pickup_latest_handoff() fires automatically on LiveTuiRuntime startup
// ============================================================================
void test_auto_pickup_on_tui_startup() {
    std::cout << "[TEST 4] auto_pickup_latest_handoff() restores latest .mako/handoffs/*.md on startup...\n";
    ScopedTempDir td("auto_pickup");
    const auto hfile = td.path / ".mako" / "handoffs" / "20261213-030000-p0-startup.md";
    write_file_str(hfile,
                   "# MAKO Handoff\n"
                   "## Goal\n"
                   "Close Sprint P0 Group D cleanly.\n"
                   "## Next Steps\n"
                   "- Verify disk persistence on TUI diff accept\n");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.execution_mode = wh::AgentExecutionMode::Manual;

    wh::cli::CliOptions opts;
    opts.mock_mode = true;
    opts.workspace = td.path.string();

    wh::ProfileManager pm(cfg);
    wh::DiscoveryResult disc;
    disc.ready_count = 1;
    std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"pickup_ws", td.path.string(), "", true}};

    wh::tui::TuiApp app;
    wh::cli::LiveTuiRuntime rt(app, opts, cfg, pm, disc, spaces);

    CHECK(any_msg_contains(app.state().messages, "[pickup]"),
          "startup surfaces subtle [pickup] context restoration note in chat");
    CHECK(any_msg_contains(app.state().messages, "20261213-030000-p0-startup.md"),
          "startup [pickup] note names restored handoff file");
    CHECK(any_log_contains(app.state().terminal_logs, "[pickup]"),
          "startup records [pickup] restoration in terminal logs");
}

// ============================================================================
// 5. SQLite MakoStore turn persistence + /resume across fresh TUI restart
// ============================================================================
void test_sqlite_resume_across_restart() {
    std::cout << "[TEST 5] SQLite MakoStore persistence + /resume restores previous session...\n";
    ScopedTempDir td("sqlite_resume");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.execution_mode = wh::AgentExecutionMode::Auto;

    wh::cli::CliOptions opts;
    opts.mock_mode = true;
    opts.workspace = td.path.string();

    // Session 1: run one real turn so MakoStore persists user + assistant turns
    {
        wh::ProfileManager pm(cfg);
        wh::DiscoveryResult disc;
        disc.ready_count = 1;
        std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"resume_ws", td.path.string(), "", true}};

        wh::tui::TuiApp app1;
        wh::cli::LiveTuiRuntime rt1(app1, opts, cfg, pm, disc, spaces);

        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_text("SQLite session persistence confirmed!");
        rt1.set_active_provider_for_test(mock);

        app1.on_submit_prompt("Remember secret token MAKO-P0-RESUME-42");
        CHECK(wait_until([&]() {
            app1.on_poll_tick(app1.state());
            return !rt1.is_turn_running() && !app1.state().live.active;
        }), "session 1 turn completed and persisted to MakoStore");
        CHECK(std::filesystem::exists(td.path / ".mako" / "mako.db"), ".mako/mako.db created");
    }

    // Session 2: fresh TUI runtime -> /resume restores turns from .mako/mako.db
    {
        wh::ProfileManager pm(cfg);
        wh::DiscoveryResult disc;
        disc.ready_count = 1;
        std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"resume_ws", td.path.string(), "", true}};

        wh::tui::TuiApp app2;
        wh::cli::LiveTuiRuntime rt2(app2, opts, cfg, pm, disc, spaces);

        CHECK(app2.state().messages.empty(), "fresh session starts with empty chat when no handoff exists");
        app2.on_submit_prompt("/resume");
        CHECK(any_msg_contains(app2.state().messages, "MAKO-P0-RESUME-42"),
              "/resume restored previous user turn from SQLite");
        CHECK(any_msg_contains(app2.state().messages, "SQLite session persistence confirmed!"),
              "/resume restored previous assistant turn from SQLite");
        CHECK(any_msg_contains(app2.state().messages, "[resume]"),
              "/resume reports session restoration summary");
    }
}

// ============================================================================
// 6. Dead [+ Claude] [+ Codex] [+ Gemini] buttons GONE from Demo & Live TUI
// ============================================================================
void test_no_dead_cli_buttons_in_tui_frames() {
    std::cout << "[TEST 6] Rendered Demo & Live initial TUI frames contain ZERO dead Claude/Codex/Gemini buttons...\n";

    auto assert_clean_frame = [](const std::string& frame, const char* label) {
        CHECK(frame.find("[+ Claude]") == std::string::npos, (std::string(label) + ": no [+ Claude]").c_str());
        CHECK(frame.find("[+ Codex]")  == std::string::npos, (std::string(label) + ": no [+ Codex]").c_str());
        CHECK(frame.find("[+ Gemini]") == std::string::npos, (std::string(label) + ": no [+ Gemini]").c_str());
        CHECK(frame.find("+Claude")    == std::string::npos, (std::string(label) + ": no +Claude").c_str());
        CHECK(frame.find("+Codex")     == std::string::npos, (std::string(label) + ": no +Codex").c_str());
        CHECK(frame.find("+Gemini")    == std::string::npos, (std::string(label) + ": no +Gemini").c_str());
    };

    // 6a. Demo TUI (populated state + empty Welcome screen) across wide/default/mobile viewports
    wh::tui::TuiApp demo_app;
    demo_app.populate_demo_state();
    demo_app.state().layout.left_width = 38;
    demo_app.state().left_width        = 38;
    assert_clean_frame(demo_app.render_plain_snapshot(140, 40), "demo 140x40");
    assert_clean_frame(demo_app.render_plain_snapshot(120, 36), "demo 120x36");

    demo_app.state().messages.clear();
    demo_app.state().pending_diffs.clear();
    const std::string demo_welcome = demo_app.render_plain_snapshot(120, 36);
    assert_clean_frame(demo_welcome, "demo welcome 120x36");
    CHECK(demo_welcome.find("[+ Terminal]")  != std::string::npos, "demo welcome keeps [+ Terminal]");
    CHECK(demo_welcome.find("[+ New Pane]") != std::string::npos, "demo welcome keeps [+ New Pane]");
    CHECK(demo_welcome.find("[+ Model]")    != std::string::npos, "demo welcome keeps [+ Model]");
    CHECK(demo_welcome.find("[+ New]")      != std::string::npos, "demo sidebar keeps [+ New]");

    // 6b. Live initial TUI screen (empty fresh workspace -> Welcome screen)
    ScopedTempDir td("live_initial");
    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.execution_mode = wh::AgentExecutionMode::Manual;

    wh::cli::CliOptions opts;
    opts.mock_mode = true;
    opts.workspace = td.path.string();

    wh::ProfileManager pm(cfg);
    wh::DiscoveryResult disc;
    disc.ready_count = 1;
    std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"clean_ws", td.path.string(), "", true}};

    wh::tui::TuiApp live_app;
    wh::cli::LiveTuiRuntime rt(live_app, opts, cfg, pm, disc, spaces);

    const std::string live_120 = live_app.render_plain_snapshot(120, 36);
    assert_clean_frame(live_120, "live initial 120x36");
    assert_clean_frame(live_app.render_plain_snapshot(140, 40), "live initial 140x40");
    assert_clean_frame(live_app.render_plain_snapshot(40, 20),  "live initial 40x20");
    CHECK(live_120.find("[+ Terminal]")  != std::string::npos, "live initial renders [+ Terminal]");
    CHECK(live_120.find("[+ New Pane]") != std::string::npos, "live initial renders [+ New Pane]");
    CHECK(live_120.find("[+ Model]")    != std::string::npos, "live initial renders [+ Model]");
    CHECK(live_120.find("[⚙ Setup]")     != std::string::npos, "live initial renders [⚙ Setup]");
    CHECK(live_120.find("[?]")           != std::string::npos, "live initial renders [?]");
}

// ============================================================================
// Helper: CapturingProvider that records all messages sent to stream_chat()
// ============================================================================
class CapturingProvider : public wh::LlmProvider {
    std::shared_ptr<wh::MockProvider> inner_;
    mutable std::mutex                mu_;
    std::vector<std::vector<wh::Message>> captured_;

public:
    explicit CapturingProvider(std::shared_ptr<wh::MockProvider> inner)
        : inner_(std::move(inner)) {}

    bool stream_chat(
        const std::vector<wh::Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const wh::HarnessConfig& cfg,
        const std::function<void(const wh::ProviderChunk&)>& on_chunk,
        std::string& err_out) override {
        {
            std::lock_guard<std::mutex> lk(mu_);
            captured_.push_back(messages);
        }
        return inner_->stream_chat(messages, tool_schemas_json, cfg, on_chunk, err_out);
    }

    std::string complete_smol(
        const std::string& prompt,
        const wh::HarnessConfig& cfg,
        std::string& err_out) override {
        return inner_->complete_smol(prompt, cfg, err_out);
    }

    bool poll_status(const wh::HarnessConfig& cfg, std::string& status_json_out) override {
        return inner_->poll_status(cfg, status_json_out);
    }

    std::vector<std::vector<wh::Message>> captured_calls() const {
        std::lock_guard<std::mutex> lk(mu_);
        return captured_;
    }
};

// ============================================================================
// 7 (H1): TUI Diff Reject & partial-hunk Accept on ALREADY-APPLIED diffs
// ============================================================================
void test_h1_applied_diff_reject_reverts_and_partial_hunks() {
    std::cout << "[TEST 7] H1: Already-applied diff [r] Reject reverts disk, unlinks new files, CAS-checks & supports partial hunks...\n";
    ScopedTempDir td("h1_applied_diff");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.execution_mode = wh::AgentExecutionMode::Auto;

    wh::cli::CliOptions opts;
    opts.mock_mode = true;
    opts.workspace = td.path.string();

    wh::ProfileManager pm(cfg);
    wh::DiscoveryResult disc;
    disc.ready_count = 1;
    std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"h1_ws", td.path.string(), "", true}};

    wh::tui::TuiApp app;
    wh::cli::LiveTuiRuntime rt(app, opts, cfg, pm, disc, spaces);

    // 7a. Already-applied edit to existing file -> [r] Reject MUST revert disk to before_content!
    const auto existing = td.path / "edit_me.txt";
    write_file_str(existing, "AFTER_MODIFIED\n");
    wh::FileDiff d_applied = wh::compute_file_diff("edit_me.txt", "BEFORE_ORIGINAL\n", "AFTER_MODIFIED\n");
    d_applied.applied = true;
    app.state().terminal_logs.clear();
    app.state().pending_diffs = {d_applied};
    app.state().active_diff_idx = 0;
    app.state().active_hunk_idx = 0;
    app.state().focused_pane    = 1;
    app.handle_event(wh::tui::InputEvent{wh::tui::Key::Char, "r", 0, 0, 0, 0, 0});

    CHECK(read_file_str(existing) == "BEFORE_ORIGINAL\n",
          "H1: [r] Reject on already-applied diff MUST revert file on disk to before_content");
    CHECK(app.state().pending_diffs.empty(), "H1: reverted diff removed from pending_diffs");
    CHECK(any_log_contains(app.state().terminal_logs, "[diff] reverted on disk:"),
          "H1: logs '[diff] reverted on disk:'");
    CHECK(!any_log_contains(app.state().terminal_logs, "no changes written"),
          "H1: MUST NEVER lie '(no changes written)' on already-applied diff");

    // 7b. Already-applied NEW file -> [r] Reject MUST unlink the newly created file cleanly!
    const auto created = td.path / "brand_new.txt";
    write_file_str(created, "NEW_CONTENT\n");
    wh::FileDiff d_new = wh::compute_file_diff("brand_new.txt", "", "NEW_CONTENT\n");
    d_new.applied     = true;
    d_new.is_new_file = true;
    app.state().terminal_logs.clear();
    app.state().pending_diffs = {d_new};
    app.state().active_diff_idx = 0;
    app.state().active_hunk_idx = 0;
    app.handle_event(wh::tui::InputEvent{wh::tui::Key::Char, "r", 0, 0, 0, 0, 0});

    CHECK(!std::filesystem::exists(created),
          "H1: [r] Reject on already-applied new file MUST unlink file from disk");
    CHECK(app.state().pending_diffs.empty(), "H1: unlinked new file diff removed from pending_diffs");
    CHECK(any_log_contains(app.state().terminal_logs, "[diff] reverted on disk:"),
          "H1: logs '[diff] reverted on disk:' after unlink");

    // 7c. Multi-hunk already-applied diff: hunk 0 [a] Accepted + hunk 1 [r] Rejected -> disk has ONLY hunk 0!
    auto make_20 = [](const std::string& first, const std::string& last) {
        std::ostringstream oss;
        oss << first << "\n";
        for (int i = 2; i <= 19; ++i) oss << "line_" << i << "\n";
        oss << last << "\n";
        return oss.str();
    };
    const std::string orig      = make_20("HEAD_OLD", "TAIL_OLD");
    const std::string both_new  = make_20("HEAD_NEW", "TAIL_NEW");
    const std::string head_only = make_20("HEAD_NEW", "TAIL_OLD");
    const auto multi_path = td.path / "applied_multi.txt";
    write_file_str(multi_path, both_new);

    wh::FileDiff d_multi = wh::compute_file_diff("applied_multi.txt", orig, both_new);
    d_multi.applied = true;
    CHECK(d_multi.hunks.size() == 2, "H1: multi-hunk already-applied diff has 2 hunks");
    app.state().terminal_logs.clear();
    app.state().pending_diffs = {d_multi};
    app.state().active_diff_idx = 0;
    app.state().active_hunk_idx = 0;
    app.handle_event(wh::tui::InputEvent{wh::tui::Key::Char, "a", 0, 0, 0, 0, 0});
    app.handle_event(wh::tui::InputEvent{wh::tui::Key::Char, "r", 0, 0, 0, 0, 0});

    CHECK(read_file_str(multi_path) == head_only,
          "H1: partial [a]+[r] on already-applied diff writes ONLY hunk 0 onto before_content");
    CHECK(app.state().pending_diffs.empty(), "H1: partial applied diff cleared from pending_diffs");

    // 7d. CAS conflict check: user edited disk AFTER apply -> [r] Reject MUST NOT clobber later user edit!
    write_file_str(existing, "USER_LATER_EDIT\n");
    app.state().terminal_logs.clear();
    app.state().pending_diffs = {d_applied};
    app.state().active_diff_idx = 0;
    app.state().active_hunk_idx = 0;
    app.handle_event(wh::tui::InputEvent{wh::tui::Key::Char, "r", 0, 0, 0, 0, 0});

    CHECK(read_file_str(existing) == "USER_LATER_EDIT\n",
          "H1: CAS conflict preserves later user edit on disk");
    CHECK(any_log_contains(app.state().terminal_logs, "conflict"),
          "H1: CAS failure logs conflict error");
    CHECK(!any_log_contains(app.state().terminal_logs, "reverted on disk"),
          "H1: CAS failure MUST NOT claim reverted on disk");
}

// ============================================================================
// 8 (H7): TUI honors configurable max_tool_rounds (passes -1, NOT hardcoded 6)
// ============================================================================
void test_h7_tui_honors_configurable_max_tool_rounds() {
    std::cout << "[TEST 8] H7: TUI passes -1 (configurable max_tool_rounds, NOT hardcoded 6)...\n";
    ScopedTempDir td("h7_tui_rounds");

    // 8a. max_tool_rounds = 12 -> 8 consecutive tool calls + final reply MUST all succeed!
    {
        wh::HarnessConfig cfg;
        cfg.provider        = "mock";
        cfg.workspace_dir   = td.path.string();
        cfg.execution_mode  = wh::AgentExecutionMode::Auto;
        cfg.max_tool_rounds = 12;

        wh::cli::CliOptions opts;
        opts.mock_mode = true;
        opts.workspace = td.path.string();

        wh::ProfileManager pm(cfg);
        wh::DiscoveryResult disc;
        disc.ready_count = 1;
        std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"rounds_ws", td.path.string(), "", true}};

        wh::tui::TuiApp app;
        wh::cli::LiveTuiRuntime rt(app, opts, cfg, pm, disc, spaces);

        auto mock = std::make_shared<wh::MockProvider>();
        // Distinct reads exercise the round budget without triggering the identical-output guard.
        for (int i = 0; i < 8; ++i) {
            const std::string name = "probe_" + std::to_string(i) + ".txt";
            write_file_str(td.path / name, name + "\n");
            mock->enqueue_tool_calls(
                {{"tc_r_" + std::to_string(i), "read_file", "{\"path\":\"" + name + "\"}"}},
                "", "");
        }
        mock->enqueue_text("All 8 tool rounds completed cleanly!");
        rt.set_active_provider_for_test(mock);

        app.on_submit_prompt("Run 8 tool rounds");
        CHECK(wait_until([&]() {
            app.on_poll_tick(app.state());
            return !rt.is_turn_running() && !app.state().live.active;
        }), "H7: 8-round TUI turn finished");

        CHECK(any_msg_contains(app.state().messages, "All 8 tool rounds completed cleanly!"),
              "H7: TUI completed >6 rounds (hardcoded 6 removed!)");
        CHECK(!any_msg_contains(app.state().messages, "Reached max tool rounds limit"),
              "H7: TUI did NOT prematurely hit hardcoded 6-round cap");
    }

    // 8b. max_tool_rounds = 2 -> hits cap at 2 rounds
    {
        wh::HarnessConfig cfg;
        cfg.provider        = "mock";
        cfg.workspace_dir   = td.path.string();
        cfg.execution_mode  = wh::AgentExecutionMode::Auto;
        cfg.max_tool_rounds = 2;

        wh::cli::CliOptions opts;
        opts.mock_mode = true;
        opts.workspace = td.path.string();

        wh::ProfileManager pm(cfg);
        wh::DiscoveryResult disc;
        disc.ready_count = 1;
        std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"rounds_cap_ws", td.path.string(), "", true}};

        wh::tui::TuiApp app;
        wh::cli::LiveTuiRuntime rt(app, opts, cfg, pm, disc, spaces);

        auto mock = std::make_shared<wh::MockProvider>();
        for (int i = 0; i < 5; ++i) {
            mock->enqueue_tool_calls(
                {{"tc_c_" + std::to_string(i), "list_files", "{}"}},
                "", "");
        }
        rt.set_active_provider_for_test(mock);

        app.on_submit_prompt("Hit 2-round cap");
        CHECK(wait_until([&]() {
            app.on_poll_tick(app.state());
            return !rt.is_turn_running() && !app.state().live.active;
        }), "H7: 2-round cap TUI turn finished");

        CHECK(any_msg_contains(app.state().messages, "Reached max tool rounds limit (2 rounds"),
              "H7: TUI respects configured max_tool_rounds = 2");
    }
}

// ============================================================================
// 9 (H8): Real TUI /resume & startup --resume restore AgentEngine history_
// ============================================================================
void test_h8_tui_resume_restores_real_engine_history_and_startup() {
    std::cout << "[TEST 9] H8: TUI /resume and startup --resume actually feed restored history to LLM provider...\n";
    ScopedTempDir td("h8_real_resume");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.execution_mode = wh::AgentExecutionMode::Auto;

    wh::cli::CliOptions opts;
    opts.mock_mode = true;
    opts.workspace = td.path.string();

    // Session 1: persist a real conversation turn in SQLite MakoStore
    {
        wh::ProfileManager pm(cfg);
        wh::DiscoveryResult disc;
        disc.ready_count = 1;
        std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"h8_ws", td.path.string(), "", true}};

        wh::tui::TuiApp app1;
        wh::cli::LiveTuiRuntime rt1(app1, opts, cfg, pm, disc, spaces);

        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_text("Stored secret MAKO-H8-REAL-HISTORY-99 safely.");
        rt1.set_active_provider_for_test(mock);

        app1.on_submit_prompt("Remember secret MAKO-H8-REAL-HISTORY-99");
        CHECK(wait_until([&]() {
            app1.on_poll_tick(app1.state());
            return !rt1.is_turn_running() && !app1.state().live.active;
        }), "H8: session 1 turn persisted");
    }

    // Session 2a: fresh TUI -> /resume -> next turn MUST send restored history to provider!
    {
        wh::ProfileManager pm(cfg);
        wh::DiscoveryResult disc;
        disc.ready_count = 1;
        std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"h8_ws", td.path.string(), "", true}};

        wh::tui::TuiApp app2;
        wh::cli::LiveTuiRuntime rt2(app2, opts, cfg, pm, disc, spaces);

        const uint32_t ctx_before = app2.state().cockpit.ctx_used_tokens;
        app2.on_submit_prompt("/resume");
        CHECK(app2.state().cockpit.ctx_used_tokens > ctx_before,
              "H8: /resume increases AgentEngine context tokens via restore_history()");

        auto inner = std::make_shared<wh::MockProvider>();
        inner->enqueue_text("Your secret is MAKO-H8-REAL-HISTORY-99.");
        auto cap = std::make_shared<CapturingProvider>(inner);
        rt2.set_active_provider_for_test(cap);

        app2.on_submit_prompt("What was my secret?");
        CHECK(wait_until([&]() {
            app2.on_poll_tick(app2.state());
            return !rt2.is_turn_running() && !app2.state().live.active;
        }), "H8: follow-up turn after /resume finished");

        auto calls = cap->captured_calls();
        CHECK(calls.size() == 1u, "H8: provider called once on follow-up turn");
        if (!calls.empty()) {
            bool saw_prior_user = false;
            bool saw_prior_asst = false;
            bool saw_new_user   = false;
            for (const auto& m : calls[0]) {
                if (m.role == wh::Role::User && m.content.find("MAKO-H8-REAL-HISTORY-99") != std::string::npos) {
                    saw_prior_user = true;
                }
                if (m.role == wh::Role::Assistant && m.content.find("Stored secret MAKO-H8-REAL-HISTORY-99") != std::string::npos) {
                    saw_prior_asst = true;
                }
                if (m.role == wh::Role::User && m.content.find("What was my secret?") != std::string::npos) {
                    saw_new_user = true;
                }
            }
            CHECK(saw_prior_user, "H8: /resume LLM call actually received restored User message!");
            CHECK(saw_prior_asst, "H8: /resume LLM call actually received restored Assistant message!");
            CHECK(saw_new_user,   "H8: /resume LLM call received new follow-up User message");
        }
    }

    // Session 2b: fresh TUI startup with opts.has_resume = true (`mako --resume`)!
    {
        wh::cli::CliOptions resume_opts = opts;
        resume_opts.has_resume        = true;
        resume_opts.resume_session_id = "last";

        wh::ProfileManager pm(cfg);
        wh::DiscoveryResult disc;
        disc.ready_count = 1;
        std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"h8_ws", td.path.string(), "", true}};

        wh::tui::TuiApp app3;
        wh::cli::LiveTuiRuntime rt3(app3, resume_opts, cfg, pm, disc, spaces);

        CHECK(any_msg_contains(app3.state().messages, "MAKO-H8-REAL-HISTORY-99"),
              "H8: TUI startup --resume populates UI messages immediately");

        auto inner = std::make_shared<wh::MockProvider>();
        inner->enqueue_text("Startup resume confirmed.");
        auto cap = std::make_shared<CapturingProvider>(inner);
        rt3.set_active_provider_for_test(cap);

        app3.on_submit_prompt("Check startup resume");
        CHECK(wait_until([&]() {
            app3.on_poll_tick(app3.state());
            return !rt3.is_turn_running() && !app3.state().live.active;
        }), "H8: follow-up turn after startup --resume finished");

        auto calls = cap->captured_calls();
        CHECK(calls.size() == 1u, "H8: startup --resume provider called once");
        if (!calls.empty()) {
            bool saw_prior_user = false;
            bool saw_prior_asst = false;
            for (const auto& m : calls[0]) {
                if (m.role == wh::Role::User && m.content.find("MAKO-H8-REAL-HISTORY-99") != std::string::npos) {
                    saw_prior_user = true;
                }
                if (m.role == wh::Role::Assistant && m.content.find("Stored secret MAKO-H8-REAL-HISTORY-99") != std::string::npos) {
                    saw_prior_asst = true;
                }
            }
            CHECK(saw_prior_user, "H8: startup --resume LLM call received restored User message!");
            CHECK(saw_prior_asst, "H8: startup --resume LLM call received restored Assistant message!");
        }
    }
}

// ============================================================================
// 10 (H10 TUI): TUI honors --profile X --model Y without overwriting back to prof.model
// ============================================================================
void test_h10_tui_profile_plus_model_precedence() {
    std::cout << "[TEST 10] H10: TUI spawn_pane_for_space honors --profile X --model Y...\n";
    ScopedTempDir td("h10_tui_prec");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.execution_mode = wh::AgentExecutionMode::Manual;

    wh::ProfileManager pm(cfg);
    wh::AccountProfile prof;
    prof.id             = "custom-prof";
    prof.label          = "Custom Profile";
    prof.kind           = wh::ProfileKind::WarpGrid;
    prof.endpoint       = "http://127.0.0.1:18080";
    prof.model          = "profile-default-model";
    prof.detected_ready = true;
    pm.add_or_update(prof);
    pm.set_default("custom-prof");

    wh::cli::CliOptions opts;
    opts.mock_mode        = true;
    opts.workspace        = td.path.string();
    opts.profile_arg      = "custom-prof";
    opts.explicit_profile = true;
    opts.model_name       = "cli-override-model-Y";
    opts.explicit_model   = true;

    wh::DiscoveryResult disc;
    disc.ready_count = 1;
    // Matches main.cpp: launch_spaces carries opts.profile_arg!
    std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"prec_ws", td.path.string(), opts.profile_arg, true}};

    wh::tui::TuiApp app;
    wh::cli::LiveTuiRuntime rt(app, opts, cfg, pm, disc, spaces);

    CHECK(app.state().model_label == "cli-override-model-Y",
          "H10: TUI preserves explicit --model Y when combined with --profile X");
}

// ============================================================================
// Wave 1: live cockpit while the turn is still running
// ============================================================================

// Round 1 books usage and calls a tool; round 2 streams some text and then waits for release().
class GatedProvider : public wh::LlmProvider {
public:
    std::atomic<bool> streaming{false};
    std::atomic<bool> released{false};

    bool stream_chat(const std::vector<wh::Message>&,
                     const std::vector<std::pair<std::string, std::string>>&,
                     const wh::HarnessConfig&,
                     const std::function<void(const wh::ProviderChunk&)>& on_chunk,
                     std::string&) override {
        wh::ProviderChunk c;
        c.has_usage = true;
        if (++round_ == 1) {
            c.tool_calls    = {wh::ToolCall{"t1", "list_files", "{}"}};
            c.finish_reason = "tool_calls";
            c.usage.prompt_tokens     = 5000;
            c.usage.cached_tokens     = 4000;
            c.usage.completion_tokens = 100;
            on_chunk(c);
            return true;
        }
        for (int i = 0; i < 40; ++i) {
            wh::ProviderChunk d;
            d.content_delta = "palavra ";
            on_chunk(d);
        }
        streaming.store(true);
        while (!released.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        c.finish_reason = "stop";
        c.usage.prompt_tokens     = 5200;
        c.usage.cached_tokens     = 5100;
        c.usage.completion_tokens = 40;
        on_chunk(c);
        return true;
    }

    std::string complete_smol(const std::string&, const wh::HarnessConfig&, std::string&) override { return "ok"; }

private:
    int round_ = 0;
};

void test_wave1_cockpit_is_live_mid_turn() {
    std::cout << "[TEST W1] Cockpit follows the engine on every tick, mid-turn, without WarpGrid...\n";
    ScopedTempDir td("w1_live_cockpit");
    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.execution_mode = wh::AgentExecutionMode::Auto;
    wh::cli::CliOptions opts;
    opts.mock_mode = true;
    opts.workspace = td.path.string();
    wh::ProfileManager pm(cfg);
    wh::DiscoveryResult disc;
    disc.ready_count = 1;
    std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"live_ws", td.path.string(), "", true}};

    wh::tui::TuiApp app;
    wh::cli::LiveTuiRuntime rt(app, opts, cfg, pm, disc, spaces);
    auto gated = std::make_shared<GatedProvider>();
    rt.set_active_provider_for_test(gated);

    app.on_submit_prompt("Liste os arquivos");
    const bool in_round2 = wait_until([&]() { return gated->streaming.load(); });
    CHECK(in_round2, "W1: second round is streaming");
    app.on_poll_tick(app.state());
    const auto mid = app.state().cockpit;
    CHECK(rt.is_turn_running(), "W1: the turn is still running while the cockpit is read");
    CHECK(mid.total_input_tokens == 5000u && mid.total_cached_tokens == 4000u,
          "W1: round 1 usage is already in the cockpit mid-turn");
    CHECK(mid.total_output_tokens > 100u, "W1: tokens still streaming are part of the session total");
    CHECK(mid.ctx_used_tokens >= 5100u, "W1: CTX follows the server count mid-turn");
    CHECK(app.state().live.round_sec <= app.state().live.elapsed_sec, "W1: round timer never exceeds the turn timer");

    gated->released.store(true);
    CHECK(wait_until([&]() {
        app.on_poll_tick(app.state());
        return !rt.is_turn_running() && !app.state().live.active;
    }), "W1: turn finished");
    const auto done = app.state().cockpit;
    CHECK(done.total_input_tokens == 10200u && done.total_output_tokens == 140u,
          "W1: totals settle on the engine's numbers (streaming tokens not counted twice)");
    CHECK(!app.state().gamification_badge.empty(), "W1: the turn produced a badge");
    CHECK(app.state().status_flash.find(app.state().gamification_badge) == std::string::npos,
          "W1: the turn toast does not repeat the badge the status bar already shows");
}

} // namespace

int main() {
    test_diff_accept_persists_new_content_to_disk();
    test_multihunk_accept_all_partial_and_error_safety();
    test_approved_manual_turn_persists_immediately();
    test_auto_pickup_on_tui_startup();
    test_sqlite_resume_across_restart();
    test_no_dead_cli_buttons_in_tui_frames();
    test_h1_applied_diff_reject_reverts_and_partial_hunks();
    test_h7_tui_honors_configurable_max_tool_rounds();
    test_h8_tui_resume_restores_real_engine_history_and_startup();
    test_h10_tui_profile_plus_model_precedence();
    test_wave1_cockpit_is_live_mid_turn();

    std::printf("\n[P0-TUI-Clean] %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
