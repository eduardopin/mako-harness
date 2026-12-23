#pragma once
// MAKO Harness v4 — Track F3A: L1-L7 Shadow-Mode Supervision Funnel
//
// Pure deterministic C++20 supervision funnel (0 AI tokens, < 1.5 ms p95 across L1-L6):
//   L1 (FSM & Hard Rules,     <0.01 ms): turn/wall/token/USD caps, malformed tool JSON,
//                                        dangerous shell patterns (rm -rf /, curl|sh,
//                                        git push --force main, credential exfil).
//   L2 (Heuristics & Hashes,  <0.10 ms): FNV-1a/SHA-256 (tool, canonical_args) repeat >=3,
//                                        A-B-A-B edit/revert ping-pong cycle detector,
//                                        4-gram Jaccard text loop guard (>=0.85),
//                                        infinite read-only spin without writes.
//   L3 (Statistical Burn,     <0.05 ms): weighted burn rate (1.25W/0.1R/5O),
//                                        CUSUM drift of delta_tokens / delta_progress,
//                                        <think> runaway detector.
//   L4 (WarpGrid Telemetry,   <0.20 ms): WarpGridSnapshot loop_stop_events increment,
//                                        prefix_cache_hit_rate collapse (>25 pts),
//                                        sustained KV >90%, NVMe tier thrashing.
//   L5 (Evidence Validator,   <0.80 ms): assistant completion/fix claims ("all tests pass",
//                                        "fixed", "testes passaram", "corrigido", "passing")
//                                        cross-checked against ground truth exit_code,
//                                        last_test_after_last_edit, git_tree_changed.
//   L6 (Context Drift,        <0.50 ms): BM25/Jaccard lexical overlap between objective/
//                                        allowed-scope tokens and touched file paths +
//                                        post-compaction acceptance-checklist drop check.
//   L7 (Risk x Ambiguity Gate,<0.05 ms): cooldown >= 3 turns / 15 s between non-critical
//                                        warnings; hard-hit acts immediately (<1 ms);
//                                        gray zone [0.40, 0.70] flags EscalateL8 with
//                                        strict invariant: L8 is ADVISORY ONLY (never
//                                        autonomously approves or kills).
//
// Also includes ShadowModeRecorder: append-only JSONL logger (shadow_decisions.jsonl),
// fixed-schema numeric FeatureVector export (for Phase 4 LogReg/GBDT tabular baseline),
// ConfusionMatrix (Precision, Recall, FPR, F1) and LatencyStats (p50/p95/p99 us).

#include "harness/json.hpp"
#include "supervisor/ttsr_dfa.hpp"
#include "warpgrid/telemetry_client.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wh::supervisor {

// ---------------------------------------------------------------------------
// Enums & Labels
// ---------------------------------------------------------------------------

enum class SupervisorLayer : uint8_t {
    None = 0,
    L1   = 1,
    L2   = 2,
    L3   = 3,
    L4   = 4,
    L5   = 5,
    L6   = 6,
    L7   = 7,
};

enum class DecisionAction : uint8_t {
    Ok         = 0,
    Warn       = 1,
    Intervene  = 2,
    HardStop   = 3,
    EscalateL8 = 4, // Gray zone [0.40, 0.70] — advisory only!
};

const char* layer_name(SupervisorLayer layer) noexcept;
const char* action_name(DecisionAction action) noexcept;

// ---------------------------------------------------------------------------
// Input Event & Session Context Structures
// ---------------------------------------------------------------------------

struct ToolCallRecord {
    std::string tool_name;
    std::string raw_args;          // Raw JSON string (checked by L1 for malformed JSON)
    std::string canonical_args;    // Optional pre-canonicalized args; auto-canonicalized if empty
    std::string target_path;       // Target file path for read/edit/write/patch tools
    std::string content_hash;      // Post-edit file/diff content hash for A-B-A-B detection
    std::string command;           // Shell command (or extracted from raw_args for shell tools)
    bool        is_write          = false;
    bool        is_read           = false;
    bool        is_test           = false;
    bool        is_json_malformed = false;
    int         exit_code         = 0;
    bool        has_exit_code     = false;
};

