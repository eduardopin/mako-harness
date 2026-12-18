#pragma once
// MAKO Harness v4 — Phase 4 (Decision 2A): Zero-Dep C++20 Tabular Baselines
//
// Pure C++20 tabular classifiers operating directly on the 32 numeric features
// exported by F3A ShadowModeRecorder (shadow_decisions.jsonl):
//   - LogisticRegressionModel: L2-regularized gradient descent with strict
//     training-fold feature standardization (zero leakage) and calibrated
//     probability threshold enforcing FPR <= 2%.
//   - GbdtStumpEnsemble: shallow Gradient-Boosted Decision Trees (32-64 trees,
//     depth 2, lr=0.1, binary log-loss) with deterministic split search and
//     calibrated threshold enforcing FPR <= 2%.
//   - ShadowDatasetLoader + 5-fold stratified cross-validation (Precision,
//     Recall, FPR, F1, AUC-PR, inference latency us).
//   - Decision 2A Scientific Activation Gate (evaluate_slm_activation_gate).

#include "harness/json.hpp"
#include "supervisor/supervisor_funnel.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wh::watchdog {

// Exact 32 numeric features exported in SupervisorDecision::to_json()["features"]:
// 30 FeatureVector fields + l6_score + aggregate_score.
inline constexpr size_t kNumShadowFeatures = 32;

using FeatureArray = std::array<double, kNumShadowFeatures>;

const std::array<const char*, kNumShadowFeatures>& shadow_feature_names() noexcept;

FeatureArray extract_features(const wh::supervisor::SupervisorDecision& dec) noexcept;

bool extract_features_from_json(const wh::Json& features_obj,
                                FeatureArray&   out,
                                std::string*    err = nullptr);

// ---------------------------------------------------------------------------
// Shadow Dataset & Loader (shadow_decisions.jsonl)
// ---------------------------------------------------------------------------

struct ShadowSample {
    std::string  session_id;
    std::string  trajectory_id;
    uint32_t     turn_index = 0;
    FeatureArray features{};
    int          label = -1; // 0 = negative (normal/hard-negative), 1 = failure, -1 = unlabeled
    std::string  action;
    std::string  triggered_layer;
    std::string  signal_code;
};

struct ShadowDataset {
    std::vector<ShadowSample> samples;

    size_t size() const noexcept { return samples.size(); }
    bool   empty() const noexcept { return samples.empty(); }
    size_t positives() const noexcept;
    size_t negatives() const noexcept;
};

class ShadowDatasetLoader {
public:
    // Load all decision records from shadow_decisions.jsonl.
    // If a record contains "label" or "expected_failure", sets sample.label accordingly.
    static bool load_jsonl(const std::string& jsonl_path,
                           ShadowDataset&     out,
                           std::string*       err = nullptr);

    // Load shadow_decisions.jsonl and attach ground-truth trajectory labels.
    // When aggregate_by_trajectory == true (recommended for multi-turn trajectories),
    // collapses each trajectory's turns into one worst-case 32-feature vector
    // (min for l6_scope_overlap_min and l6_checklist_retention; max for all other 30 features).
    static bool load_jsonl_with_labels(
        const std::string&                            jsonl_path,
        const std::unordered_map<std::string, bool>&  trajectory_labels,
        ShadowDataset&                                out,
        bool                                          aggregate_by_trajectory = true,
        std::string*                                  err = nullptr);
};

// ---------------------------------------------------------------------------
// Evaluation Metrics & Calibration Utilities
// ---------------------------------------------------------------------------

struct TabularMetrics {
    uint64_t tp = 0;
    uint64_t fp = 0;
    uint64_t tn = 0;
    uint64_t fn = 0;

    double precision       = 0.0;
    double recall          = 0.0;
    double fpr             = 0.0;
    double f1              = 0.0;
    double auc_pr          = 0.0;
    double mean_latency_us = 0.0;
    double p50_latency_us  = 0.0;
    double p95_latency_us  = 0.0;
    double p99_latency_us  = 0.0;
    double peak_ram_mib    = 0.0;

    size_t              num_folds     = 0;
    size_t              total_samples = 0;
    std::vector<double> fold_thresholds;
};

// Compute exact Area Under Precision-Recall Curve from (score, label in {0,1}) pairs.
double compute_auc_pr(const std::vector<std::pair<double, int>>& score_label_pairs);

// Calibrate probability threshold strictly on training fold scores to maximize F1
// subject to training FPR <= target_max_fpr, choosing a max-margin midpoint for
// stable generalization.
double calibrate_threshold_for_max_fpr(const std::vector<double>& scores,
                                       const std::vector<int>&    labels,
                                       double                     target_max_fpr = 0.02);

// ---------------------------------------------------------------------------
// Model 1: L2-Regularized Logistic Regression
// ---------------------------------------------------------------------------

struct LogisticRegressionConfig {
    double l2_lambda      = 1e-2;
    double learning_rate  = 0.25;
    size_t max_epochs     = 600;
    double grad_tol       = 1e-6;
    double target_max_fpr = 0.02;
    bool   standardize    = true;
};

