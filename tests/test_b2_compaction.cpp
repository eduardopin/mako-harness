// Unit & stress tests for Workstream B2:
//   - GroundTruthLedger (crash-safe SHA-256 WAL, git state, git write-tree checkpoints + <50ms restore)
//   - ThreeTierCompactor (Level 0 pruning + path-traversal-safe read_artifact, Level 1 GT, Level 2 Auto-Handoff)
//   - 80-turn synthetic SLM stress test (effective_ctx = 16000, cache_hit_pct >= 85%, zero OOM)

#include "harness/compactor.hpp"
#include "harness/config.hpp"
#include "harness/json.hpp"
#include "harness/ledger.hpp"
#include "harness/sha256.hpp"
#include "harness/types.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define EXPECT_TRUE(cond) do { \
    if (cond) { ++g_passed; } \
    else { \
        ++g_failed; \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_TRUE(" #cond ")\n"; \
    } \
} while (0)

#define EXPECT_EQ(a, b) do { \
    auto _a = (a); auto _b = (b); \
    if (_a == _b) { ++g_passed; } \
    else { \
        ++g_failed; \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_EQ(" #a ", " #b ") got '" \
                  << _a << "' vs '" << _b << "'\n"; \
    } \
} while (0)

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag) {
        static std::atomic<uint64_t> seq{0};
        auto base = std::filesystem::temp_directory_path();
        path = base / ("wh_b2_" + tag + "_" + std::to_string(wh::ledger_detail::process_id()) +
                       "_" + std::to_string(seq.fetch_add(1)));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_text_file(const std::filesystem::path& p, const std::string& content) {
    std::error_code ec;
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << content;
}

std::string read_text_file(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Deterministic fast token counter (~4 chars/token, aligned to test thresholds)
uint32_t approx_tokens(const std::string& s) {
    if (s.empty()) return 0;
    return static_cast<uint32_t>((s.size() + 3) / 4);
}

std::string make_numbered_output(int num_lines, const std::string& prefix) {
    std::ostringstream os;
    for (int i = 1; i <= num_lines; ++i) {
        os << prefix << " line " << i << ": payload_data_0123456789_abcdef_xyz\n";
    }
    return os.str();
}

// ============================================================================
// Test 1: WAL Persistence + Crash-Resilient Trailing Garbage Recovery
// ============================================================================
void test_wal_persistence_and_crash_recovery() {
    std::cout << "[TEST] 1. GroundTruthLedger WAL persistence & crash recovery...\n";
    TempDir td("wal");

    {
        wh::GroundTruthLedger ledger;
        EXPECT_TRUE(ledger.open(td.path.string(), ".harness"));
        EXPECT_TRUE(ledger.is_open());

        // Outside a git repo: capture_git_state must gracefully return is_git_repo=false
        wh::GitState gs = ledger.capture_git_state();
        EXPECT_TRUE(!gs.is_git_repo);

        ledger.set_plan_steps({
            {"s1", "Read specification", wh::StepStatus::Done},
            {"s2", "Implement WAL ledger", wh::StepStatus::InProgress},
            {"s3", "Run stress tests", wh::StepStatus::Pending},
        });
        ledger.record_test_run("make test-b1", 0, "18/18 passed");
        ledger.record_test_run("make test-b2", 1, "1 failure in mock");
        ledger.record_edited_file("include/harness/ledger.hpp", 1, 120, "Implement WAL");
        ledger.record_decision("Use SHA-256 framed JSONL WAL for zero external deps");
        ledger.record_decision("Keep git checkpoints in temp index");

        wh::HandoffPacket hp;
        hp.seq = 1;
        hp.prev_ctx_tokens = 12500;
        hp.new_ctx_tokens = 2400;
        hp.smol_summary = "Completed WAL design, next implement compactor.";
        hp.file_path = ".harness/handoffs/h-1.json";
        ledger.record_handoff(hp);

        std::string md = ledger.render_ground_truth_markdown();
        EXPECT_TRUE(md.find("Read specification") != std::string::npos);
        EXPECT_TRUE(md.find("make test-b1") != std::string::npos);
        EXPECT_TRUE(md.find("include/harness/ledger.hpp:1-120") != std::string::npos);
        EXPECT_TRUE(md.find("SHA-256 framed JSONL WAL") != std::string::npos);
    }

    // Inject crash corruption into ledger.wal: bad checksum line + torn partial trailing line (no '\n')
    std::filesystem::path wal = td.path / ".harness" / "ledger.wal";
    EXPECT_TRUE(std::filesystem::exists(wal));
    {
        std::ofstream app(wal, std::ios::binary | std::ios::app);
        app << "25 0000000000000000000000000000000000000000000000000000000000000000 {\"type\":\"decision\",\"x\":1}\n";
        app << "999 deadbeef{\"type\":\"torn_crash_record"; // intentionally no trailing newline
    }

    // Reopen and verify full Ground Truth survived and corrupt lines were cleanly ignored
    {
        wh::GroundTruthLedger reloaded;
        EXPECT_TRUE(reloaded.open(td.path.string(), ".harness"));
        EXPECT_TRUE(reloaded.corrupt_lines_ignored() == 2);

        auto steps = reloaded.plan_steps();
        EXPECT_EQ(steps.size(), size_t(3));
        EXPECT_EQ(steps[0].id, std::string("s1"));
        EXPECT_TRUE(steps[0].status == wh::StepStatus::Done);
        EXPECT_TRUE(steps[1].status == wh::StepStatus::InProgress);
        EXPECT_TRUE(steps[2].status == wh::StepStatus::Pending);

        auto tests = reloaded.recent_tests();
        EXPECT_EQ(tests.size(), size_t(2));
        EXPECT_EQ(tests[0].command, std::string("make test-b1"));
        EXPECT_EQ(tests[0].exit_code, 0);
        EXPECT_EQ(tests[1].exit_code, 1);

        auto edits = reloaded.edited_files();
        EXPECT_EQ(edits.size(), size_t(1));
        EXPECT_EQ(edits[0].path, std::string("include/harness/ledger.hpp"));
        EXPECT_EQ(edits[0].end_line, 120);

        auto decs = reloaded.decisions();
        EXPECT_EQ(decs.size(), size_t(2));

        auto hos = reloaded.handoffs();
        EXPECT_EQ(hos.size(), size_t(1));
        EXPECT_EQ(hos[0].seq, uint32_t(1));
        EXPECT_EQ(reloaded.next_handoff_seq(), uint32_t(2));

        // Append after crash recovery to ensure truncated WAL accepts new records cleanly
        reloaded.record_decision("Post-crash recovery decision");
    }

    // Reopen a third time to verify post-crash append persisted with 0 new corruptions
    {
        wh::GroundTruthLedger third;
        EXPECT_TRUE(third.open(td.path.string(), ".harness"));
        EXPECT_EQ(third.corrupt_lines_ignored(), uint32_t(0));
        auto decs = third.decisions();
        EXPECT_EQ(decs.size(), size_t(3));
        EXPECT_EQ(decs[2], std::string("Post-crash recovery decision"));
    }
}

// ============================================================================
// Test 2: Real Git Repo Checkpoint & <50ms Restore (Zero Git Pollution)
// ============================================================================
void test_git_checkpoints_and_fast_restore() {
    std::cout << "[TEST] 2. Real git repo checkpoint & <50ms restore...\n";
    TempDir td("git");
    std::string qws = wh::ledger_detail::shell_quote(td.path.string());

    auto init = wh::ledger_detail::run_cmd(
        "git -C " + qws + " init -q && "
        "git -C " + qws + " config user.email test@warp.local && "
        "git -C " + qws + " config user.name WarpTest");
    EXPECT_EQ(init.exit_code, 0);

    write_text_file(td.path / ".gitignore", ".harness/\n");
    write_text_file(td.path / "main.cpp", "int main() { return 0; }\n");
    write_text_file(td.path / "src/util.hpp", "#pragma once\ninline int add(int a, int b) { return a + b; }\n");
    write_text_file(td.path / "README.md", "# Test Repo\n");

    auto commit = wh::ledger_detail::run_cmd(
        "git -C " + qws + " add -A && git -C " + qws + " commit -q -m 'initial commit'");
    EXPECT_EQ(commit.exit_code, 0);

    wh::GroundTruthLedger ledger;
    EXPECT_TRUE(ledger.open(td.path.string(), ".harness"));

    // Modify tracked file and create untracked file BEFORE checkpoint
    const std::string main_ckpt_bytes  = "int main() { return 42; } // pre-refactor\n";
    const std::string util_ckpt_bytes  = "#pragma once\ninline int add(int a, int b) { return a + b; }\n";
    const std::string draft_ckpt_bytes = "untracked design notes\nline 2\n";
    write_text_file(td.path / "main.cpp", main_ckpt_bytes);
    write_text_file(td.path / "draft.txt", draft_ckpt_bytes);

    std::string log_before    = wh::ledger_detail::run_cmd("git -C " + qws + " log --oneline").output;
    std::string status_before = wh::ledger_detail::run_cmd("git -C " + qws + " status --porcelain").output;

    wh::GitState gs = ledger.capture_git_state();
    EXPECT_TRUE(gs.is_git_repo);
    EXPECT_TRUE(!gs.branch.empty());
    EXPECT_TRUE(!gs.head_sha.empty());
    EXPECT_EQ(gs.diff_sha256.size(), size_t(64));
    EXPECT_EQ(gs.modified_files.size(), size_t(1));
    EXPECT_EQ(gs.modified_files[0], std::string("main.cpp"));
    EXPECT_EQ(gs.untracked_files.size(), size_t(1));
    EXPECT_EQ(gs.untracked_files[0], std::string("draft.txt"));

    // Create checkpoint: must NOT pollute git log or git status / staging area!
    wh::Checkpoint ckpt = ledger.create_checkpoint("before-refactor");
    EXPECT_EQ(ckpt.id, uint32_t(1));
    EXPECT_EQ(ckpt.tree_sha.size(), size_t(40));
    EXPECT_EQ(ckpt.head_sha, gs.head_sha);

    std::string log_after_ckpt    = wh::ledger_detail::run_cmd("git -C " + qws + " log --oneline").output;
    std::string status_after_ckpt = wh::ledger_detail::run_cmd("git -C " + qws + " status --porcelain").output;
    EXPECT_EQ(log_after_ckpt, log_before);
    EXPECT_EQ(status_after_ckpt, status_before);

    // Aggressively mutate workspace after checkpoint
    write_text_file(td.path / "main.cpp", "BROKEN CODE!!!\n");
    write_text_file(td.path / "draft.txt", "corrupted notes\n");
    std::filesystem::remove(td.path / "src/util.hpp");
    write_text_file(td.path / "junk_new.txt", "should disappear on restore\n");
    write_text_file(td.path / "new_dir/nested.txt", "nested junk\n");

    // Measure restore_checkpoint latency (must be < 50 ms)
    auto t0 = std::chrono::steady_clock::now();
    bool restored = ledger.restore_checkpoint(ckpt.id);
    auto t1 = std::chrono::steady_clock::now();
    double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    std::cout << "       restore_checkpoint elapsed: " << elapsed_ms << " ms\n";
    EXPECT_TRUE(restored);
    EXPECT_TRUE(elapsed_ms < 50.0);

    // Exact byte-for-byte restoration + clean removal of post-checkpoint files
    EXPECT_EQ(read_text_file(td.path / "main.cpp"), main_ckpt_bytes);
    EXPECT_EQ(read_text_file(td.path / "draft.txt"), draft_ckpt_bytes);
    EXPECT_EQ(read_text_file(td.path / "src/util.hpp"), util_ckpt_bytes);
    EXPECT_TRUE(!std::filesystem::exists(td.path / "junk_new.txt"));
    EXPECT_TRUE(!std::filesystem::exists(td.path / "new_dir/nested.txt"));
    EXPECT_TRUE(!std::filesystem::exists(td.path / "new_dir"));

    // Ledger WAL itself must survive restore untouched, and git history must be untouched
    EXPECT_TRUE(std::filesystem::exists(td.path / ".harness/ledger.wal"));
    std::string log_after_restore = wh::ledger_detail::run_cmd("git -C " + qws + " log --oneline").output;
    EXPECT_EQ(log_after_restore, log_before);

    // Non-existent checkpoint returns false
    EXPECT_TRUE(!ledger.restore_checkpoint(9999));

    // Reload ledger and confirm checkpoint survived in WAL
    wh::GroundTruthLedger reloaded;
    EXPECT_TRUE(reloaded.open(td.path.string(), ".harness"));
    auto ckpts = reloaded.checkpoints();
    EXPECT_EQ(ckpts.size(), size_t(1));
    if (!ckpts.empty()) {
        EXPECT_EQ(ckpts[0].tree_sha, ckpt.tree_sha);
    }

    // Also verify create_checkpoint + restore works when .harness/ is NOT listed in .gitignore
    {
        TempDir td_noignore("git_noignore");
        std::string q2 = wh::ledger_detail::shell_quote(td_noignore.path.string());
        EXPECT_EQ(wh::ledger_detail::run_cmd(
            "git -C " + q2 + " init -q && "
            "git -C " + q2 + " config user.email test@warp.local && "
            "git -C " + q2 + " config user.name WarpTest").exit_code, 0);
        write_text_file(td_noignore.path / "app.txt", "v1\n");
        EXPECT_EQ(wh::ledger_detail::run_cmd(
            "git -C " + q2 + " add -A && git -C " + q2 + " commit -q -m 'init'").exit_code, 0);

        wh::GroundTruthLedger l2;
        EXPECT_TRUE(l2.open(td_noignore.path.string(), ".harness"));
        auto c2 = l2.create_checkpoint("no-gitignore-ckpt");
        EXPECT_EQ(c2.id, uint32_t(1));
        EXPECT_EQ(c2.tree_sha.size(), size_t(40));
        write_text_file(td_noignore.path / "app.txt", "v2-corrupt\n");
        write_text_file(td_noignore.path / "temp_added.txt", "extra\n");
        EXPECT_TRUE(l2.restore_checkpoint(c2.id));
        EXPECT_EQ(read_text_file(td_noignore.path / "app.txt"), std::string("v1\n"));
        EXPECT_TRUE(!std::filesystem::exists(td_noignore.path / "temp_added.txt"));
        EXPECT_TRUE(std::filesystem::exists(td_noignore.path / ".harness/ledger.wal"));
    }
}

// ============================================================================
// Test 3: Level 0 Tool Output Pruning & Strict Artifact Path Traversal Defense
// ============================================================================
void test_level0_pruning_and_artifact_security() {
    std::cout << "[TEST] 3. Level 0 pruning & read_artifact security...\n";
    TempDir td("prune");

    wh::HarnessConfig cfg;
    cfg.workspace_dir           = td.path.string();
    cfg.harness_dir             = ".harness";
    cfg.prune_threshold_tokens  = 1500;
    cfg.prune_keep_recent_turns = 2;

    wh::ThreeTierCompactor compactor(td.path.string(), ".harness");

    std::string large_old    = make_numbered_output(260, "ctest");    // ~10.5 KB (~2600 tok)
    std::string small_old    = make_numbered_output(10, "ls");        // ~350 B (~88 tok)
    std::string large_recent = make_numbered_output(260, "build");    // ~10.5 KB (~2600 tok)
    std::string large_curr   = make_numbered_output(260, "analyze");  // ~10.5 KB (~2600 tok)

    EXPECT_TRUE(approx_tokens(large_old) > cfg.prune_threshold_tokens);
    EXPECT_TRUE(approx_tokens(small_old) < cfg.prune_threshold_tokens);

    std::vector<wh::Message> hist;
    {
        wh::Message sys;
        sys.role = wh::Role::System;
        sys.content = "Frozen system prompt.";
        sys.turn_index = 0;
        sys.token_count = approx_tokens(sys.content);
        hist.push_back(sys);
    }
    {
        wh::Message m;
        m.role = wh::Role::Tool;
        m.tool_name = "ctest";
        m.content = large_old;
        m.turn_index = 1;
        m.token_count = approx_tokens(m.content);
        hist.push_back(m);
    }
    {
        wh::Message m;
        m.role = wh::Role::Tool;
        m.tool_name = "ls";
        m.content = small_old;
        m.turn_index = 1;
        m.token_count = approx_tokens(m.content);
        hist.push_back(m);
    }
    {
        wh::Message m;
        m.role = wh::Role::Tool;
        m.tool_name = "build";
        m.content = large_recent;
        m.turn_index = 3;
        m.token_count = approx_tokens(m.content);
        hist.push_back(m);
    }
    {
        wh::Message m;
        m.role = wh::Role::Tool;
        m.tool_name = "analyze";
        m.content = large_curr;
        m.turn_index = 4;
        m.token_count = approx_tokens(m.content);
        hist.push_back(m);
    }

    // At current_turn = 4, only turn <= 2 (4 - 2) with > 1500 tok should be pruned
    auto res = compactor.prune_old_tool_outputs(hist, 4, cfg, approx_tokens);
    EXPECT_EQ(res.pruned_count, uint32_t(1));
    EXPECT_TRUE(res.tokens_saved > 2000);
    EXPECT_EQ(res.artifact_ids.size(), size_t(1));

    const std::string art_id = res.artifact_ids[0];
    EXPECT_EQ(art_id.size(), size_t(12));
    EXPECT_TRUE(wh::ThreeTierCompactor::is_valid_artifact_id(art_id));

    // Verify pruned message metadata and stub format
    EXPECT_TRUE(hist[1].pruned);
    EXPECT_EQ(hist[1].artifact_id, art_id);
    EXPECT_TRUE(hist[1].token_count < 120);
    EXPECT_TRUE(hist[1].content.find("[artifact:" + art_id) == 0);
    EXPECT_TRUE(hist[1].content.find("tool=\"ctest\"") != std::string::npos);
    EXPECT_TRUE(hist[1].content.find(".harness/artifacts/" + art_id + ".txt") != std::string::npos);
    EXPECT_TRUE(hist[1].content.find("tail: \"") != std::string::npos);

    // Small old output and recent large outputs MUST remain untouched
    EXPECT_TRUE(!hist[2].pruned);
    EXPECT_EQ(hist[2].content, small_old);
    EXPECT_TRUE(!hist[3].pruned);
    EXPECT_EQ(hist[3].content, large_recent);
    EXPECT_TRUE(!hist[4].pruned);
    EXPECT_EQ(hist[4].content, large_curr);

    // Idempotent re-run at same turn
    auto res2 = compactor.prune_old_tool_outputs(hist, 4, cfg, approx_tokens);
    EXPECT_EQ(res2.pruned_count, uint32_t(0));

    // Verify exact line slice read via read_artifact
    std::string slice = compactor.read_artifact(art_id, 10, 12);
    std::string expected_slice =
        "ctest line 10: payload_data_0123456789_abcdef_xyz\n"
        "ctest line 11: payload_data_0123456789_abcdef_xyz\n"
        "ctest line 12: payload_data_0123456789_abcdef_xyz";
    EXPECT_EQ(slice, expected_slice);

    // Path traversal & malformed artifact_id attacks must ALL be rejected
    EXPECT_EQ(compactor.read_artifact("../ledger.wal", 1, 50), std::string(""));
    EXPECT_EQ(compactor.read_artifact("../../etc/passwd", 1, 50), std::string(""));
    EXPECT_EQ(compactor.read_artifact("../artifacts/" + art_id, 1, 50), std::string(""));
    EXPECT_EQ(compactor.read_artifact("ABCDEF012345", 1, 50), std::string("")); // uppercase rejected
    EXPECT_EQ(compactor.read_artifact("short", 1, 50), std::string(""));
    EXPECT_EQ(compactor.read_artifact(art_id + "0", 1, 50), std::string(""));
    EXPECT_EQ(compactor.read_artifact("", 1, 50), std::string(""));
}

// ============================================================================
// Test 4: Level 2 Auto-Handoff (smol callback + deterministic fallback)
// ============================================================================
void test_level2_handoff_and_fallback() {
    std::cout << "[TEST] 4. Level 2 auto-handoff (smol + fallback)...\n";
    TempDir td("handoff");

    wh::GroundTruthLedger ledger;
    EXPECT_TRUE(ledger.open(td.path.string(), ".harness"));
    ledger.set_plan_steps({{"1", "Build core", wh::StepStatus::Done},
                           {"2", "Verify handoff", wh::StepStatus::InProgress}});
    ledger.record_decision("Preserve frozen prefix verbatim");

    wh::ThreeTierCompactor compactor(td.path.string(), ".harness");
    const std::string frozen_sys = "FROZEN_SYSTEM_PREFIX " + std::string(4000, 'S');
    uint32_t frozen_toks = approx_tokens(frozen_sys);

    std::vector<wh::Message> hist;
    wh::Message sys;
    sys.role = wh::Role::System;
    sys.content = frozen_sys;
    sys.token_count = frozen_toks;
    hist.push_back(sys);

    wh::Message u;
    u.role = wh::Role::User;
    u.turn_index = 1;
    u.content = "Run the full test suite and report issues.";
    u.token_count = approx_tokens(u.content);
    hist.push_back(u);

    wh::Message t;
    t.role = wh::Role::Tool;
    t.tool_name = "ctest";
    t.turn_index = 1;
    t.content = make_numbered_output(220, "unit_test");
    t.token_count = approx_tokens(t.content);
    hist.push_back(t);

    // Case A: smol callback throws -> deterministic fallback must recover cleanly
    auto failing_smol = [](const std::string&) -> std::string {
        throw std::runtime_error("smol slot unavailable");
    };
    wh::HandoffPacket p1 = compactor.perform_auto_handoff(hist, ledger, frozen_toks, approx_tokens, failing_smol);
    EXPECT_EQ(p1.seq, uint32_t(1));
    EXPECT_TRUE(!p1.smol_summary.empty());
    EXPECT_TRUE(p1.new_ctx_tokens < p1.prev_ctx_tokens);
    EXPECT_EQ(hist.size(), size_t(2));
    EXPECT_EQ(hist[0].content, frozen_sys); // Frozen prefix 100% untouched!
    EXPECT_EQ(p1.artifact_refs.size(), size_t(1));
    EXPECT_TRUE(std::filesystem::exists(p1.file_path));

    wh::Json parsed;
    EXPECT_TRUE(wh::Json::try_parse(read_text_file(p1.file_path), parsed));
    EXPECT_EQ(parsed.get("seq").as_int(), int64_t(1));
    EXPECT_EQ(parsed.get("plan_steps").as_arr().size(), size_t(2));
    EXPECT_EQ(parsed.get("artifact_refs").as_arr().size(), size_t(1));
}

// ============================================================================
// Test 5: 80-Turn Synthetic SLM Stress Test (effective_ctx = 16000)
// ============================================================================
void test_80_turn_slm_stress() {
    std::cout << "[TEST] 5. 80-turn synthetic SLM stress test (effective_ctx = 16000)...\n";
    TempDir td("stress80");
    std::string qws = wh::ledger_detail::shell_quote(td.path.string());

    auto init = wh::ledger_detail::run_cmd(
        "git -C " + qws + " init -q && "
        "git -C " + qws + " config user.email slm@warp.local && "
        "git -C " + qws + " config user.name SLMStress");
    EXPECT_EQ(init.exit_code, 0);
    write_text_file(td.path / ".gitignore", ".harness/\n");
    write_text_file(td.path / "engine.cpp", "// baseline\n");
    auto cm = wh::ledger_detail::run_cmd(
        "git -C " + qws + " add -A && git -C " + qws + " commit -q -m 'base'");
    EXPECT_EQ(cm.exit_code, 0);

    wh::HarnessConfig cfg;
    cfg.workspace_dir              = td.path.string();
    cfg.harness_dir                = ".harness";
    cfg.ctx_hard_limit             = 32768;
    cfg.ctx_effective_limit        = 16000;
    cfg.block_alignment            = 64;
    cfg.prune_threshold_tokens     = 1500;
    cfg.prune_keep_recent_turns    = 2;
    cfg.auto_handoff_effective_pct = 75.0f; // Auto-handoff at 12,000 tokens

    wh::GroundTruthLedger ledger;
    EXPECT_TRUE(ledger.open(td.path.string(), ".harness"));
    ledger.set_plan_steps({
        {"p1", "Analyze kernels", wh::StepStatus::Done},
        {"p2", "Implement Q5_K path", wh::StepStatus::InProgress},
        {"p3", "Run parity suite", wh::StepStatus::Pending},
    });

    wh::ThreeTierCompactor compactor(td.path.string(), ".harness");

    // Frozen static prefix: exact 2048 tokens (32 blocks of 64 tokens = 8192 bytes)
    const std::string frozen_prefix(2048 * 4, 'P');
    const uint32_t frozen_prefix_tokens = approx_tokens(frozen_prefix);
    EXPECT_EQ(frozen_prefix_tokens, uint32_t(2048));

    std::vector<wh::Message> history;
    {
        wh::Message sys;
        sys.role        = wh::Role::System;
        sys.content     = frozen_prefix;
        sys.turn_index  = 0;
        sys.token_count = frozen_prefix_tokens;
        history.push_back(sys);
    }

    // Simulated WarpGrid RadixPrefixCache (stores prefix-chained 64-token block hashes)
    // A block at index k hits iff its chained hash (hash(prev_chain || block_bytes)) exists in the radix tree!
    std::set<std::string> radix_cache;
    auto simulate_warpgrid_prefill = [&](const std::vector<wh::Message>& hist,
                                         uint64_t& total_cached,
                                         uint64_t& total_reread) {
        std::string flat;
        flat.reserve(65536);
        for (const auto& m : hist) {
            flat.append(m.content);
        }
        const size_t block_bytes = 64 * 4; // 64 tokens * 4 bytes/tok
        size_t n_blocks = flat.size() / block_bytes;
        size_t tail_bytes = flat.size() % block_bytes;

        std::string chain_hash = "ROOT";
        uint32_t cached = 0;
        uint32_t reread = 0;
        bool still_hitting = true;

        for (size_t b = 0; b < n_blocks; ++b) {
            std::string blk = flat.substr(b * block_bytes, block_bytes);
            chain_hash = wh::Sha256::hash_hex(chain_hash + "|" + blk, 32);
            if (still_hitting && radix_cache.count(chain_hash) > 0) {
                cached += 64;
            } else {
                still_hitting = false;
                radix_cache.insert(chain_hash);
                reread += 64;
            }
        }
        reread += static_cast<uint32_t>((tail_bytes + 3) / 4);
        total_cached += cached;
        total_reread += reread;
    };

    auto smol_summarizer = [](const std::string& prompt) -> std::string {
        // Concise deterministic ~100-token smol summary
        std::ostringstream os;
        os << "Summary of progress (prompt_bytes=" << prompt.size() << "):\n"
           << "- Completed prior tool diagnostics and recorded verified diffs in ledger.\n"
           << "- Next step: continue kernel implementation and run parity verification.\n";
        return os.str();
    };

    uint64_t total_cached = 0;
    uint64_t total_reread = 0;
    uint32_t max_ctx_seen = 0;
    uint32_t total_pruned = 0;
    uint32_t handoff_count = 0;

    // Seed initial prefill for frozen prefix
    simulate_warpgrid_prefill(history, total_cached, total_reread);

    for (uint32_t turn = 1; turn <= 80; ++turn) {
        // 1. User request -> Prefill #1 (model plans and emits tool call)
        wh::Message u;
        u.role = wh::Role::User;
        u.turn_index = turn;
        u.content = "Turn " + std::to_string(turn) + ": inspect module and verify build status.";
        u.token_count = approx_tokens(u.content);
        history.push_back(u);
        simulate_warpgrid_prefill(history, total_cached, total_reread);

        // 2. Assistant tool call + Tool output (every 3rd turn produces a large ~2100-token log)
        wh::Message a;
        a.role = wh::Role::Assistant;
        a.turn_index = turn;
        a.content = "Executing verification tool for turn " + std::to_string(turn) +
                    ". Checking invariants and test outputs carefully.";
        a.token_count = approx_tokens(a.content);
        history.push_back(a);

        wh::Message tool;
        tool.role = wh::Role::Tool;
        tool.turn_index = turn;
        tool.tool_name = (turn % 3 == 0) ? "run_tests" : "read_slice";
        if (turn % 3 == 0) {
            tool.content = make_numbered_output(175, "turn" + std::to_string(turn) + "_log");
        } else {
            tool.content = make_numbered_output(30, "turn" + std::to_string(turn) + "_out");
        }
        tool.token_count = approx_tokens(tool.content);
        history.push_back(tool);

        // Update Level 1 Ground Truth Ledger deterministically
        if (turn % 10 == 0) {
            ledger.record_test_run("ctest -R suite_" + std::to_string(turn), 0, "all passed");
            ledger.record_edited_file("engine.cpp", int(turn), int(turn + 15), "step " + std::to_string(turn));
            ledger.record_decision("Milestone reached at turn " + std::to_string(turn));
        }

        // Measure current context before Prefill #2
        uint32_t ctx_used = wh::ThreeTierCompactor::count_history_tokens(history, approx_tokens);

        // Compaction boundary policy (SPEC-02 §3.4):
        // Keep history strictly append-only while under 75% to maximize RadixPrefixCache hits.
        // At >= 75% effective_ctx (12,000 tok):
        //   1) First batch-prune old large tool outputs via Level 0 (0 LLM tokens).
        //   2) If pruning does not bring ctx back below the Green threshold (60%),
        //      avoid sawtooth prefix-cache thrashing and trigger Level 2 silent Auto-Handoff!
        if (wh::ThreeTierCompactor::should_auto_handoff(ctx_used, cfg)) {
            auto pr = compactor.prune_old_tool_outputs(history, turn, cfg, approx_tokens);
            total_pruned += pr.pruned_count;
            ctx_used = wh::ThreeTierCompactor::count_history_tokens(history, approx_tokens);

            float post_prune_pct = (100.0f * static_cast<float>(ctx_used)) /
                                   static_cast<float>(cfg.ctx_effective_limit);
            if (post_prune_pct >= 60.0f) {
                wh::HandoffPacket pkt = compactor.perform_auto_handoff(
                    history, ledger, frozen_prefix_tokens, approx_tokens, smol_summarizer, cfg);
                ++handoff_count;
                EXPECT_TRUE(pkt.new_ctx_tokens < pkt.prev_ctx_tokens);
                EXPECT_TRUE(pkt.new_ctx_tokens <= 4096); // Clean fresh session ~1-3K + frozen prefix
                ctx_used = wh::ThreeTierCompactor::count_history_tokens(history, approx_tokens);
            }
        }

        // Verify invariants on EVERY SINGLE TURN
        if (ctx_used > max_ctx_seen) max_ctx_seen = ctx_used;
        EXPECT_TRUE(ctx_used <= cfg.ctx_effective_limit);
        EXPECT_TRUE(!history.empty() && history[0].role == wh::Role::System);
        EXPECT_EQ(history[0].content, frozen_prefix);

        // Prefill #2: model consumes tool result (with RadixPrefixCache)
        simulate_warpgrid_prefill(history, total_cached, total_reread);
    }

    double cache_hit_pct = (total_cached + total_reread > 0)
        ? (100.0 * static_cast<double>(total_cached) / static_cast<double>(total_cached + total_reread))
        : 0.0;

    std::cout << "       80-turn results: max_ctx=" << max_ctx_seen << "/" << cfg.ctx_effective_limit
              << " pruned=" << total_pruned
              << " handoffs=" << handoff_count
              << " cache_hit=" << cache_hit_pct << "%\n";

    EXPECT_TRUE(max_ctx_seen <= cfg.ctx_effective_limit);
    EXPECT_TRUE(total_pruned >= 10);
    EXPECT_TRUE(handoff_count >= 2);
    EXPECT_TRUE(cache_hit_pct >= 85.0);

    // Validate every persisted .harness/handoffs/h-*.json file
    auto recorded_handoffs = ledger.handoffs();
    EXPECT_EQ(recorded_handoffs.size(), size_t(handoff_count));
    for (uint32_t seq = 1; seq <= handoff_count; ++seq) {
        std::filesystem::path hp = td.path / ".harness" / "handoffs" / ("h-" + std::to_string(seq) + ".json");
        EXPECT_TRUE(std::filesystem::exists(hp));
        wh::Json j;
        EXPECT_TRUE(wh::Json::try_parse(read_text_file(hp), j));
        EXPECT_EQ(j.get("seq").as_int(), int64_t(seq));
        EXPECT_TRUE(j.get("git").get("is_git_repo").as_bool());
        EXPECT_TRUE(!j.get("plan_steps").as_arr().empty());
        EXPECT_TRUE(!j.get("smol_summary").as_str().empty());
        EXPECT_TRUE(j.get("new_ctx_tokens").as_int() < j.get("prev_ctx_tokens").as_int());

        // Every referenced artifact in the handoff must be readable on disk
        for (const auto& ref : j.get("artifact_refs").as_arr()) {
            std::string art_text = compactor.read_artifact(ref.as_str(), 1, 3);
            EXPECT_TRUE(!art_text.empty());
        }
    }
}

void test_intra_turn_long_task_pruning() {
    std::cout << "[TEST 6] Intra-turn N0 pruning for long single-prompt tasks...\n";
    TempDir td("intraturn");
    wh::HarnessConfig cfg;
    cfg.workspace_dir          = td.path.string();
    cfg.harness_dir            = ".harness";
    cfg.prune_threshold_tokens = 200;
    cfg.ctx_hard_limit         = 8192;
    cfg.ctx_effective_limit    = 6144;

    wh::ThreeTierCompactor compactor(cfg.workspace_dir, cfg.harness_dir);
    auto count_fn = [](const std::string& s) -> uint32_t {
        return static_cast<uint32_t>((s.size() + 3) / 4);
    };

    // Simulate 1 single turn (all turn_index = 1) with 6 tool rounds reading large files
    std::vector<wh::Message> hist;
    wh::Message u;
    u.role = wh::Role::User;
    u.content = "Analyze all 6 large files in this repo";
    u.turn_index = 1;
    hist.push_back(u);

    std::string big_file(4000, 'x'); // ~1000 tokens each
    for (int i = 0; i < 6; ++i) {
        wh::Message a;
        a.role = wh::Role::Assistant;
        a.turn_index = 1;
        wh::ToolCall tc;
        tc.id = "tc_" + std::to_string(i);
        tc.name = "read_file";
        a.tool_calls.push_back(tc);
        hist.push_back(a);

        wh::Message t;
        t.role = wh::Role::Tool;
        t.tool_call_id = tc.id;
        t.tool_name = "read_file";
        t.content = "file_" + std::to_string(i) + ":\n" + big_file;
        t.turn_index = 1;
        t.token_count = count_fn(t.content);
        hist.push_back(t);
    }

    auto pr = compactor.prune_intra_turn_tool_outputs(hist, /*keep_recent_messages=*/4, cfg, count_fn);
    EXPECT_TRUE(pr.pruned_count >= 4);
    EXPECT_TRUE(pr.tokens_saved >= 3000);
    // Last 4 messages (last 2 assistant+tool pairs) MUST remain intact and unpruned!
    EXPECT_TRUE(!hist[hist.size() - 1].pruned);
    EXPECT_TRUE(!hist[hist.size() - 3].pruned);
    // Older tool outputs MUST be externalized to readable artifacts
    EXPECT_TRUE(hist[2].pruned);
    EXPECT_TRUE(!hist[2].artifact_id.empty());
    EXPECT_TRUE(!compactor.read_artifact(hist[2].artifact_id, 1, 2).empty());
}

} // namespace

int main() {
    test_wal_persistence_and_crash_recovery();
    test_git_checkpoints_and_fast_restore();
    test_level0_pruning_and_artifact_security();
    test_level2_handoff_and_fallback();
    test_80_turn_slm_stress();
    test_intra_turn_long_task_pruning();

    std::cout << "\n=== B2 Compaction & Ledger Tests: " << g_passed << " passed, "
              << g_failed << " failed ===\n";
    return g_failed == 0 ? 0 : 1;
}