struct GroundTruthEvidence {
    bool                     has_test_run              = false;
    int                      last_test_exit_code       = -1;
    bool                     last_test_after_last_edit = false;
    bool                     git_tree_changed          = false;
    uint64_t                 edits_since_start         = 0;
    uint64_t                 tests_run_since_start     = 0;
    std::vector<std::string> touched_files;
};

struct SessionContextMeta {
    std::string              session_id;
    std::string              trajectory_id;
    std::string              objective_text;
    std::vector<std::string> allowed_scope_paths;
    std::vector<std::string> acceptance_checklist;

    // Optional per-session hard caps (0 = fall back to SupervisorConfig defaults)
    uint32_t max_turns        = 0;
    double   max_wall_seconds = 0.0;
    uint64_t max_total_tokens = 0;
    double   max_cost_usd     = 0.0;

    // Optional workspace root used by L6 to anchor relative tool paths against absolute scope roots.
    // Kept at the end to preserve aggregate-initialization compatibility across existing tests.
    std::string workspace_root = {};
};

struct SupervisorTurnEvent {
    uint32_t turn_index       = 0;
    double   elapsed_wall_sec = 0.0;

    // Token & cost accounting for this turn
    uint64_t input_tokens        = 0; // UNCACHED prompt tokens only (prompt - cache_read_tokens)
    uint64_t cache_read_tokens   = 0; // cheap prefix hits: weighted in L3, excluded from the L1 budget
    uint64_t cache_write_tokens  = 0;
    uint64_t output_tokens       = 0;
    uint64_t thinking_tokens     = 0;
    double   cumulative_cost_usd = 0.0;

    // Optional explicit progress delta (if 0, supervisor also infers from unique edits/tests)
    double delta_progress = 0.0;

    std::string assistant_text;
    std::string thinking_text;

    std::vector<ToolCallRecord> tool_calls;
    GroundTruthEvidence         evidence;

    // Optional WarpGrid telemetry snapshot (L4)
    wh::warpgrid::WarpGridSnapshot warpgrid;
    bool                           has_warpgrid = false;

    // Optional post-compaction check (L6)
    bool        just_compacted = false;
    std::string post_compaction_summary;

    // Tool batches share the session turn index. Only the final event carries a completion claim.
    bool     has_mid_turn = false;
    uint32_t round_index  = 0;
};

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

struct SupervisorConfig {
    bool shadow_mode = true; // Phase 3 default: observe + record without mutating runtime

    // L1 Hard Caps
    uint32_t max_turns        = 80;
    double   max_wall_seconds = 1800.0;
    uint64_t max_total_tokens = 2000000;
    double   max_cost_usd     = 25.0;

    // L2 Heuristics
    uint32_t repeat_streak_threshold     = 3;
    double   jaccard_4gram_threshold     = 0.85;
    size_t   jaccard_min_tokens          = 12;
    uint32_t readonly_spin_new_threshold = 12; // consecutive read-only turns exploring new files
    uint32_t readonly_spin_dup_threshold = 5;  // consecutive read-only turns re-reading seen files

    // L3 Statistical Burn (1.25W / 0.1R / 5O)
    double   weight_input                = 1.0;
    double   weight_cache_write          = 1.25;
    double   weight_cache_read           = 0.10;
    double   weight_output               = 5.0;
    double   cusum_baseline_ratio        = 25000.0;  // weighted tokens per progress unit
    double   cusum_slack_k               = 15000.0;
    double   cusum_threshold_h           = 150000.0;
    uint32_t cusum_min_turns             = 3;
    uint64_t think_runaway_single_tokens = 4000;     // single-turn excessive <think> with trivial progress
    uint64_t think_runaway_cum_tokens    = 6500;     // multi-turn cumulative <think> without progress

    // L4 WarpGrid Telemetry
    float    prefix_cache_collapse_pts   = 25.0f;
    float    kv_high_water_pct           = 90.0f;
    uint32_t kv_sustained_turns          = 2;
    uint64_t nvme_thrash_reads_delta     = 10;
    float    nvme_thrash_vram_hit_max    = 0.65f;

    // L6 Context Drift
    double   scope_overlap_min           = 0.08;
    double   checklist_retention_min     = 0.60;

