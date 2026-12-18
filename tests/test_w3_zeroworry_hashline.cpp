// Comprehensive test suite for MAKO Harness v4 Wave 3 — Decision 6A (Zero-Worry Token Economy & Hashline):
//   1. Fix B1: Zero duplicate [TOOLS] JSON schemas in Zone 1 + Deferred Tool Index + tool_search
//   2. Fix B2: Ingestion-time offload to .mako/artifacts/<sha12>.txt + Payback-gated batch Microcompact N0
//              + Strict Pi Invariant (never split/orphan Assistant(tool_calls)/Tool pairs)
//   3. Fix B3: Zero stray Role::User injected after Role::Tool in multi-round tool loops
//   4. Oh My Pi Hashline Edit: LINE#HH| slicing, replace_range/insert_after/delete_range, atomic multi-hunk,
//      surgical mismatch rejection with updated context, >= 40% measured output token savings vs full rewrite
//   5. Silent Auto-Handoff & Next-Day Auto-Pickup N2: append-only .mako/handoffs/YYYYMMDD-HHMMSS-<slug>.md
//      + next-session auto-pickup (<2.5K tok) + exact Git drift detection ("clean match", "HEAD moved 2 commits ahead")
//   6. Rescued USD Billing Tracking + Microcompact Payback Economics in CockpitEngine

