#pragma once
// 3-Tier Deterministic Compactor for warp-harness:
//   Level 0: Deterministic Tool Output Pruning (0 LLM tokens, .harness/artifacts/<sha12>.txt)
//   Level 1: Ground Truth Ledger Snapshot (sovereign over narrative)
//   Level 2: Silent Auto-Handoff via smol summarizer callback (.harness/handoffs/h-<seq>.json)
// Pure C++20, zero external dependencies, zero POSIX TTY / UI dependencies.

#include "cockpit.hpp"
#include "hashline.hpp"
#include "ledger.hpp"
#include "types.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace wh {

struct SeamlessCompactionNote {
    std::string banner_text;
    uint32_t    tokens_before          = 0;
    uint32_t    tokens_after           = 0;
    float       savings_pct            = 0.0f;
    uint32_t    recent_turns_kept      = 0;
    uint32_t    decisions_preserved    = 0;
    uint32_t    edited_files_preserved = 0;
};

struct ClearPickupMetadata {
    std::string              slug;
    std::string              objective;
    std::vector<std::string> useful_commands;
    std::vector<std::string> do_not_do;
};

struct PickupResult {
    bool        found              = false;
    std::string handoff_file;       // newest .mako/handoffs/*.md path
    std::string recorded_branch;
    std::string recorded_head_sha;
    std::string current_branch;
    std::string current_head_sha;
    bool        branch_matches     = true;
    bool        head_matches       = true;
    bool        dirty_matches      = true;
    int         commits_ahead      = 0;
    int         commits_behind     = 0;
    std::string drift_summary;      // e.g. "clean match", "HEAD moved 2 commits ahead"
    std::string pickup_message;     // compact ready-to-inject pickup message (< 2.5K tokens)
    uint32_t    est_tokens         = 0;
};

class ThreeTierCompactor {
public:
    struct PruneResult {
        uint32_t                 pruned_count = 0;
        uint32_t                 tokens_saved = 0;
        std::vector<std::string> artifact_ids;
    };

    struct OffloadResult {
        bool        offloaded    = false;
        std::string content;
        std::string artifact_id;
        std::string artifact_path;
        uint32_t    raw_tokens   = 0;
        uint32_t    out_tokens   = 0;
    };

    struct MicrocompactDecision {
        bool        should_run           = false;
        uint32_t    candidate_count      = 0;
        uint64_t    estimated_saved_toks = 0; // S
        uint64_t    suffix_tokens_busted = 0; // R
        double      net_weighted_savings = 0.0; // S * w_read * E[T] - R * (w_write - w_read)
        std::string reason;
    };

    using TokenCountFn     = std::function<uint32_t(const std::string&)>;
    using SmolSummarizerFn = std::function<std::string(const std::string& summary_prompt)>;
    using SmolCompleteFn   = SmolSummarizerFn;

    ThreeTierCompactor() = default;

    explicit ThreeTierCompactor(std::string workspace_dir, std::string harness_dir = ".harness")
        : configured_(true),
          workspace_dir_(workspace_dir.empty() ? "." : std::move(workspace_dir)),
          harness_dir_(harness_dir.empty() ? ".harness" : std::move(harness_dir)) {}

    void configure(std::string workspace_dir, std::string harness_dir = ".harness") {
        configured_    = true;
        workspace_dir_ = workspace_dir.empty() ? "." : std::move(workspace_dir);
        harness_dir_   = harness_dir.empty() ? ".harness" : std::move(harness_dir);
    }

    static bool is_valid_artifact_id(const std::string& artifact_id);
    static bool should_auto_handoff(uint32_t ctx_used_tokens, const HarnessConfig& cfg);
    static uint32_t count_history_tokens(const std::vector<Message>& history,
                                         const TokenCountFn& count_tokens);

    // Pi Invariant helpers: NEVER split or orphan an Assistant(tool_calls) / Tool(result) pair.
    static size_t find_safe_pi_split_index(const std::vector<Message>& history,
                                           size_t prefix_end,
                                           size_t desired_split_idx);
    static bool has_valid_pi_tool_pairs(const std::vector<Message>& history);