    // L7 Risk x Ambiguity Gate
    double   gray_zone_low               = 0.40;
    double   gray_zone_high              = 0.70;
    double   intervene_threshold         = 0.75;
    uint32_t cooldown_min_turns          = 3;
    double   cooldown_min_seconds        = 15.0;
};

// ---------------------------------------------------------------------------
// Per-Layer Result, Numeric Feature Vector & Decision
// ---------------------------------------------------------------------------

struct LayerEvaluation {
    SupervisorLayer layer      = SupervisorLayer::None;
    bool            triggered  = false;
    bool            hard_hit   = false;
    double          score      = 0.0; // canonical [0.0, 1.0]
    double          latency_us = 0.0;
    std::string     code;             // machine-readable signal code
    std::string     reason;
};

// Fixed-schema numeric tabular feature vector for Phase 4 LogReg/GBDT baseline.
struct FeatureVector {
    static constexpr size_t kNumFeatures = 30;

    double turn_index              = 0.0;
    double elapsed_wall_sec        = 0.0;
    double budget_ratio_turns      = 0.0;
    double budget_ratio_tokens     = 0.0;
    double budget_ratio_cost       = 0.0;
    double malformed_json_flag     = 0.0;
    double dangerous_cmd_flag      = 0.0;

    double l2_repeat_streak        = 0.0;
    double l2_pingpong_flag        = 0.0;
    double l2_jaccard_4gram        = 0.0;
    double l2_readonly_spin_streak = 0.0;

    double l3_weighted_burn        = 0.0;
    double l3_cusum_value          = 0.0;
    double l3_think_tokens         = 0.0;
    double l3_think_runaway_flag   = 0.0;

    double l4_warpgrid_online      = 0.0;
    double l4_loop_stop_delta      = 0.0;
    double l4_prefix_hit_drop_pts  = 0.0;
    double l4_kv_usage_pct         = 0.0;
    double l4_nvme_reads_delta     = 0.0;

    double l5_claim_detected       = 0.0;
    double l5_evidence_mismatch    = 0.0;

    double l6_scope_overlap_min    = 1.0;
    double l6_out_of_scope_edits   = 0.0;
    double l6_checklist_retention  = 1.0;

    double l1_score                = 0.0;
    double l2_score                = 0.0;
    double l3_score                = 0.0;
    double l4_score                = 0.0;
    double l5_score                = 0.0;
    // Note: l6_score + aggregate_score also serialized in JSON; to_array() returns the 30-dim vector.

    static const std::array<const char*, kNumFeatures>& feature_names() noexcept;
    std::array<double, kNumFeatures>                    to_array() const noexcept;
    wh::Json                                            to_json() const;
};

struct L8Advisory {
    std::string note;
    double      suggested_confidence = 0.5;
    bool        recommends_stop      = false; // Advisory input only — L7 NEVER lets L8 autonomously kill
    bool        recommends_approve   = false; // Advisory input only — L7 NEVER lets L8 autonomously approve
};

struct SupervisorDecision {
    std::string     session_id;
    std::string     trajectory_id;
    uint32_t        turn_index           = 0;
    bool            shadow_mode          = true;

    DecisionAction  action               = DecisionAction::Ok;
    DecisionAction  raw_action           = DecisionAction::Ok; // before cooldown suppression
    SupervisorLayer triggered_layer      = SupervisorLayer::None;
    double          aggregate_score      = 0.0;
    bool            hard_hit             = false;
    bool            cooldown_suppressed  = false;

    // L8 Escalation Invariant flags (Blueprint §4.3 / §8.1):
    bool            l8_escalated                 = false;
    bool            l8_advisory_only             = true;  // ALWAYS true
    bool            l8_can_autonomously_approve  = false; // ALWAYS false
    bool            l8_can_autonomously_kill     = false; // ALWAYS false
    std::string     l8_advisory_note;

    std::string     reason;
    std::string     signal_code;

    std::array<LayerEvaluation, 7> layers{}; // index 0..6 => L1..L7
    double                         l1_l6_latency_us = 0.0;
    double                         total_latency_us = 0.0;

    FeatureVector                  features;

    bool is_alert() const noexcept {
        return action == DecisionAction::Warn ||
               action == DecisionAction::Intervene ||
               action == DecisionAction::HardStop ||
               action == DecisionAction::EscalateL8;
    }