#include "harness/agent_loop.hpp"
#include "harness/cache_guardian.hpp"
#include "harness/cli_providers.hpp"
#include "harness/cockpit.hpp"
#include "harness/compactor.hpp"
#include "harness/hashline.hpp"
#include "harness/ledger.hpp"
#include "harness/provider.hpp"
#include "harness/tokenizer.hpp"
#include "harness/tools.hpp"
#include "harness/types.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <sys/stat.h>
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
        double _va = static_cast<double>(a);                                                  \
        double _vb = static_cast<double>(b);                                                  \
        if (std::fabs(_va - _vb) <= static_cast<double>(eps)) {                               \
            ++g_passed;                                                                       \
        } else {                                                                              \
            ++g_failed;                                                                       \
            std::fprintf(stderr, "[FAIL] %s:%d: CHECK_NEAR(%.8f, %.8f, eps=%.8f)\n",          \
                         __FILE__, __LINE__, _va, _vb, static_cast<double>(eps));             \
        }                                                                                     \
    } while (0)

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(const std::string& tag) {
        static std::atomic<uint64_t> seq{0};
        path = std::filesystem::temp_directory_path() /
               ("mako_w3_zw_" + tag + "_" + std::to_string(wh::ledger_detail::process_id()) +
                "_" + std::to_string(seq.fetch_add(1)));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_file_str(const std::filesystem::path& p, const std::string& content) {
    std::error_code ec;
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string read_file_str(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

uint32_t approx_tokens(const std::string& s) {
    return s.empty() ? 0u : static_cast<uint32_t>((s.size() + 3) / 4);
}

// ============================================================================
// Test 1: Fix B1 — Zero Duplicate [TOOLS] JSON Schemas + Deferred Tool Index
// ============================================================================
void test_b1_deferred_tool_index_zero_duplication() {
    std::cout << "[TEST 1] Fix B1: Deferred Tool Index & zero duplicate [TOOLS] JSON schemas...\n";
    ScopedTempDir td("b1");

    wh::FastTokenizer tok;
    wh::ToolRegistry reg(td.path.string());

    // Measure legacy full-schema Zone 1 vs new Deferred Tool Index Zone 1
    auto full_schemas = reg.get_tool_schemas(/*include_extended=*/true);
    auto mem_schemas  = wh::memory_tool_schemas_json();
    full_schemas.insert(full_schemas.end(), mem_schemas.begin(), mem_schemas.end());

    const std::string sys_prompt =
        "You are mako, a deterministic C++20 coding agent. Keep edits surgical and concise.";

    wh::PrefixCacheGuardian legacy_guard(64, true);
    auto legacy_fr = legacy_guard.freeze_static_prefix(sys_prompt, full_schemas, tok);

    wh::HarnessConfig cfg;
    cfg.provider      = "mock";
    cfg.workspace_dir = td.path.string();
    cfg.safety_mode   = wh::SafetyMode::AutoWorktree;
    auto mock = std::make_shared<wh::MockProvider>();

    wh::AgentEngine eng(cfg, mock);
    eng.freeze_static_prefix(sys_prompt);

    const std::string& z1 = eng.frozen_prefix();
    // Zone 1 uses compact [TOOLS_INDEX] and NEVER duplicates raw JSON tool schemas!
    CHECK(z1.find("[TOOLS_INDEX]") != std::string::npos);
    CHECK(z1.find("[TOOLS]\n") == std::string::npos);
    CHECK(z1.find("\"type\":\"function\"") == std::string::npos);
    CHECK(z1.find("\"parameters\"") == std::string::npos);
    CHECK(z1.find("edit_file_hashline") != std::string::npos);
    CHECK(z1.find("read_file_hashline") != std::string::npos);
    CHECK(z1.find("tool_search") != std::string::npos);

    const uint32_t indexed_toks = eng.guardian().frozen_token_count();
    CHECK(indexed_toks > 0 && (indexed_toks % 64u) == 0u);
    CHECK(indexed_toks < legacy_fr.token_count);

    const uint32_t saved_toks = legacy_fr.token_count - indexed_toks;
    const double saved_pct = 100.0 * static_cast<double>(saved_toks) / static_cast<double>(legacy_fr.token_count);
    std::cout << "  [B1 metric] Zone 1 legacy full-schema=" << legacy_fr.token_count
              << " tok -> deferred index=" << indexed_toks
              << " tok (saved " << saved_toks << " tok, -" << saved_pct << "%)\n";
    CHECK(saved_pct >= 50.0);

    // On-demand tool_search loads full JSON schema without mutating Zone 1!
    auto sr = reg.tool_search("hashline");
    CHECK(sr.exit_code == 0);
    CHECK(sr.output.find("\"edit_file_hashline\"") != std::string::npos);
    CHECK(sr.output.find("\"read_file_hashline\"") != std::string::npos);
    CHECK(sr.output.find("\"parameters\"") != std::string::npos);
    CHECK(eng.guardian().mutation_count() == 0);
}

// ============================================================================
// Test 2: Fix B2 — Ingestion Offload + Payback Gate + Strict Pi Invariant
// ============================================================================
void test_b2_ingestion_offload_payback_and_pi_invariant() {
    std::cout << "[TEST 2] Fix B2: Ingestion offload, payback-gated N0 & Pi Invariant...\n";
    ScopedTempDir td("b2");

    wh::HarnessConfig cfg;
    cfg.workspace_dir           = td.path.string();
    cfg.harness_dir             = ".harness";
    cfg.prune_threshold_tokens  = 400;
    cfg.prune_keep_recent_turns = 2;

    // 2A. Ingestion-time offload for >80-line build/test log
    std::ostringstream big_log;
    big_log << "=== Running MAKO test suite ===\n";
    for (int i = 1; i <= 140; ++i) {
        if (i == 42) {
            big_log << "src/core/foo.cpp:42:10: error: expected ';' before '}' token\n";
        } else if (i == 95) {
            big_log << "[FAIL] test_alpha: CHECK(x == 42) failed\n";
        } else {
            big_log << "Compiling unit_" << i << ".cpp ... [ok] verbose build trace line " << i << " padding_0123456789\n";
        }
    }
    big_log << "SUMMARY: 138 passed, 2 failed (FAIL)\n";
    const std::string raw_log = big_log.str();

    wh::ThreeTierCompactor compactor(td.path.string(), ".harness");
    auto off = compactor.offload_tool_output_on_ingest("run_command", raw_log, cfg, approx_tokens, 80);
    CHECK(off.offloaded);
    CHECK(wh::ThreeTierCompactor::is_valid_artifact_id(off.artifact_id));
    CHECK(std::filesystem::exists(td.path / ".mako" / "artifacts" / (off.artifact_id + ".txt")));
    CHECK(off.content.find("[artifact:" + off.artifact_id + "]") != std::string::npos);
    CHECK(off.content.find("error: expected ';'") != std::string::npos);
    CHECK(off.content.find("[FAIL] test_alpha") != std::string::npos);
    CHECK(off.content.find("SUMMARY: 138 passed, 2 failed") != std::string::npos);
    CHECK(off.out_tokens < off.raw_tokens);

    const double ingest_save_pct =
        100.0 * static_cast<double>(off.raw_tokens - off.out_tokens) / static_cast<double>(off.raw_tokens);
    std::cout << "  [B2 metric] Log ingestion offload: " << off.raw_tokens
              << " -> " << off.out_tokens << " tok (-" << ingest_save_pct << "%)\n";
    CHECK(ingest_save_pct >= 60.0);

    // read_artifact transparently reads .mako/artifacts/<sha12>.txt!
    std::string slice = compactor.read_artifact(off.artifact_id, 43, 43);
    CHECK(slice.find("error: expected ';'") != std::string::npos);

    // 2B. Payback Gate Math (S * w_read * E[T] > R * (w_write - w_read), 1.25W / 0.1R)
    // Case 1: Unprofitable cache-bust -> S=2000, R=3000, E[T]=4 -> 2000*0.1*4=800 < 3000*1.15=3450
    CHECK(!wh::CockpitEngine::microcompact_payback_positive(2000, 3000, 4.0));
    CHECK(wh::CockpitEngine::microcompact_net_savings_weighted(2000, 3000, 4.0) < 0.0);

    // Case 2: Profitable batch -> S=16000, R=400, E[T]=4 -> 16000*0.1*4=6400 > 400*1.15=460
    CHECK(wh::CockpitEngine::microcompact_payback_positive(16000, 400, 4.0));
    CHECK(wh::CockpitEngine::microcompact_net_savings_weighted(16000, 400, 4.0) > 5900.0);

    // Verify should_run_microcompact_batch blocks unprofitable cache-bust in real history!
    {
        std::vector<wh::Message> hist;
        wh::Message asst1;
        asst1.role = wh::Role::Assistant;
        asst1.turn_index = 1;
        asst1.tool_calls.push_back({"c1", "grep_search", "{}"});
        asst1.content = "Searching";
        hist.push_back(asst1);

        wh::Message tool1;
        tool1.role = wh::Role::Tool;
        tool1.turn_index = 1;
        tool1.tool_call_id = "c1";
        tool1.tool_name = "grep_search";
        tool1.content = std::string(3200, 'A'); // ~800 tokens (> threshold 400)
        tool1.token_count = approx_tokens(tool1.content);
        hist.push_back(tool1);

        // Large suffix after tool1 (~3000 tokens): busting cache would lose money!
        wh::Message tail_u;
        tail_u.role = wh::Role::User;
        tail_u.turn_index = 4;
        tail_u.content = std::string(12000, 'B'); // ~3000 tokens
        tail_u.token_count = approx_tokens(tail_u.content);
        hist.push_back(tail_u);

        wh::ThreeTierCompactor::MicrocompactDecision dec;
        auto pr = compactor.run_payback_gated_microcompact(hist, 5, cfg, approx_tokens, 4.0, false, &dec);
        CHECK(!dec.should_run);
        CHECK(dec.net_weighted_savings < 0.0);
        CHECK(pr.pruned_count == 0);
        CHECK(!hist[1].pruned); // Zone 2 untouched! Zero cache bust!
    }

    // Verify should_run_microcompact_batch ALLOWS profitable batch when S*0.1*E[T] > R*1.15!
    {
        std::vector<wh::Message> hist;
        wh::Message asst1;
        asst1.role = wh::Role::Assistant;
        asst1.turn_index = 1;
        asst1.tool_calls.push_back({"c1", "read_file", "{}"});
        hist.push_back(asst1);

        wh::Message tool1;
        tool1.role = wh::Role::Tool;
        tool1.turn_index = 1;
        tool1.tool_call_id = "c1";
        tool1.tool_name = "read_file";
        tool1.content = std::string(40000, 'C'); // ~10,000 tokens
        tool1.token_count = approx_tokens(tool1.content);
        hist.push_back(tool1);

        wh::Message tail_u;
        tail_u.role = wh::Role::User;
        tail_u.turn_index = 5;
        tail_u.content = "Short follow-up question."; // ~7 tokens suffix R!
        tail_u.token_count = approx_tokens(tail_u.content);
        hist.push_back(tail_u);

        wh::ThreeTierCompactor::MicrocompactDecision dec;
        auto pr = compactor.run_payback_gated_microcompact(hist, 5, cfg, approx_tokens, 4.0, false, &dec);
        CHECK(dec.should_run);
        CHECK(dec.net_weighted_savings > 0.0);
        CHECK(pr.pruned_count == 1);
        CHECK(hist[1].pruned);
        CHECK(wh::ThreeTierCompactor::has_valid_pi_tool_pairs(hist));
    }

    // 2C. Strict Pi Invariant: NEVER split Assistant(tool_calls) from its Tool results!
    {
        std::vector<wh::Message> hist;
        wh::Message s; s.role = wh::Role::System; s.content = "SYS"; hist.push_back(s);
        wh::Message u1; u1.role = wh::Role::User; u1.turn_index = 1; u1.content = "Turn 1"; hist.push_back(u1);

        wh::Message a2;
        a2.role = wh::Role::Assistant;
        a2.turn_index = 2;
        a2.tool_calls.push_back({"tc_a", "read_file", "{}"});
        a2.tool_calls.push_back({"tc_b", "grep_search", "{}"});
        hist.push_back(a2);

        wh::Message t2a; t2a.role = wh::Role::Tool; t2a.turn_index = 2; t2a.tool_call_id = "tc_a"; t2a.content = "res A"; hist.push_back(t2a);
        wh::Message t2b; t2b.role = wh::Role::Tool; t2b.turn_index = 2; t2b.tool_call_id = "tc_b"; t2b.content = "res B"; hist.push_back(t2b);
        wh::Message u3; u3.role = wh::Role::User; u3.turn_index = 3; u3.content = "Turn 3"; hist.push_back(u3);

        CHECK(wh::ThreeTierCompactor::has_valid_pi_tool_pairs(hist));

        // Desired split landing on Tool(tc_b) [idx=4] or Tool(tc_a) [idx=3] MUST walk back to Asst [idx=2]!
        CHECK(wh::ThreeTierCompactor::find_safe_pi_split_index(hist, 1, 4) == 2u);
        CHECK(wh::ThreeTierCompactor::find_safe_pi_split_index(hist, 1, 3) == 2u);

        // Orphan Tool message MUST be rejected by has_valid_pi_tool_pairs!
        std::vector<wh::Message> broken = {s, u1, t2a, u3};
        CHECK(!wh::ThreeTierCompactor::has_valid_pi_tool_pairs(broken));

        // Mismatched tool_call_id MUST be rejected by has_valid_pi_tool_pairs!
        wh::Message t_wrong = t2a;
        t_wrong.tool_call_id = "tc_unknown";
        std::vector<wh::Message> mismatched = {s, u1, a2, t_wrong};
        CHECK(!wh::ThreeTierCompactor::has_valid_pi_tool_pairs(mismatched));
    }
}

// ============================================================================
// Test 3: Fix B3 — Message Ordering Violation (No Stray Role::User after Tool)
// ============================================================================
void test_b3_message_ordering_after_tool() {
    std::cout << "[TEST 3] Fix B3: Strict Assistant(tool_call)->Tool ordering (no stray User)...\n";
    ScopedTempDir td("b3");
    write_file_str(td.path / "demo.cpp", "int alpha = 1;\nint beta = 2;\n");

    // Initialize git repo so AgentEngine would previously inject [live_git ...] dyn_tail every round!
    std::string qws = wh::ledger_detail::shell_quote(td.path.string());
    CHECK(wh::ledger_detail::run_cmd(
              "git -C " + qws + " init -q && "
              "git -C " + qws + " config user.email t@t.local && "
              "git -C " + qws + " config user.name T && "
              "git -C " + qws + " add -A && "
              "git -C " + qws + " commit -q -m init")
              .exit_code == 0);

    // 3A. Direct PrefixCacheGuardian::build_guarded_messages check with history ending in Role::Tool
    {
        wh::FastTokenizer tok;
        wh::PrefixCacheGuardian guard(64, true);
        auto fr = guard.freeze_static_prefix_indexed("System prompt.", {{"read_file", "Read file"}}, tok);

        std::vector<wh::Message> hist;
        wh::Message u; u.role = wh::Role::User; u.content = "Inspect demo.cpp"; hist.push_back(u);
        wh::Message a; a.role = wh::Role::Assistant; a.tool_calls.push_back({"call_1", "read_file", "{}"}); hist.push_back(a);
        wh::Message t; t.role = wh::Role::Tool; t.tool_call_id = "call_1"; t.tool_name = "read_file"; t.content = "1: int alpha = 1;"; hist.push_back(t);

        auto wire = guard.build_guarded_messages(fr.aligned_prefix, hist, "[live_git branch=main]", tok);
        // MUST end with Role::Tool — NEVER push a stray Role::User after Role::Tool!
        CHECK(wire.size() == 4u);
        CHECK(wire.back().role == wh::Role::Tool);
        CHECK(wh::ThreeTierCompactor::has_valid_pi_tool_pairs(wire));
    }

    // 3B. Multi-round AgentEngine tool loop check via MockProvider recorded_requests
    {
        wh::HarnessConfig cfg;
        cfg.provider      = "mock";
        cfg.workspace_dir = td.path.string();
        cfg.safety_mode   = wh::SafetyMode::AutoWorktree;

        auto mock = std::make_shared<wh::MockProvider>();
        // Round 0: call read_file_hashline
        mock->enqueue_tool_calls({{"call_r0", "read_file_hashline", R"({"path":"demo.cpp"})"}});
        // Round 1: call list_files
        mock->enqueue_tool_calls({{"call_r1", "list_files", R"({"dir":"."})"}});
        // Round 2: final answer
        mock->enqueue_text("All done cleanly.");

        wh::AgentEngine eng(cfg, mock);
        auto tr = eng.run_turn("Read demo.cpp and list files", {}, 4, false);
        CHECK(tr.ok);
        CHECK(tr.tool_calls_executed == 2);
        CHECK(mock->recorded_requests().size() == 3u);

        // Request 0 (round 0): [System, User] -> no consecutive User -> User!
        const auto& req0 = mock->recorded_requests()[0];
        CHECK(req0.size() == 2u);
        CHECK(req0[0].role == wh::Role::System);
        CHECK(req0[1].role == wh::Role::User);

        // Request 1 (round 1): MUST end on Role::Tool (NO stray Role::User after Role::Tool!)
        const auto& req1 = mock->recorded_requests()[1];
        CHECK(req1.back().role == wh::Role::Tool);
        CHECK(req1.back().tool_call_id == "call_r0");
        CHECK(wh::ThreeTierCompactor::has_valid_pi_tool_pairs(req1));

        // Request 2 (round 2): MUST end on Role::Tool (NO stray Role::User after Role::Tool!)
        const auto& req2 = mock->recorded_requests()[2];
        CHECK(req2.back().role == wh::Role::Tool);
        CHECK(req2.back().tool_call_id == "call_r1");
        CHECK(wh::ThreeTierCompactor::has_valid_pi_tool_pairs(req2));
    }
}

// ============================================================================
// Test 4: Oh My Pi Hashline Edit Protocol + Measured Token Savings >= 40%
// ============================================================================
void test_hashline_edit_protocol_and_token_savings() {
    std::cout << "[TEST 4] Oh My Pi Hashline Edit: anchors, atomic multi-hunk, mismatch reject & token savings...\n";
    ScopedTempDir td("hashline");

    // 4A. Hash stability & indentation tolerance + content sensitivity
    const std::string h_a = wh::compute_line_hash("    int value = 42;");
    const std::string h_b = wh::compute_line_hash("\tint value = 42;   \r");
    const std::string h_c = wh::compute_line_hash("    int value = 43;");
    CHECK(h_a.size() == 2u);
    CHECK(h_a == h_b); // Indentation/trailing whitespace normalized!
    CHECK(h_a != h_c); // Content drift caught!

    // 4B. format_hashline_slice & parse_hashline_anchor
    const std::string src =
        "int a = 1;\n"
        "int b = 2;\n"
        "int c = 3;\n"
        "int d = 4;\n"
        "int e = 5;\n"
        "int f = 6;\n";

    std::string slice = wh::format_hashline_slice(src, 2, 4);
    std::string ref2 = "2#" + wh::compute_line_hash("int b = 2;");
    std::string ref3 = "3#" + wh::compute_line_hash("int c = 3;");
    std::string ref4 = "4#" + wh::compute_line_hash("int d = 4;");
    std::string ref5 = "5#" + wh::compute_line_hash("int e = 5;");
    std::string ref6 = "6#" + wh::compute_line_hash("int f = 6;");
    CHECK(slice.find(ref2 + "|int b = 2;\n") != std::string::npos);
    CHECK(slice.find(ref3 + "|int c = 3;\n") != std::string::npos);
    CHECK(slice.find(ref4 + "|int d = 4;\n") != std::string::npos);
    CHECK(slice.find("1#") == std::string::npos);
    CHECK(slice.find("5#") == std::string::npos);

    wh::HashlineAnchor parsed;
    CHECK(wh::parse_hashline_anchor(ref3 + "|int c = 3;", parsed));
    CHECK(parsed.line == 3 && parsed.hash == wh::compute_line_hash("int c = 3;"));

    // 4C. Multi-hunk atomic apply: replace_range + insert_after + delete_range in ONE call!
    std::vector<wh::HashlineEditOp> ops = {
        {wh::HashlineOpKind::ReplaceRange, ref2, ref3, "int b = 20;\nint c = 30;"},
        {wh::HashlineOpKind::InsertAfter,  ref4, "",   "int d_extra = 45;"},
        {wh::HashlineOpKind::DeleteRange,  ref6, ref6, ""}
    };
    auto res = wh::apply_hashline_edits(src, ops);
    CHECK(res.ok);
    CHECK(res.ops_applied == 3u);
    const std::string expected =
        "int a = 1;\n"
        "int b = 20;\n"
        "int c = 30;\n"
        "int d = 4;\n"
        "int d_extra = 45;\n"
        "int e = 5;\n";
    CHECK(res.content == expected);

    // 4D. Surgical rejection on hash mismatch (ZERO silent corruption, exact line + updated context!)
    std::string drifted = src;
    drifted.replace(drifted.find("int e = 5;"), 10, "int e = 999;");
    std::vector<wh::HashlineEditOp> stale_ops = {
        {wh::HashlineOpKind::ReplaceRange, ref2, ref2, "int b = 200;"},
        {wh::HashlineOpKind::ReplaceRange, ref5, ref5, "int e = 500;"} // STALE HASH!
    };
    auto bad = wh::apply_hashline_edits(drifted, stale_ops);
    CHECK(!bad.ok);
    CHECK(bad.content.empty()); // Atomic rejection: hunk 1 was NOT partially applied!
    CHECK(bad.mismatched_line == 5);
    CHECK(bad.expected_hash == wh::compute_line_hash("int e = 5;"));
    CHECK(bad.actual_hash == wh::compute_line_hash("int e = 999;"));
    CHECK(bad.error.find("hashline_mismatch: line 5") != std::string::npos);
    CHECK(bad.mismatch_context.find("5#" + bad.actual_hash + "|int e = 999;") != std::string::npos);

    // 4E. Overlap rejection
    std::vector<wh::HashlineEditOp> overlap_ops = {
        {wh::HashlineOpKind::ReplaceRange, ref2, ref4, "int x = 0;"},
        {wh::HashlineOpKind::DeleteRange,  ref3, ref5, ""}
    };
    auto ov = wh::apply_hashline_edits(src, overlap_ops);
    CHECK(!ov.ok);
    CHECK(ov.error.find("hashline_overlap") != std::string::npos);

    // 4F. ToolRegistry integration + SafetyPolicy + Measured output token savings >= 40%
    std::ostringstream big_cpp;
    big_cpp << "#include <cstdint>\n#include <vector>\n\nnamespace engine {\n\n";
    for (int i = 1; i <= 110; ++i) {
        big_cpp << "inline int compute_stage_" << i << "(int x) { return (x * " << i
                << ") + " << (i * 3) << "; }\n";
    }
    big_cpp << "\n} // namespace engine\n";
    const std::string big_file_content = big_cpp.str();
    write_file_str(td.path / "engine.hpp", big_file_content);

    wh::ToolRegistry reg(td.path.string());
    auto r_hl = reg.read_file_hashline("engine.hpp", 1, 120);
    CHECK(r_hl.exit_code == 0);
    CHECK(r_hl.output.find("1#" + wh::compute_line_hash("#include <cstdint>") + "|") != std::string::npos);

    // ReadOnly safety policy MUST block edit_file_hashline!
    wh::SafetyPolicy ro(wh::SafetyMode::ReadOnly, td.path.string());
    std::string target_ref_a = "25#" + wh::compute_line_hash("inline int compute_stage_20(int x) { return (x * 20) + 60; }");
    std::string target_ref_b = "85#" + wh::compute_line_hash("inline int compute_stage_80(int x) { return (x * 80) + 240; }");

    wh::Json edit_args = wh::Json::object();
    edit_args["path"] = "engine.hpp";
    wh::Json edits_arr = wh::Json::array();
    {
        wh::Json e1 = wh::Json::object();
        e1["op"] = "replace_range";
        e1["start"] = target_ref_a;
        e1["end"] = target_ref_a;
        e1["content"] = "inline int compute_stage_20(int x) { return (x * 20) + 61; }";
        edits_arr.push(std::move(e1));
    }
    {
        wh::Json e2 = wh::Json::object();
        e2["op"] = "replace_range";
        e2["start"] = target_ref_b;
        e2["end"] = target_ref_b;
        e2["content"] = "inline int compute_stage_80(int x) { return (x * 80) + 241; }";
        edits_arr.push(std::move(e2));
    }
    edit_args["edits"] = std::move(edits_arr);
    const std::string hashline_payload = edit_args.dump();

    wh::ToolCall ro_tc{"tc_ro", "edit_file_hashline", hashline_payload};
    auto ro_tr = reg.execute(ro_tc, &ro);
    CHECK(ro_tr.exit_code == 2); // Blocked by ReadOnly policy!

    // Apply via ToolRegistry::execute with AutoWorktree policy
    wh::SafetyPolicy wt(wh::SafetyMode::AutoWorktree, td.path.string());
    wh::FileDiff out_diff;
    wh::ToolCall ok_tc{"tc_hl", "edit_file_hashline", hashline_payload};
    auto ok_tr = reg.execute(ok_tc, &wt, nullptr, /*preview_edits=*/false, &out_diff);
    CHECK(ok_tr.exit_code == 0);
    CHECK(out_diff.added == 2 && out_diff.removed == 2);
    CHECK(out_diff.hunks.size() == 2u);
    CHECK(read_file_str(td.path / "engine.hpp").find("+ 61;") != std::string::npos);
    CHECK(read_file_str(td.path / "engine.hpp").find("+ 241;") != std::string::npos);

    // Measure output tokens: Hashline edit payload vs full-file rewrite payload!
    wh::FastTokenizer tok;
    wh::Json rewrite_args = wh::Json::object();
    rewrite_args["path"] = "engine.hpp";
    rewrite_args["content"] = out_diff.after_content;
    const uint32_t rewrite_toks  = tok.count_tokens(rewrite_args.dump());
    const uint32_t hashline_toks = tok.count_tokens(hashline_payload);
    const double hl_savings_pct =
        100.0 * static_cast<double>(rewrite_toks - hashline_toks) / static_cast<double>(rewrite_toks);
    std::cout << "  [Hashline metric] Full-file rewrite=" << rewrite_toks
              << " tok -> Hashline 2-hunk edit=" << hashline_toks
              << " tok (saved -" << hl_savings_pct << "% output tokens)\n";
    CHECK(hl_savings_pct >= 40.0);

    // 4G. ToolRegistry::run_command >80 lines ingestion log compression
    auto cmd_tr = reg.run_command(
        "for i in $(seq 1 110); do "
        "  if [ $i -eq 50 ]; then echo 'src/main.cpp:50: error: boom'; "
        "  else echo \"build step $i ok verbose_padding_line\"; fi; "
        "done; echo 'SUMMARY: 109 passed, 1 failed (FAIL)'",
        10000);
    CHECK(cmd_tr.exit_code == 0);
    CHECK(cmd_tr.pruned);
    CHECK(wh::ThreeTierCompactor::is_valid_artifact_id(cmd_tr.artifact_id));
    CHECK(cmd_tr.output.find("[artifact:" + cmd_tr.artifact_id + "]") != std::string::npos);
    CHECK(cmd_tr.output.find("error: boom") != std::string::npos);
    CHECK(cmd_tr.output.find("SUMMARY: 109 passed, 1 failed") != std::string::npos);
    CHECK(std::filesystem::exists(td.path / ".mako" / "artifacts" / (cmd_tr.artifact_id + ".txt")));
}

// ============================================================================
// Test 5: Silent Auto-Handoff & Next-Day Auto-Pickup N2 (clear-pickup + Drift)
// ============================================================================
void test_clear_pickup_handoff_and_git_drift() {
    std::cout << "[TEST 5] Auto-Handoff & Next-Day Auto-Pickup N2 (append-only + git drift)...\n";
    ScopedTempDir td("pickup");
    std::string qws = wh::ledger_detail::shell_quote(td.path.string());

    CHECK(wh::ledger_detail::run_cmd(
              "git -C " + qws + " init -q && "
              "git -C " + qws + " config user.email dev@mako.local && "
              "git -C " + qws + " config user.name MakoDev")
              .exit_code == 0);
    write_file_str(td.path / "app.cpp", "int main() { return 0; }\n");
    CHECK(wh::ledger_detail::run_cmd(
              "git -C " + qws + " add -A && git -C " + qws + " commit -q -m 'commit 1'")
              .exit_code == 0);

    wh::GroundTruthLedger ledger;
    CHECK(ledger.open(td.path.string(), ".harness"));
    ledger.set_plan_steps({
        {"s1", "Implement Hashline Edit", wh::StepStatus::Done},
        {"s2", "Verify Auto-Pickup Drift", wh::StepStatus::InProgress}
    });
    ledger.record_edited_file("src/core/hashline.cpp", 1, 220, "Oh My Pi Hashline protocol");
    ledger.record_decision("Keep Zone 1 frozen prefix immutable across pickup");
    ledger.record_test_run("make test-all", 0, "23/23 suites passed");

    wh::HandoffPacket pkt;
    pkt.seq             = 1;
    pkt.timestamp_ms    = 1765578000000LL; // fixed timestamp to test append-only collision handling!
    pkt.prev_ctx_tokens = 24000;
    pkt.new_ctx_tokens  = 1800;
    pkt.git             = ledger.capture_git_state();
    pkt.plan_steps      = ledger.plan_steps();
    pkt.edited_files    = ledger.edited_files();
    pkt.decisions       = ledger.decisions();
    pkt.recent_tests    = ledger.recent_tests();
    pkt.smol_summary    = "Hashline edit complete; next verify git drift on pickup.";

    wh::ClearPickupMetadata meta;
    meta.slug            = "zeroworry-6a";
    meta.objective       = "Entregar Motor Zero-Worry 6A e Hashline Edit";
    meta.useful_commands = {"make -j16 test-all"};
    meta.do_not_do       = {"Não mutar Zona 1 congelada"};

    std::string md1 = wh::ThreeTierCompactor::write_clear_pickup_markdown(pkt, td.path.string(), meta);
    CHECK(!md1.empty());
    CHECK(std::filesystem::exists(md1));
    CHECK(md1.find(".mako/handoffs/") != std::string::npos);

    // Writing a second handoff at the EXACT SAME timestamp+slug MUST NOT overwrite md1!
    pkt.seq = 2;
    pkt.smol_summary = "Second handoff snapshot appended safely.";
    std::string md2 = wh::ThreeTierCompactor::write_clear_pickup_markdown(pkt, td.path.string(), meta);
    CHECK(!md2.empty());
    CHECK(md2 != md1);
    CHECK(std::filesystem::exists(md1));
    CHECK(std::filesystem::exists(md2));

    // Verify exact clear-pickup Ground Truth sections in markdown
    const std::string body = read_file_str(md2);
    CHECK(body.find("**Quando:**") != std::string::npos);
    CHECK(body.find("**Projeto:**") != std::string::npos);
    CHECK(body.find("**Branch @ SHA:**") != std::string::npos);
    CHECK(body.find("## Objetivo") != std::string::npos);
    CHECK(body.find("## Estado atual (verificado)") != std::string::npos);
    CHECK(body.find("## Decisões") != std::string::npos);
    CHECK(body.find("## Arquivos-chave") != std::string::npos);
    CHECK(body.find("## Próximo passo") != std::string::npos);
    CHECK(body.find("## Comandos úteis") != std::string::npos);
    CHECK(body.find("## Não fazer") != std::string::npos);

    // 5A. Clean match pickup (same branch, same HEAD, same dirty state)
    auto pk_clean = wh::ThreeTierCompactor::auto_pickup_latest(td.path.string(), ledger, approx_tokens);
    CHECK(pk_clean.found);
    CHECK(pk_clean.handoff_file == md2); // Picked the NEWEST handoff!
    CHECK(pk_clean.branch_matches);
    CHECK(pk_clean.head_matches);
    CHECK(pk_clean.dirty_matches);
    CHECK(pk_clean.drift_summary == "clean match");
    CHECK(pk_clean.est_tokens > 0 && pk_clean.est_tokens < 2500u);
    CHECK(pk_clean.pickup_message.find("drift=clean match") != std::string::npos);

    // 5B. Advance HEAD by 2 commits -> verify exact drift "HEAD moved 2 commits ahead"!
    write_file_str(td.path / "app.cpp", "int main() { return 1; }\n");
    CHECK(wh::ledger_detail::run_cmd(
              "git -C " + qws + " add app.cpp && git -C " + qws + " commit -q -m 'commit 2'")
              .exit_code == 0);
    write_file_str(td.path / "app.cpp", "int main() { return 2; }\n");
    CHECK(wh::ledger_detail::run_cmd(
              "git -C " + qws + " add app.cpp && git -C " + qws + " commit -q -m 'commit 3'")
              .exit_code == 0);

    auto pk_ahead = wh::ThreeTierCompactor::auto_pickup_latest(td.path.string(), ledger, approx_tokens);
    CHECK(pk_ahead.found);
    CHECK(pk_ahead.branch_matches);
    CHECK(!pk_ahead.head_matches);
    CHECK(pk_ahead.commits_ahead == 2);
    CHECK(pk_ahead.commits_behind == 0);
    CHECK(pk_ahead.drift_summary.find("HEAD moved 2 commits ahead") != std::string::npos);
    CHECK(pk_ahead.est_tokens < 2500u);

    // 5C. Dirty working tree drift detection
    write_file_str(td.path / "app.cpp", "int main() { return 99; } // dirty\n");
    auto pk_dirty = wh::ThreeTierCompactor::auto_pickup_latest(td.path.string(), ledger, approx_tokens);
    CHECK(!pk_dirty.dirty_matches);
    CHECK(pk_dirty.drift_summary.find("dirty state changed") != std::string::npos);

    // 5D. AgentEngine auto-pickup keeps Zone 1 frozen prefix 100% untouched!
    wh::HarnessConfig cfg;
    cfg.provider      = "mock";
    cfg.workspace_dir = td.path.string();
    auto mock = std::make_shared<wh::MockProvider>();
    wh::AgentEngine eng(cfg, mock);
    const std::string z1_before = eng.frozen_prefix();
    auto eng_pk = eng.auto_pickup_latest_handoff(/*inject_into_history=*/true);
    CHECK(eng_pk.found);
    CHECK(eng.frozen_prefix() == z1_before);
    CHECK(eng.guardian().mutation_count() == 0);
    CHECK(eng.history().size() == 1u);
}

// ============================================================================
// Test 6: USD Billing Tracking in CockpitEngine
// ============================================================================
void test_cockpit_usd_billing_tracking() {
    std::cout << "[TEST 6] CockpitEngine USD billing tracking (PayPerTokenApi vs LocalFree)...\n";

    wh::CockpitEngine cockpit(131072, 65536);
    cockpit.set_profile_info("api-sonnet", "Claude Sonnet", wh::BillingMode::PayPerTokenApi,
                             "anthropic", "API Direta", "claude-3.7-sonnet");
    cockpit.set_model_pricing(3.00, 15.00); // $3/M input, $15/M output (cache_read_multiplier=0.1)

    // Turn 1: 100,000 prompt (80,000 cached, 20,000 uncached) + 10,000 output
    // Expected USD = (20,000*3.0 + 80,000*3.0*0.1 + 10,000*15.0) / 1e6
    //              = (60,000 + 24,000 + 150,000) / 1e6 = $0.234
    wh::UsageStats u1{100000, 80000, 10000, 60.0f, 500.0f};
    cockpit.record_turn_usage(u1, 1000000);
    auto s1 = cockpit.snapshot(1000000);
    CHECK(s1.billing_mode == static_cast<uint8_t>(wh::BillingMode::PayPerTokenApi));
    CHECK(s1.active_account_hint == "anthropic");
    CHECK(s1.provider_kind_label == "API Direta");
    CHECK_NEAR(s1.last_turn_cost_usd, 0.234, 1e-6);
    CHECK_NEAR(s1.session_cost_usd,   0.234, 1e-6);
    CHECK(wh::CockpitEngine::format_usd_cost(s1.session_cost_usd) == "$0.234");

    // Turn 2: 50,000 prompt (50,000 cached, 0 uncached) + 2,000 output
    // Expected USD = (0 + 50,000*3.0*0.1 + 2,000*15.0) / 1e6 = (15,000 + 30,000) / 1e6 = $0.045
    wh::UsageStats u2{50000, 50000, 2000, 65.0f, 520.0f};
    cockpit.record_turn_usage(u2, 1060000);
    auto s2 = cockpit.snapshot(1060000);
    CHECK_NEAR(s2.last_turn_cost_usd, 0.045, 1e-6);
    CHECK_NEAR(s2.session_cost_usd,   0.279, 1e-6);

    // Switch to LocalFree -> marginal cost must be $0.00!
    cockpit.set_billing_mode(wh::BillingMode::LocalFree);
    cockpit.record_turn_usage(u2, 1120000);
    auto s3 = cockpit.snapshot(1120000);
    CHECK_NEAR(s3.last_turn_cost_usd, 0.0, 1e-9);
    CHECK_NEAR(s3.session_cost_usd,   0.279, 1e-6);
    CHECK(wh::CockpitEngine::format_usd_cost(0.0) == "$0.00");
    CHECK(wh::CockpitEngine::format_usd_cost(0.0025) == "$0.0025");
}

// ============================================================================
// Test 7: Trio Wave 3 Security & Correctness Regression Tests (H1, H2, H3, H5, Codex H2/H3)
// ============================================================================
void test_trio_wave3_security_regressions() {
    std::cout << "[TEST 7] Trio Wave 3 Regressions: H1 truncated args, H2 read exemption, H3 mid-range drift, H5 symlinks, Codex H3 preview TOCTOU...\n";

    // H1: Json::try_parse clears out on failure; truncated edit_file JSON fails & leaves file untouched;
    //     provider SSE flush drops truncated tool calls when finish_reason == "length".
    {
        wh::Json out = wh::Json::object();
        out["stale"] = "must_be_cleared";
        CHECK(!wh::Json::try_parse(R"({"path":"a.cpp","target":"hello","replacement":"wor)", out));
        CHECK(out.is_null());

        ScopedTempDir td("h1_trunc");
        write_file_str(td.path / "a.cpp", "hello world\n");
        wh::ToolRegistry reg(td.path.string());
        wh::ToolCall bad_tc;
        bad_tc.id = "tc_trunc";
        bad_tc.name = "edit_file";
        bad_tc.arguments_json = R"({"path":"a.cpp","target":"hello","replacement":"wor)";
        auto tr = reg.execute(bad_tc);
        CHECK(tr.exit_code != 0);
        CHECK(tr.output.find("Invalid/truncated") != std::string::npos);
        CHECK(read_file_str(td.path / "a.cpp") == "hello world\n");

        // P0 contract: SSE stream flush MUST preserve truncated tool call tagged with
        // __MAKO_TRUNCATED_TOOL_CALL__: so AgentEngine feeds an explicit error back to the LLM
        // without ever executing a partial edit on disk.
        std::map<int, wh::ToolCall> pending;
        bool emitted_done = false;
        std::vector<wh::ToolCall> emitted_calls;
        auto cb = [&](const wh::ProviderChunk& c) {
            for (const auto& tc : c.tool_calls) emitted_calls.push_back(tc);
        };
        wh::cli_detail::parse_openai_sse_data_line(
            R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"c1","function":{"name":"edit_file","arguments":"{\"path\":\"a.cpp\",\"target\":\"hello\",\"replacement\":\"wor"}}]}}]})",
            pending, emitted_done, cb);
        wh::cli_detail::parse_openai_sse_data_line(
            R"({"choices":[{"index":0,"delta":{},"finish_reason":"length"}]})",
            pending, emitted_done, cb);
        wh::cli_detail::parse_openai_sse_data_line("[DONE]", pending, emitted_done, cb);
        CHECK(emitted_calls.size() == 1);
        CHECK(emitted_calls[0].arguments_json.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0);
        auto tr2 = reg.execute(emitted_calls[0]);
        CHECK(tr2.exit_code != 0);
        CHECK(read_file_str(td.path / "a.cpp") == "hello world\n");
    }

    // H2: Large read_file / read_file_hashline / read_artifact / tool_search outputs MUST NOT be offloaded,
    //     while large run_command outputs ARE offloaded!
    {
        ScopedTempDir td("h2_no_offload_reads");
        wh::HarnessConfig cfg;
        cfg.provider               = "mock";
        cfg.workspace_dir          = td.path.string();
        cfg.harness_dir            = ".harness";
        cfg.prune_threshold_tokens = 120; // low threshold to trigger offload easily
        cfg.safety_mode            = wh::SafetyMode::AutoWorktree;

        std::ostringstream big_src;
        for (int i = 1; i <= 120; ++i) {
            big_src << "int line_marker_" << i << " = " << (i * 7) << "; // unique_payload_token_" << i << "\n";
        }
        const std::string big_text = big_src.str();
        write_file_str(td.path / "large.cpp", big_text);

        wh::ThreeTierCompactor comp(td.path.string(), ".harness");
        // Direct compactor check: read_* and tool_search exempt, run_command offloaded
        auto off_rf  = comp.offload_tool_output_on_ingest("read_file", big_text, cfg, approx_tokens, 80);
        auto off_hl  = comp.offload_tool_output_on_ingest("read_file_hashline", big_text, cfg, approx_tokens, 80);
        auto off_art = comp.offload_tool_output_on_ingest("read_artifact", big_text, cfg, approx_tokens, 80);
        auto off_ts  = comp.offload_tool_output_on_ingest("tool_search", big_text, cfg, approx_tokens, 80);
        auto off_cmd = comp.offload_tool_output_on_ingest("run_command", big_text, cfg, approx_tokens, 80);
        CHECK(!off_rf.offloaded && off_rf.content == big_text);
        CHECK(!off_hl.offloaded && off_hl.content == big_text);
        CHECK(!off_art.offloaded && off_art.content == big_text);
        CHECK(!off_ts.offloaded && off_ts.content == big_text);
        CHECK(off_cmd.offloaded && !off_cmd.artifact_id.empty());

        // End-to-end AgentEngine check: read_file_hashline + read_artifact + tool_search stay inline, run_command offloads!
        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_tool_calls({
            {"tc_hl",  "read_file_hashline", R"({"path":"large.cpp","start_line":1,"end_line":120})"},
            {"tc_art", "read_artifact",      std::string(R"({"id":")") + off_cmd.artifact_id + R"(","start_line":1,"end_line":120})"},
            {"tc_ts",  "tool_search",        R"({"query":"*"})"},
            {"tc_cmd", "run_command",        R"({"cmd":"for i in $(seq 1 100); do echo cmd_line_$i padding_0123456789; done"})"}
        });
        mock->enqueue_text("Done inspecting.");

        wh::AgentEngine eng(cfg, mock);
        auto tr = eng.run_turn("Inspect large outputs", {}, 4, false);
        CHECK(tr.ok);
        bool checked_hl = false, checked_art = false, checked_ts = false, checked_cmd = false;
        for (const auto& m : eng.history()) {
            if (m.role != wh::Role::Tool) continue;
            if (m.tool_call_id == "tc_hl") {
                checked_hl = true;
                CHECK(!m.pruned);
                CHECK(m.content.find("line_marker_60") != std::string::npos);
            } else if (m.tool_call_id == "tc_art") {
                checked_art = true;
                CHECK(!m.pruned);
                CHECK(m.content.find("line_marker_60") != std::string::npos);
            } else if (m.tool_call_id == "tc_ts") {
                checked_ts = true;
                CHECK(!m.pruned);
                CHECK(m.content.find("edit_file_hashline") != std::string::npos);
            } else if (m.tool_call_id == "tc_cmd") {
                checked_cmd = true;
                CHECK(m.pruned);
                CHECK(!m.artifact_id.empty());
            }
        }
        CHECK(checked_hl && checked_art && checked_ts && checked_cmd);
    }

    // H3: Hashline mid-range edit drift MUST be caught and rejected via expected_sha12 / expected_range_sha12!
    {
        ScopedTempDir td("h3_midrange");
        const std::string v1 =
            "int line1 = 1;\n"
            "int start_anchor = 2;\n"
            "int middle_secret = 3;\n"
            "int end_anchor = 4;\n"
            "int line5 = 5;\n";
        write_file_str(td.path / "mid.cpp", v1);

        wh::ToolRegistry reg(td.path.string());
        auto rd = reg.read_file_hashline("mid.cpp", 1, 10);
        CHECK(rd.exit_code == 0);
        const auto pos = rd.output.find("sha12=");
        CHECK(pos != std::string::npos);
        const std::string sha12 = (pos != std::string::npos) ? rd.output.substr(pos + 6, 12) : "";
        CHECK(sha12 == wh::compute_content_sha12(v1));

        const std::string ref2 = "2#" + wh::compute_line_hash("int start_anchor = 2;");
        const std::string ref4 = "4#" + wh::compute_line_hash("int end_anchor = 4;");
        const std::string orig_range_sha = wh::compute_range_sha12(v1, 2, 4);

        // External edit modifies ONLY line 3 (strictly inside range 2..4); lines 2 & 4 stay identical!
        const std::string v2 =
            "int line1 = 1;\n"
            "int start_anchor = 2;\n"
            "int middle_secret = 999; // external edit!\n"
            "int end_anchor = 4;\n"
            "int line5 = 5;\n";
        write_file_str(td.path / "mid.cpp", v2);

        // Attempt edit_file_hashline with expected_sha12 -> MUST reject and leave v2 untouched!
        wh::Json args = wh::Json::object();
        args["path"] = "mid.cpp";
        args["expected_sha12"] = sha12;
        wh::Json edits = wh::Json::array();
        wh::Json e = wh::Json::object();
        e["op"] = "replace_range";
        e["start"] = ref2;
        e["end"] = ref4;
        e["content"] = "int start_anchor = 20;\nint middle_secret = 30;\nint end_anchor = 40;";
        edits.push(std::move(e));
        args["edits"] = std::move(edits);

        auto tr = reg.execute(wh::ToolCall{"tc_mid", "edit_file_hashline", args.dump()});
        CHECK(tr.exit_code != 0);
        CHECK(tr.output.find("hashline_file_sha12_mismatch") != std::string::npos);
        CHECK(read_file_str(td.path / "mid.cpp") == v2);

        // Also verify per-op range_sha12 rejects mid-range drift even without file expected_sha12!
        wh::HashlineEditOp op;
        op.kind = wh::HashlineOpKind::ReplaceRange;
        op.start_ref = ref2;
        op.end_ref = ref4;
        op.new_text = "int replaced = 0;";
        op.expected_range_sha12 = orig_range_sha;
        auto hr = wh::apply_hashline_edits(v2, {op});
        CHECK(!hr.ok);
        CHECK(hr.error.find("hashline_range_sha12_mismatch") != std::string::npos);
    }

    // H5 + Codex H2 + M10: Refuse symlink exfiltration in read_artifact & auto_pickup_latest + 0700/0600 perms!
    {
        ScopedTempDir ws("h5_ws");
        ScopedTempDir outside("h5_outside");
        const auto secret_file = outside.path / "secret.txt";
        write_file_str(secret_file, "TOP_SECRET_OUTSIDE_WORKSPACE_TOKEN\n");

        std::error_code ec;
        std::filesystem::create_directories(ws.path / ".mako" / "artifacts", ec);
        std::filesystem::create_symlink(secret_file, ws.path / ".mako" / "artifacts" / "aaaaaaaaaaaa.txt", ec);
        CHECK(!ec);

        wh::ThreeTierCompactor comp(ws.path.string(), ".harness");
        CHECK(comp.read_artifact("aaaaaaaaaaaa", 1, 50).empty());

        // Symlinked handoff in .mako/handoffs/*.md MUST be skipped/refused by auto_pickup_latest!
        std::filesystem::create_directories(ws.path / ".mako" / "handoffs", ec);
        std::filesystem::create_symlink(secret_file, ws.path / ".mako" / "handoffs" / "20991231-235959-evil.md", ec);
        CHECK(!ec);

        wh::GroundTruthLedger ledger;
        auto pk = wh::ThreeTierCompactor::auto_pickup_latest(ws.path.string(), ledger, approx_tokens);
        CHECK(!pk.found);
        CHECK(pk.pickup_message.find("TOP_SECRET_OUTSIDE_WORKSPACE_TOKEN") == std::string::npos);

        // M10: Newly created artifact dirs & files use 0700 / 0600 permissions
        ScopedTempDir perm_ws("m10_perms");
        wh::HarnessConfig pcfg;
        pcfg.workspace_dir = perm_ws.path.string();
        pcfg.prune_threshold_tokens = 10;
        wh::ThreeTierCompactor pcomp(perm_ws.path.string(), ".harness");
        auto poff = pcomp.offload_tool_output_on_ingest("run_command", std::string(400, 'Z'), pcfg, approx_tokens, 80);
        CHECK(poff.offloaded);
        struct stat st_dir{}, st_file{};
        CHECK(::lstat((perm_ws.path / ".mako" / "artifacts").c_str(), &st_dir) == 0);
        CHECK((st_dir.st_mode & 0077) == 0);
        CHECK(::lstat(poff.artifact_path.c_str(), &st_file) == 0);
        CHECK((st_file.st_mode & 0177) == 0);
    }

    // Codex H3: apply_pending_diff revalidates on-disk SHA-256 and rejects concurrent external edits!
    {
        ScopedTempDir td("codex_h3_toctou");
        write_file_str(td.path / "app.cpp", "int x = 1;\n");

        wh::HarnessConfig cfg;
        cfg.provider      = "mock";
        cfg.workspace_dir = td.path.string();
        cfg.safety_mode   = wh::SafetyMode::AutoWorktree;

        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_tool_calls({
            {"tc_prev", "edit_file", R"({"path":"app.cpp","target":"int x = 1;","replacement":"int x = 2;"})"}
        });
        mock->enqueue_text("Preview ready.");

        wh::AgentEngine eng(cfg, mock);
        auto tr = eng.run_turn("Preview edit", {}, 4, /*preview_edits=*/true);
        CHECK(tr.ok);
        CHECK(eng.pending_diffs().size() == 1u);
        CHECK(!eng.pending_diffs()[0].before_sha256.empty());
        CHECK(read_file_str(td.path / "app.cpp") == "int x = 1;\n");

        // Concurrent external edit happens before user accepts preview!
        write_file_str(td.path / "app.cpp", "int x = 999; // external edit\n");

        // Accept hunk and try apply_pending_diff -> MUST fail with conflict and keep external edit intact!
        eng.pending_diffs()[0].hunks[0].decision = wh::HunkDecision::Accepted;
        std::string aerr;
        CHECK(!eng.apply_pending_diff("app.cpp", &aerr));
        CHECK(aerr.find("conflict") != std::string::npos);
        CHECK(read_file_str(td.path / "app.cpp") == "int x = 999; // external edit\n");
    }
}

} // namespace

int main() {
    test_b1_deferred_tool_index_zero_duplication();
    test_b2_ingestion_offload_payback_and_pi_invariant();
    test_b3_message_ordering_after_tool();
    test_hashline_edit_protocol_and_token_savings();
    test_clear_pickup_handoff_and_git_drift();
    test_cockpit_usd_billing_tracking();
    test_trio_wave3_security_regressions();

    std::printf("\n[W3-ZeroWorry6A] %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