    // Fix B2: Ingestion-time offload BEFORE appending to Zone 2 (keeps history append-only!).
    // Offloads oversized raw outputs to .mako/artifacts/<sha12>.txt preserving error blocks + tail + ref.
    OffloadResult offload_tool_output_on_ingest(const std::string& tool_name,
                                                const std::string& raw_output,
                                                const HarnessConfig& cfg,
                                                const TokenCountFn& count_tokens,
                                                size_t log_line_threshold = 80);

    // Fix B2: Payback-gated batch Microcompact N0 decision enforcing:
    //   S * w_read * E[T] > R * (w_write - w_read)  (CockpitEngine 1.25W / 0.1R)
    static MicrocompactDecision should_run_microcompact_batch(
        const std::vector<Message>& history,
        uint32_t current_turn,
        const HarnessConfig& cfg,
        const TokenCountFn& count_tokens,
        double expected_remaining_turns = 4.0,
        bool cache_cold_or_pressure = false);

    PruneResult run_payback_gated_microcompact(std::vector<Message>& history,
                                               uint32_t current_turn,
                                               const HarnessConfig& cfg,
                                               const TokenCountFn& count_tokens,
                                               double expected_remaining_turns = 4.0,
                                               bool cache_cold_or_pressure = false,
                                               MicrocompactDecision* decision_out = nullptr);

    // Level 0 — Deterministic Tool Output Pruning (0 LLM tokens)
    PruneResult prune_old_tool_outputs(std::vector<Message>& history,
                                       uint32_t current_turn,
                                       const HarnessConfig& cfg,
                                       const TokenCountFn& count_tokens);

    // Intra-turn Level 0 pruning for long single-prompt agent loops:
    // externalizes oversized Role::Tool outputs in history[0 .. size - keep_recent_messages]
    // to .mako/artifacts/<sha12>.txt even when all messages share the same turn_index.
    PruneResult prune_intra_turn_tool_outputs(std::vector<Message>& history,
                                              size_t keep_recent_messages,
                                              const HarnessConfig& cfg,
                                              const TokenCountFn& count_tokens);

    // Strict path-traversal-safe artifact slice reader (1-indexed inclusive lines).
    std::string read_artifact(const std::string& artifact_id,
                              int start_line = 1,
                              int end_line = 200) const;

    // Level 2 — Clear-Pickup Append-Only Markdown Handoff & Next-Day Auto-Pickup with Git Drift Check.
    static std::string write_clear_pickup_markdown(const HandoffPacket& pkt,
                                                   const std::string& workspace_dir,
                                                   const ClearPickupMetadata& meta = {});

    static PickupResult auto_pickup_latest(const std::string& workspace_dir,
                                           const GroundTruthLedger& ledger,
                                           const TokenCountFn& count_tokens = nullptr);

    // Level 2 — Silent Auto-Handoff (Level 0 prune -> Level 1 Ground Truth -> smol summary -> fresh history)
    HandoffPacket perform_auto_handoff(std::vector<Message>& history,
                                       GroundTruthLedger& ledger,
                                       uint32_t frozen_prefix_tokens,
                                       const TokenCountFn& count_tokens,
                                       SmolSummarizerFn smol_fn = nullptr,
                                       const HarnessConfig& cfg = HarnessConfig{});

    // Seamless AGY++-style compaction
    SeamlessCompactionNote perform_seamless_compaction(
        std::vector<Message>& history,
        GroundTruthLedger& ledger,
        uint32_t frozen_prefix_tokens,
        TokenCountFn count_fn,
        SmolCompleteFn smol_fn = nullptr,
        uint32_t keep_recent_messages = 4,
        HandoffPacket* pkt_out = nullptr,
        const HarnessConfig& cfg = HarnessConfig{});

private:
    bool        configured_    = false;
    std::string workspace_dir_ = ".";
    std::string harness_dir_   = ".harness";

    std::filesystem::path resolve_harness_path() const;
};

} // namespace wh