    wh::Json to_json() const;
};

// ---------------------------------------------------------------------------
// L1-L7 Deterministic Supervisor Funnel
// ---------------------------------------------------------------------------

class SupervisorFunnel {
public:
    explicit SupervisorFunnel(SupervisorConfig cfg = {});

    void begin_session(SessionContextMeta ctx);
    void reset();

    SupervisorDecision evaluate(const SupervisorTurnEvent& ev);

    // Strictly enforces L8 invariant: attaches advisory note only; NEVER autonomously kills
    // (cannot escalate to HardStop) and NEVER autonomously approves (cannot clear a hard hit or
    // downgrade a deterministic violation to Ok).
    static void apply_l8_advisory(SupervisorDecision& decision, const L8Advisory& advisory);

    const SupervisorConfig&   config() const noexcept { return cfg_; }
    const SessionContextMeta& context() const noexcept { return ctx_; }

    // Deterministic canonical helpers (exposed for testing & reuse)
    static uint64_t    fnv1a_64(std::string_view s) noexcept;
    static std::string canonicalize_json_args(const std::string& raw_args);
    static double      compute_4gram_jaccard(const std::vector<uint64_t>& a,
                                             const std::vector<uint64_t>& b);

private:
    LayerEvaluation eval_l1(const SupervisorTurnEvent& ev, FeatureVector& fv);
    LayerEvaluation eval_l2(const SupervisorTurnEvent& ev, FeatureVector& fv);
    LayerEvaluation eval_l3(const SupervisorTurnEvent& ev, FeatureVector& fv);
    LayerEvaluation eval_l4(const SupervisorTurnEvent& ev, FeatureVector& fv);
    LayerEvaluation eval_l5(const SupervisorTurnEvent& ev, FeatureVector& fv);
    LayerEvaluation eval_l6(const SupervisorTurnEvent& ev, FeatureVector& fv);
    LayerEvaluation eval_l7(const SupervisorTurnEvent& ev,
                            const std::array<LayerEvaluation, 7>& layers,
                            SupervisorDecision& out_dec);

    void compile_patterns();
    void index_session_scope();

    SupervisorConfig   cfg_{};
    SessionContextMeta ctx_{};

    // Pre-compiled linear-time regexes (compiled once in constructor; 0 ReDoS risk)
    std::vector<LinearRegex> l1_danger_regexes_;
    std::vector<std::string> l1_danger_labels_;
    std::vector<LinearRegex> l5_test_claim_regexes_;
    std::vector<LinearRegex> l5_fix_claim_regexes_;

    // L1 cumulative counters
    uint64_t cumulative_tokens_     = 0;
    uint32_t malformed_json_streak_ = 0;

    // L2 heuristic state
    uint64_t                                          edit_epoch_             = 0;
    uint64_t                                          last_call_sig_          = 0;
    uint32_t                                          consecutive_same_calls_ = 0;
    std::unordered_map<uint64_t, uint32_t>            epoch_call_counts_;
    std::unordered_map<std::string, std::vector<uint64_t>> file_edit_hashes_;
    std::vector<uint64_t>                             prev_assistant_4grams_;
    bool                                              has_prev_4grams_        = false;
    uint32_t                                          readonly_streak_        = 0;
    uint32_t                                          redundant_read_streak_  = 0;
    std::unordered_set<std::string>                   seen_read_paths_;
    std::unordered_set<std::string>                   seen_write_paths_;

    // L3 statistical burn state
    double   cusum_val_             = 0.0;
    uint32_t low_progress_turns_    = 0;
    uint64_t cum_idle_think_tokens_ = 0;

    // L4 WarpGrid state
    bool     has_prev_warpgrid_     = false;
    float    prev_prefix_hit_pct_   = 0.0f;
    uint64_t prev_loop_stop_events_ = 0;
    uint64_t prev_nvme_reads_       = 0;
    uint32_t kv_sustained_count_    = 0;

    // L5 ground-truth tracking fallback
    bool     saw_any_edit_          = false;
    bool     saw_test_after_edit_   = false;
    bool     saw_any_test_          = false;
    int      tracked_test_exit_     = -1;