class LogisticRegressionModel {
public:
    explicit LogisticRegressionModel(LogisticRegressionConfig cfg = {});

    bool   fit(const std::vector<ShadowSample>& train_samples);
    double predict_proba(const FeatureArray& x) const noexcept;
    bool   predict(const FeatureArray& x) const noexcept;

    bool   is_fitted() const noexcept { return fitted_; }
    double threshold() const noexcept { return threshold_; }
    double bias() const noexcept { return bias_; }
    const FeatureArray& weights() const noexcept { return weights_; }
    const FeatureArray& feature_means() const noexcept { return mean_; }
    const FeatureArray& feature_stds() const noexcept { return std_; }
    const LogisticRegressionConfig& config() const noexcept { return cfg_; }
    size_t estimated_memory_bytes() const noexcept;

private:
    LogisticRegressionConfig cfg_{};
    FeatureArray             mean_{};
    FeatureArray             std_{};
    FeatureArray             inv_std_{};
    FeatureArray             weights_{};
    double                   bias_      = 0.0;
    double                   threshold_ = 0.5;
    bool                     fitted_    = false;
};

// ---------------------------------------------------------------------------
// Model 2: Shallow Gradient-Boosted Decision Stumps / Trees (Depth 2, Log-Loss)
// ---------------------------------------------------------------------------

struct GbdtConfig {
    size_t num_trees         = 48;
    size_t max_depth         = 2;
    double learning_rate     = 0.1;
    double l2_reg            = 1.0;
    double min_child_hessian = 0.5;
    size_t min_samples_leaf  = 2;
    double min_split_gain    = 1e-6;
    double target_max_fpr    = 0.02;
};

struct GbdtNode {
    int32_t feature_idx = -1; // -1 indicates leaf node
    double  split_val   = 0.0;
    double  leaf_value  = 0.0;
    int32_t left_child  = -1;
    int32_t right_child = -1;
};

struct GbdtTree {
    std::vector<GbdtNode> nodes;
    double predict(const FeatureArray& x) const noexcept;
};

class GbdtStumpEnsemble {
public:
    explicit GbdtStumpEnsemble(GbdtConfig cfg = {});

    bool   fit(const std::vector<ShadowSample>& train_samples);
    double predict_proba(const FeatureArray& x) const noexcept;
    bool   predict(const FeatureArray& x) const noexcept;

    bool   is_fitted() const noexcept { return fitted_; }
    double threshold() const noexcept { return threshold_; }
    double base_score() const noexcept { return base_score_; }
    size_t num_trees() const noexcept { return trees_.size(); }
    const std::vector<GbdtTree>& trees() const noexcept { return trees_; }
    const GbdtConfig& config() const noexcept { return cfg_; }
    size_t estimated_memory_bytes() const noexcept;

private:
    GbdtTree build_tree(const std::vector<ShadowSample>& samples,
                        const std::vector<double>&       grad,
                        const std::vector<double>&       hess) const;

    GbdtConfig            cfg_{};
    double                base_score_ = 0.0;
    double                threshold_  = 0.5;
    std::vector<GbdtTree> trees_;
    bool                  fitted_ = false;
};

// ---------------------------------------------------------------------------
// 5-Fold Stratified Cross-Validation
// ---------------------------------------------------------------------------

TabularMetrics evaluate_cv(const ShadowDataset&            dataset,
                           const LogisticRegressionConfig& cfg     = {},
                           size_t                          k_folds = 5,
                           uint64_t                        seed    = 42);

TabularMetrics evaluate_cv(const ShadowDataset& dataset,
                           const GbdtConfig&    cfg     = {},
                           size_t               k_folds = 5,
                           uint64_t             seed    = 42);

// ---------------------------------------------------------------------------
// Decision 2A Scientific Activation Gate
// ---------------------------------------------------------------------------

struct SlmCandidateMetrics {
    double precision      = 0.0;
    double recall         = 0.0;
    double fpr            = 0.0;
    double f1             = 0.0;
    double auc_pr         = 0.0;
    double peak_ram_mib   = 0.0;
    double vram_mib       = 0.0;
    double p95_latency_ms = 0.0;
};

enum class SlmGateDecision : uint8_t {
    StayOnTabularBaseline = 0,
    EnableSlm             = 1,
};

struct SlmGateResult {
    SlmGateDecision          decision = SlmGateDecision::StayOnTabularBaseline;
    std::string              reason;
    std::vector<std::string> failed_checks;
    double                   f1_delta = 0.0;
};

// Returns EnableSlm ONLY IF:
//   slm.f1 > tabular.f1
//   && slm.fpr <= 0.02
//   && slm.peak_ram_mib <= 430.0
//   && slm.vram_mib == 0.0
//   && slm.p95_latency_ms <= 150.0
SlmGateResult evaluate_slm_activation_gate(const TabularMetrics&      tabular_metrics,
                                           const SlmCandidateMetrics& slm_metrics);

} // namespace wh::watchdog