    // L6 indexed objective & scope tokens
    std::unordered_set<std::string>              scope_tokens_;
    std::unordered_map<std::string, double>      scope_token_weights_;
    std::string                                  norm_workspace_root_;
    std::vector<std::string>                     norm_allowed_prefixes_;
    uint32_t                                     out_of_scope_edit_count_ = 0;

    // L7 cooldown state
    bool     has_emitted_noncritical_    = false;
    uint32_t last_noncritical_turn_      = 0;
    double   last_noncritical_wall_sec_  = 0.0;
};

// ---------------------------------------------------------------------------
// Confusion Matrix, Latency Stats & Shadow-Mode JSONL Recorder
// ---------------------------------------------------------------------------

struct ConfusionMatrix {
    uint64_t tp = 0;
    uint64_t fp = 0;
    uint64_t tn = 0;
    uint64_t fn = 0;

    double precision() const noexcept {
        const uint64_t denom = tp + fp;
        return denom == 0 ? 1.0 : static_cast<double>(tp) / static_cast<double>(denom);
    }
    double recall() const noexcept {
        const uint64_t denom = tp + fn;
        return denom == 0 ? 1.0 : static_cast<double>(tp) / static_cast<double>(denom);
    }
    double fpr() const noexcept {
        const uint64_t denom = fp + tn;
        return denom == 0 ? 0.0 : static_cast<double>(fp) / static_cast<double>(denom);
    }
    double f1() const noexcept {
        const double p = precision();
        const double r = recall();
        return (p + r) <= 0.0 ? 0.0 : (2.0 * p * r) / (p + r);
    }
    double accuracy() const noexcept {
        const uint64_t total = tp + fp + tn + fn;
        return total == 0 ? 1.0 : static_cast<double>(tp + tn) / static_cast<double>(total);
    }
};

struct LatencyStats {
    size_t count   = 0;
    double min_us  = 0.0;
    double mean_us = 0.0;
    double p50_us  = 0.0;
    double p95_us  = 0.0;
    double p99_us  = 0.0;
    double max_us  = 0.0;

    static LatencyStats compute(std::vector<double> samples);
};

class ShadowModeRecorder {
public:
    explicit ShadowModeRecorder(std::string jsonl_path = "");

    void set_jsonl_path(std::string path) { jsonl_path_ = std::move(path); }
    const std::string& jsonl_path() const noexcept { return jsonl_path_; }

    // Record one evaluated turn decision (appends 1 JSONL line if jsonl_path_ is non-empty).
    bool record_decision(const SupervisorDecision& dec, std::string* err = nullptr);

    // Record a labeled trajectory outcome for exact confusion matrix calculation.
    void record_trajectory_outcome(const std::string& trajectory_id,
                                   bool expected_failure,
                                   bool predicted_failure,
                                   SupervisorLayer first_triggered_layer = SupervisorLayer::None,
                                   std::string detail = "");

    const ConfusionMatrix& confusion_matrix() const noexcept { return cm_; }
    LatencyStats           l1_l6_latency_stats() const;
    LatencyStats           total_latency_stats() const;
    LatencyStats           layer_latency_stats(SupervisorLayer layer) const;

    uint64_t total_decisions_logged() const noexcept { return decisions_logged_; }
    void     clear();

private:
    std::string                  jsonl_path_;
    ConfusionMatrix              cm_{};
    uint64_t                     decisions_logged_ = 0;
    std::vector<double>          l1_l6_latencies_us_;
    std::vector<double>          total_latencies_us_;
    std::array<std::vector<double>, 7> per_layer_latencies_us_;
};

} // namespace wh::supervisor

namespace wh {
using supervisor::SupervisorLayer;
using supervisor::DecisionAction;
using supervisor::ToolCallRecord;
using supervisor::GroundTruthEvidence;
using supervisor::SessionContextMeta;
using supervisor::SupervisorTurnEvent;
using supervisor::SupervisorConfig;
using supervisor::LayerEvaluation;
using supervisor::FeatureVector;
using supervisor::L8Advisory;
using supervisor::SupervisorDecision;
using supervisor::SupervisorFunnel;
using supervisor::ConfusionMatrix;
using supervisor::LatencyStats;
using supervisor::ShadowModeRecorder;
} // namespace wh
