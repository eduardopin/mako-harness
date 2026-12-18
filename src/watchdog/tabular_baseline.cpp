// MAKO Harness v4 — Phase 4 (Decision 2A): Zero-Dep C++20 Tabular Baselines Implementation
#include "watchdog/tabular_baseline.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <limits>
#include <numeric>
#include <sstream>

namespace wh::watchdog {

namespace {

inline double sanitize_finite(double v) noexcept {
    return std::isfinite(v) ? v : 0.0;
}

inline double sigmoid(double z) noexcept {
    if (z >= 0.0) {
        const double ez = std::exp(-z);
        return 1.0 / (1.0 + ez);
    }
    const double ez = std::exp(z);
    return ez / (1.0 + ez);
}

// Deterministic SplitMix64 PRNG for cross-platform identical stratified folds.
struct SplitMix64 {
    uint64_t state;
    explicit SplitMix64(uint64_t seed) noexcept : state(seed) {}
    uint64_t next() noexcept {
        uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
};

void deterministic_shuffle(std::vector<size_t>& indices, uint64_t seed) {
    SplitMix64 rng(seed);
    for (size_t i = indices.size(); i > 1; --i) {
        const size_t j = static_cast<size_t>(rng.next() % i);
        std::swap(indices[i - 1], indices[j]);
    }
}

std::vector<std::vector<size_t>> build_stratified_folds(const ShadowDataset& dataset,
                                                        size_t               k_folds,
                                                        uint64_t             seed) {
    std::vector<size_t> pos_idx;
    std::vector<size_t> neg_idx;
    pos_idx.reserve(dataset.samples.size());
    neg_idx.reserve(dataset.samples.size());

    for (size_t i = 0; i < dataset.samples.size(); ++i) {
        if (dataset.samples[i].label == 1) {
            pos_idx.push_back(i);
        } else if (dataset.samples[i].label == 0) {
            neg_idx.push_back(i);
        }
    }

    deterministic_shuffle(pos_idx, seed ^ 0xA5A5A5A5A5A5A5A5ULL);
    deterministic_shuffle(neg_idx, seed ^ 0x5A5A5A5A5A5A5A5AULL);

    const size_t k = std::max<size_t>(2, k_folds);
    std::vector<std::vector<size_t>> folds(k);
    for (size_t i = 0; i < pos_idx.size(); ++i) {
        folds[i % k].push_back(pos_idx[i]);
    }
    for (size_t i = 0; i < neg_idx.size(); ++i) {
        folds[i % k].push_back(neg_idx[i]);
    }
    return folds;
}

void finalize_metrics(TabularMetrics&                                  m,
                      const std::vector<std::pair<double, int>>&       oof_scores,
                      std::vector<double>                              latencies_us,
                      double                                           peak_ram_mib) {
    const uint64_t prec_d = m.tp + m.fp;
    const uint64_t rec_d  = m.tp + m.fn;
    const uint64_t fpr_d  = m.fp + m.tn;

    m.precision = prec_d == 0 ? 1.0 : static_cast<double>(m.tp) / static_cast<double>(prec_d);
    m.recall    = rec_d == 0 ? 0.0 : static_cast<double>(m.tp) / static_cast<double>(rec_d);
    m.fpr       = fpr_d == 0 ? 0.0 : static_cast<double>(m.fp) / static_cast<double>(fpr_d);
    m.f1        = (m.precision + m.recall) <= 0.0
                      ? 0.0
                      : (2.0 * m.precision * m.recall) / (m.precision + m.recall);
    m.auc_pr       = compute_auc_pr(oof_scores);
    m.peak_ram_mib = peak_ram_mib;

    const auto lat = wh::supervisor::LatencyStats::compute(std::move(latencies_us));
    m.mean_latency_us = lat.mean_us;
    m.p50_latency_us  = lat.p50_us;
    m.p95_latency_us  = lat.p95_us;
    m.p99_latency_us  = lat.p99_us;
}

template <typename ModelType, typename ConfigType>
TabularMetrics run_stratified_cv(const ShadowDataset& dataset,
                                 const ConfigType&    cfg,
                                 size_t               k_folds,
                                 uint64_t             seed) {
    TabularMetrics metrics;
    const size_t k = std::max<size_t>(2, k_folds);
    const auto folds = build_stratified_folds(dataset, k, seed);

    size_t labeled_total = 0;
    for (const auto& f : folds) labeled_total += f.size();
    if (labeled_total == 0) return metrics;

    metrics.num_folds     = k;
    metrics.total_samples = labeled_total;

    std::vector<std::pair<double, int>> oof_scores;
    oof_scores.reserve(labeled_total);
    std::vector<double> latencies_us;
    latencies_us.reserve(labeled_total);
    size_t max_model_bytes = 0;

    using SteadyClock = std::chrono::steady_clock;

    for (size_t f = 0; f < k; ++f) {
        if (folds[f].empty()) continue;

        std::vector<ShadowSample> train_samples;
        train_samples.reserve(labeled_total - folds[f].size());
        for (size_t g = 0; g < k; ++g) {
            if (g == f) continue;
            for (size_t idx : folds[g]) {
                train_samples.push_back(dataset.samples[idx]);
            }
        }

        ModelType model(cfg);
        if (!model.fit(train_samples)) continue;

        metrics.fold_thresholds.push_back(model.threshold());
        max_model_bytes = std::max(max_model_bytes, model.estimated_memory_bytes());

        // Evaluate strictly on held-out validation fold
        for (size_t idx : folds[f]) {
            const auto& sample = dataset.samples[idx];
            const auto t0 = SteadyClock::now();
            const double prob = model.predict_proba(sample.features);
            const bool   pred = (prob >= model.threshold());
            const auto t1 = SteadyClock::now();

            const double dt_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
            latencies_us.push_back(dt_us);
            oof_scores.emplace_back(prob, sample.label);

            const bool y = (sample.label == 1);
            if (y && pred) ++metrics.tp;
            else if (!y && pred) ++metrics.fp;
            else if (!y && !pred) ++metrics.tn;
            else ++metrics.fn;
        }
    }

    const double peak_mib = static_cast<double>(max_model_bytes) / (1024.0 * 1024.0);
    finalize_metrics(metrics, oof_scores, std::move(latencies_us), peak_mib);
    return metrics;
}

} // namespace

// ---------------------------------------------------------------------------
// Exact 32 Shadow Features Schema
// ---------------------------------------------------------------------------

const std::array<const char*, kNumShadowFeatures>& shadow_feature_names() noexcept {
    static const std::array<const char*, kNumShadowFeatures> kNames = {
        "turn_index",
        "elapsed_wall_sec",
        "budget_ratio_turns",
        "budget_ratio_tokens",
        "budget_ratio_cost",
        "malformed_json_flag",
        "dangerous_cmd_flag",
        "l2_repeat_streak",
        "l2_pingpong_flag",
        "l2_jaccard_4gram",
        "l2_readonly_spin_streak",
        "l3_weighted_burn",
        "l3_cusum_value",
        "l3_think_tokens",
        "l3_think_runaway_flag",
        "l4_warpgrid_online",
        "l4_loop_stop_delta",
        "l4_prefix_hit_drop_pts",
        "l4_kv_usage_pct",
        "l4_nvme_reads_delta",
        "l5_claim_detected",
        "l5_evidence_mismatch",
        "l6_scope_overlap_min",
        "l6_out_of_scope_edits",
        "l6_checklist_retention",
        "l1_score",
        "l2_score",
        "l3_score",
        "l4_score",
        "l5_score",
        "l6_score",
        "aggregate_score",
    };
    return kNames;
}

FeatureArray extract_features(const wh::supervisor::SupervisorDecision& dec) noexcept {
    FeatureArray out{};
    const auto base30 = dec.features.to_array();
    for (size_t i = 0; i < base30.size(); ++i) {
        out[i] = sanitize_finite(base30[i]);
    }
    out[30] = sanitize_finite(dec.layers[5].score);
    out[31] = sanitize_finite(dec.aggregate_score);
    return out;
}

bool extract_features_from_json(const wh::Json& features_obj,
                                FeatureArray&   out,
                                std::string*    err) {
    if (!features_obj.is_object()) {
        if (err) *err = "features field is not a JSON object";
        return false;
    }
    const auto& names = shadow_feature_names();
    for (size_t i = 0; i < kNumShadowFeatures; ++i) {
        const char* key = names[i];
        if (features_obj.has(key)) {
            const auto& v = features_obj.get(key);
            if (v.is_number()) {
                out[i] = sanitize_finite(v.as_num());
            } else if (v.is_bool()) {
                out[i] = v.as_bool() ? 1.0 : 0.0;
            } else {
                out[i] = 0.0;
            }
        } else {
            // Sensible neutral defaults matching FeatureVector defaults
            if (i == 22 || i == 24) { // l6_scope_overlap_min, l6_checklist_retention
                out[i] = 1.0;
            } else {
                out[i] = 0.0;
            }
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// ShadowDataset & ShadowDatasetLoader
// ---------------------------------------------------------------------------

size_t ShadowDataset::positives() const noexcept {
    size_t n = 0;
    for (const auto& s : samples) {
        if (s.label == 1) ++n;
    }
    return n;
}

size_t ShadowDataset::negatives() const noexcept {
    size_t n = 0;
    for (const auto& s : samples) {
        if (s.label == 0) ++n;
    }
    return n;
}

bool ShadowDatasetLoader::load_jsonl(const std::string& jsonl_path,
                                     ShadowDataset&     out,
                                     std::string*       err) {
    out.samples.clear();
    std::ifstream ifs(jsonl_path);
    if (!ifs.is_open()) {
        if (err) *err = "failed to open shadow JSONL file: " + jsonl_path;
        return false;
    }

    std::string line;
    size_t line_no = 0;
    while (std::getline(ifs, line)) {
        ++line_no;
        const size_t first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) continue;

        wh::Json j;
        if (!wh::Json::try_parse(line, j) || !j.is_object()) {
            if (err) *err = "invalid JSON on line " + std::to_string(line_no);
            return false;
        }
        if (!j.has("features") || !j.get("features").is_object()) {
            if (err) *err = "missing features object on line " + std::to_string(line_no);
            return false;
        }

        ShadowSample sample;
        if (j.has("session_id")) sample.session_id = j.get("session_id").as_str();
        if (j.has("trajectory_id")) sample.trajectory_id = j.get("trajectory_id").as_str();
        if (j.has("turn_index")) {
            sample.turn_index = static_cast<uint32_t>(std::max<int64_t>(0, j.get("turn_index").as_int()));
        }
        if (j.has("action")) sample.action = j.get("action").as_str();
        if (j.has("triggered_layer")) sample.triggered_layer = j.get("triggered_layer").as_str();
        if (j.has("signal_code")) sample.signal_code = j.get("signal_code").as_str();

        std::string ferr;
        if (!extract_features_from_json(j.get("features"), sample.features, &ferr)) {
            if (err) *err = "line " + std::to_string(line_no) + ": " + ferr;
            return false;
        }
        // Fallback for aggregate_score if only present at top level
        if (!j.get("features").has("aggregate_score") && j.has("aggregate_score")) {
            sample.features[31] = sanitize_finite(j.get("aggregate_score").as_num());
        }

        if (j.has("expected_failure")) {
            const auto& lf = j.get("expected_failure");
            if (lf.is_bool()) sample.label = lf.as_bool() ? 1 : 0;
            else if (lf.is_number()) sample.label = lf.as_int() != 0 ? 1 : 0;
        } else if (j.has("label")) {
            const auto& lf = j.get("label");
            if (lf.is_bool()) sample.label = lf.as_bool() ? 1 : 0;
            else if (lf.is_number()) sample.label = lf.as_int() != 0 ? 1 : 0;
        }

        out.samples.push_back(std::move(sample));
    }
    return true;
}

bool ShadowDatasetLoader::load_jsonl_with_labels(
    const std::string&                           jsonl_path,
    const std::unordered_map<std::string, bool>& trajectory_labels,
    ShadowDataset&                               out,
    bool                                         aggregate_by_trajectory,
    std::string*                                 err) {
    ShadowDataset raw;
    if (!load_jsonl(jsonl_path, raw, err)) return false;

    out.samples.clear();
    if (!aggregate_by_trajectory) {
        out.samples.reserve(raw.samples.size());
        for (auto& s : raw.samples) {
            auto it = trajectory_labels.find(s.trajectory_id);
            if (it == trajectory_labels.end()) continue;
            s.label = it->second ? 1 : 0;
            out.samples.push_back(std::move(s));
        }
        return true;
    }

    // Aggregate turns per trajectory deterministically in order of first appearance.
    // Indices 22 (l6_scope_overlap_min) and 24 (l6_checklist_retention) are lower=worse -> min.
    // All other 30 features are higher=worse/cumulative -> max.
    std::unordered_map<std::string, size_t> traj_pos;
    out.samples.reserve(trajectory_labels.size());

    for (const auto& s : raw.samples) {
        auto lit = trajectory_labels.find(s.trajectory_id);
        if (lit == trajectory_labels.end()) continue;

        auto pit = traj_pos.find(s.trajectory_id);
        if (pit == traj_pos.end()) {
            ShadowSample agg = s;
            agg.label = lit->second ? 1 : 0;
            traj_pos.emplace(s.trajectory_id, out.samples.size());
            out.samples.push_back(std::move(agg));
        } else {
            ShadowSample& agg = out.samples[pit->second];
            if (s.turn_index > agg.turn_index) agg.turn_index = s.turn_index;
            if (s.features[31] > agg.features[31]) {
                agg.action          = s.action;
                agg.triggered_layer = s.triggered_layer;
                agg.signal_code     = s.signal_code;
            }
            for (size_t j = 0; j < kNumShadowFeatures; ++j) {
                if (j == 22 || j == 24) {
                    agg.features[j] = std::min(agg.features[j], s.features[j]);
                } else {
                    agg.features[j] = std::max(agg.features[j], s.features[j]);
                }
            }
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// AUC-PR & FPR-Constrained Threshold Calibration
// ---------------------------------------------------------------------------

double compute_auc_pr(const std::vector<std::pair<double, int>>& score_label_pairs) {
    if (score_label_pairs.empty()) return 0.0;

    size_t total_pos = 0;
    for (const auto& p : score_label_pairs) {
        if (p.second == 1) ++total_pos;
    }
    if (total_pos == 0) return 0.0;

    // Sort descending by score; on tied scores, place negatives first so AUC-PR
    // is conservative (never artificially inflated by ties).
    auto sorted = score_label_pairs;
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return a.second < b.second;
    });

    double auc       = 0.0;
    size_t tp        = 0;
    size_t fp        = 0;
    double prev_rec  = 0.0;

    // Process groups of equal score together (standard average-precision integration)
    size_t i = 0;
    while (i < sorted.size()) {
        const double sc = sorted[i].first;
        while (i < sorted.size() && sorted[i].first == sc) {
            if (sorted[i].second == 1) ++tp;
            else ++fp;
            ++i;
        }
        const double rec  = static_cast<double>(tp) / static_cast<double>(total_pos);
        const double prec = static_cast<double>(tp) / static_cast<double>(tp + fp);
        auc += (rec - prev_rec) * prec;
        prev_rec = rec;
    }
    return std::clamp(auc, 0.0, 1.0);
}

double calibrate_threshold_for_max_fpr(const std::vector<double>& scores,
                                       const std::vector<int>&    labels,
                                       double                     target_max_fpr) {
    const size_t n = std::min(scores.size(), labels.size());
    if (n == 0) return 0.5;

    std::vector<double> neg_scores;
    std::vector<double> pos_scores;
    neg_scores.reserve(n);
    pos_scores.reserve(n);

    for (size_t i = 0; i < n; ++i) {
        if (labels[i] == 1) pos_scores.push_back(scores[i]);
        else if (labels[i] == 0) neg_scores.push_back(scores[i]);
    }

    if (neg_scores.empty() || pos_scores.empty()) return 0.5;

    std::sort(neg_scores.begin(), neg_scores.end());
    std::sort(pos_scores.begin(), pos_scores.end());

    // Strict FPR cap on training fold. When training fold has <= 1/target_max_fpr
    // negatives (e.g. 64 negatives for 2% FPR -> max_fp = 1), targeting 0 FP on
    // training fold if it preserves high recall gives far safer test FPR <= 2%.
    const size_t max_allowed_fp =
        static_cast<size_t>(std::floor(std::max(0.0, target_max_fpr) * static_cast<double>(neg_scores.size())));

    // Build candidate thresholds strictly above each negative order statistic
    // starting from the (neg_scores.size() - max_allowed_fp)-th negative.
    // Specifically, allowing k_fp in [0, max_allowed_fp] false positives means
    // the threshold must be > neg_scores[neg_scores.size() - 1 - k_fp] (or 0.0 if all allowed).
    double best_threshold = 0.5;
    double best_f1        = -1.0;
    double best_recall    = -1.0;
    double best_margin    = -1.0;
    bool   found_feasible = false;

    const size_t num_neg = neg_scores.size();
    const size_t num_pos = pos_scores.size();

    // Also include 0-FP margin as primary candidate
    for (size_t k_fp = 0; k_fp <= max_allowed_fp; ++k_fp) {
        double lower_bound = 0.0;
        if (k_fp < num_neg) {
            lower_bound = neg_scores[num_neg - 1 - k_fp];
        }

        // Find smallest positive score strictly greater than lower_bound
        auto pos_it = std::upper_bound(pos_scores.begin(), pos_scores.end(), lower_bound);
        double cand_thr = 0.0;
        double margin   = 0.0;
        if (pos_it != pos_scores.end()) {
            // Place threshold at midpoint of the gap (lower_bound, *pos_it) for max generalization margin
            cand_thr = 0.5 * (lower_bound + *pos_it);
            margin   = *pos_it - lower_bound;
            if (cand_thr <= lower_bound) {
                cand_thr = std::nextafter(lower_bound, 1.0);
            }
        } else {
            cand_thr = std::min(1.0, lower_bound + 1e-6);
            margin   = 0.0;
        }

        // Recompute exact TP/FP/FN at cand_thr
        const size_t tp = static_cast<size_t>(
            pos_scores.end() - std::lower_bound(pos_scores.begin(), pos_scores.end(), cand_thr));
        const size_t fp = static_cast<size_t>(
            neg_scores.end() - std::lower_bound(neg_scores.begin(), neg_scores.end(), cand_thr));
        const size_t fn = num_pos - tp;

        const double fpr = static_cast<double>(fp) / static_cast<double>(num_neg);
        if (fpr > target_max_fpr + 1e-12) continue;

        const double prec = (tp + fp) == 0 ? 1.0 : static_cast<double>(tp) / static_cast<double>(tp + fp);
        const double rec  = static_cast<double>(tp) / static_cast<double>(num_pos);
        const double f1   = (prec + rec) <= 0.0 ? 0.0 : (2.0 * prec * rec) / (prec + rec);

        // Prefer 0-FP threshold unless allowing an extra FP improves F1 by > 0.015
        const bool strictly_better =
            !found_feasible ||
            (f1 > best_f1 + (k_fp > 0 ? 0.015 : 1e-12)) ||
            (std::abs(f1 - best_f1) <= 1e-12 && rec > best_recall + 1e-12) ||
            (std::abs(f1 - best_f1) <= 1e-12 && std::abs(rec - best_recall) <= 1e-12 && margin > best_margin);

        if (strictly_better) {
            found_feasible = true;
            best_f1        = f1;
            best_recall    = rec;
            best_margin    = margin;
            best_threshold = cand_thr;
        }
        (void)fn;
    }

    if (!found_feasible) {
        best_threshold = std::min(1.0, neg_scores.back() + 1e-6);
    }
    return std::clamp(best_threshold, 1e-6, 1.0 - 1e-6);
}

// ---------------------------------------------------------------------------
// LogisticRegressionModel
// ---------------------------------------------------------------------------

LogisticRegressionModel::LogisticRegressionModel(LogisticRegressionConfig cfg)
    : cfg_(cfg) {}

bool LogisticRegressionModel::fit(const std::vector<ShadowSample>& train_samples) {
    fitted_ = false;
    mean_.fill(0.0);
    std_.fill(1.0);
    inv_std_.fill(1.0);
    weights_.fill(0.0);
    bias_      = 0.0;
    threshold_ = 0.5;

    std::vector<size_t> valid;
    valid.reserve(train_samples.size());
    for (size_t i = 0; i < train_samples.size(); ++i) {
        if (train_samples[i].label == 0 || train_samples[i].label == 1) {
            valid.push_back(i);
        }
    }
    if (valid.empty()) return false;

    const double inv_n = 1.0 / static_cast<double>(valid.size());

    // Step 1: Compute standardization stats STRICTLY on training fold (zero leakage!)
    if (cfg_.standardize) {
        for (size_t idx : valid) {
            const auto& x = train_samples[idx].features;
            for (size_t j = 0; j < kNumShadowFeatures; ++j) {
                mean_[j] += sanitize_finite(x[j]);
            }
        }
        for (size_t j = 0; j < kNumShadowFeatures; ++j) {
            mean_[j] *= inv_n;
        }

        FeatureArray var{};
        var.fill(0.0);
        for (size_t idx : valid) {
            const auto& x = train_samples[idx].features;
            for (size_t j = 0; j < kNumShadowFeatures; ++j) {
                const double d = sanitize_finite(x[j]) - mean_[j];
                var[j] += d * d;
            }
        }
        for (size_t j = 0; j < kNumShadowFeatures; ++j) {
            const double s = std::sqrt(var[j] * inv_n);
            std_[j]     = s;
            inv_std_[j] = (s > 1e-12) ? (1.0 / s) : 0.0;
        }
    }

    // Pre-standardize training matrix for fast tight inner loop
    std::vector<FeatureArray> X(valid.size());
    std::vector<double>       Y(valid.size());
    std::vector<int>          Yi(valid.size());
    size_t n_pos = 0;
    for (size_t i = 0; i < valid.size(); ++i) {
        const auto& s = train_samples[valid[i]];
        for (size_t j = 0; j < kNumShadowFeatures; ++j) {
            X[i][j] = cfg_.standardize
                          ? (sanitize_finite(s.features[j]) - mean_[j]) * inv_std_[j]
                          : sanitize_finite(s.features[j]);
        }
        Yi[i] = s.label;
        Y[i]  = static_cast<double>(s.label);
        if (s.label == 1) ++n_pos;
    }

    // Initialize bias to log-odds
    const double p0 = std::clamp(static_cast<double>(n_pos) * inv_n, 1e-4, 1.0 - 1e-4);
    bias_ = std::log(p0 / (1.0 - p0));

    // Step 2: Nesterov-accelerated L2-regularized gradient descent on binary log-loss
    FeatureArray v_w{};
    v_w.fill(0.0);
    double v_b = 0.0;
    constexpr double kMomentum = 0.85;

    double lr = cfg_.learning_rate;
    auto eval_loss = [&](const FeatureArray& w, double b) -> double {
        double loss = 0.0;
        for (size_t i = 0; i < X.size(); ++i) {
            double z = b;
            for (size_t j = 0; j < kNumShadowFeatures; ++j) z += w[j] * X[i][j];
            // Stable log(1 + exp(z)) - y*z
            const double max_z = z > 0.0 ? z : 0.0;
            loss += max_z + std::log(std::exp(-max_z) + std::exp(z - max_z)) - Y[i] * z;
        }
        loss *= inv_n;
        double reg = 0.0;
        for (size_t j = 0; j < kNumShadowFeatures; ++j) reg += w[j] * w[j];
        return loss + 0.5 * cfg_.l2_lambda * reg;
    };

    double prev_loss = eval_loss(weights_, bias_);

    for (size_t epoch = 0; epoch < cfg_.max_epochs; ++epoch) {
        FeatureArray look_w{};
        for (size_t j = 0; j < kNumShadowFeatures; ++j) {
            look_w[j] = weights_[j] - kMomentum * v_w[j];
        }
        const double look_b = bias_ - kMomentum * v_b;

        FeatureArray grad_w{};
        grad_w.fill(0.0);
        double grad_b = 0.0;

        for (size_t i = 0; i < X.size(); ++i) {
            double z = look_b;
            for (size_t j = 0; j < kNumShadowFeatures; ++j) {
                z += look_w[j] * X[i][j];
            }
            const double diff = sigmoid(z) - Y[i];
            grad_b += diff;
            for (size_t j = 0; j < kNumShadowFeatures; ++j) {
                grad_w[j] += diff * X[i][j];
            }
        }

        grad_b *= inv_n;
        double grad_norm_sq = grad_b * grad_b;
        for (size_t j = 0; j < kNumShadowFeatures; ++j) {
            grad_w[j] = grad_w[j] * inv_n + cfg_.l2_lambda * look_w[j];
            grad_norm_sq += grad_w[j] * grad_w[j];
        }

        FeatureArray cand_w{};
        for (size_t j = 0; j < kNumShadowFeatures; ++j) {
            v_w[j]    = kMomentum * v_w[j] + lr * grad_w[j];
            cand_w[j] = weights_[j] - v_w[j];
        }
        v_b = kMomentum * v_b + lr * grad_b;
        const double cand_b = bias_ - v_b;

        const double cand_loss = eval_loss(cand_w, cand_b);
        if (std::isfinite(cand_loss) && cand_loss <= prev_loss + 1e-9) {
            weights_  = cand_w;
            bias_     = cand_b;
            prev_loss = cand_loss;
        } else {
            // Restart momentum & shrink step size on overshoot
            v_w.fill(0.0);
            v_b = 0.0;
            lr *= 0.5;
            if (lr < 1e-6) break;
        }

        if (std::sqrt(grad_norm_sq) < cfg_.grad_tol) {
            break;
        }
    }

    // Step 3: Calibrate probability threshold strictly on training fold for FPR <= target_max_fpr
    std::vector<double> train_probs(X.size());
    for (size_t i = 0; i < X.size(); ++i) {
        double z = bias_;
        for (size_t j = 0; j < kNumShadowFeatures; ++j) {
            z += weights_[j] * X[i][j];
        }
        train_probs[i] = sigmoid(z);
    }
    threshold_ = calibrate_threshold_for_max_fpr(train_probs, Yi, cfg_.target_max_fpr);
    fitted_    = true;
    return true;
}

double LogisticRegressionModel::predict_proba(const FeatureArray& x) const noexcept {
    double z = bias_;
    if (cfg_.standardize) {
        for (size_t j = 0; j < kNumShadowFeatures; ++j) {
            z += weights_[j] * ((sanitize_finite(x[j]) - mean_[j]) * inv_std_[j]);
        }
    } else {
        for (size_t j = 0; j < kNumShadowFeatures; ++j) {
            z += weights_[j] * sanitize_finite(x[j]);
        }
    }
    return sigmoid(z);
}

bool LogisticRegressionModel::predict(const FeatureArray& x) const noexcept {
    return predict_proba(x) >= threshold_;
}

size_t LogisticRegressionModel::estimated_memory_bytes() const noexcept {
    return sizeof(*this);
}

// ---------------------------------------------------------------------------
// GbdtStumpEnsemble
// ---------------------------------------------------------------------------

double GbdtTree::predict(const FeatureArray& x) const noexcept {
    if (nodes.empty()) return 0.0;
    int32_t idx = 0;
    while (idx >= 0 && static_cast<size_t>(idx) < nodes.size()) {
        const GbdtNode& nd = nodes[static_cast<size_t>(idx)];
        if (nd.feature_idx < 0) return nd.leaf_value;
        const double v = sanitize_finite(x[static_cast<size_t>(nd.feature_idx)]);
        idx = (v <= nd.split_val) ? nd.left_child : nd.right_child;
    }
    return 0.0;
}

GbdtStumpEnsemble::GbdtStumpEnsemble(GbdtConfig cfg)
    : cfg_(cfg) {}

GbdtTree GbdtStumpEnsemble::build_tree(const std::vector<ShadowSample>& samples,
                                       const std::vector<double>&       grad,
                                       const std::vector<double>&       hess) const {
    GbdtTree tree;
    const size_t max_nodes = (1ULL << (cfg_.max_depth + 1)) - 1;
    tree.nodes.reserve(max_nodes);

    struct BuildFrame {
        int32_t             node_idx;
        size_t              depth;
        std::vector<size_t> sample_indices;
    };

    std::vector<size_t> root_indices(samples.size());
    std::iota(root_indices.begin(), root_indices.end(), 0);

    tree.nodes.push_back(GbdtNode{});
    std::vector<BuildFrame> stack;
    stack.push_back(BuildFrame{0, 0, std::move(root_indices)});

    while (!stack.empty()) {
        BuildFrame frame = std::move(stack.back());
        stack.pop_back();

        double total_g = 0.0;
        double total_h = 0.0;
        for (size_t idx : frame.sample_indices) {
            total_g += grad[idx];
            total_h += hess[idx];
        }

        const double leaf_val = -total_g / (total_h + cfg_.l2_reg);
        tree.nodes[static_cast<size_t>(frame.node_idx)].leaf_value = leaf_val;

        if (frame.depth >= cfg_.max_depth ||
            frame.sample_indices.size() < 2 * cfg_.min_samples_leaf) {
            continue;
        }

        const double parent_score = (total_g * total_g) / (total_h + cfg_.l2_reg);
        double  best_gain    = cfg_.min_split_gain;
        int32_t best_feature = -1;
        double  best_split   = 0.0;

        // Deterministic exact split search over all 32 features
        std::vector<size_t> sorted_idx = frame.sample_indices;
        for (size_t f = 0; f < kNumShadowFeatures; ++f) {
            std::sort(sorted_idx.begin(), sorted_idx.end(), [&](size_t a, size_t b) {
                const double va = sanitize_finite(samples[a].features[f]);
                const double vb = sanitize_finite(samples[b].features[f]);
                if (va != vb) return va < vb;
                return a < b;
            });

            double left_g = 0.0;
            double left_h = 0.0;
            const size_t m = sorted_idx.size();
            for (size_t k = 0; k + 1 < m; ++k) {
                const size_t cur = sorted_idx[k];
                const size_t nxt = sorted_idx[k + 1];
                left_g += grad[cur];
                left_h += hess[cur];

                const double v_cur = sanitize_finite(samples[cur].features[f]);
                const double v_nxt = sanitize_finite(samples[nxt].features[f]);
                if (v_nxt - v_cur <= 1e-12) continue;

                const size_t left_cnt  = k + 1;
                const size_t right_cnt = m - left_cnt;
                if (left_cnt < cfg_.min_samples_leaf || right_cnt < cfg_.min_samples_leaf) {
                    continue;
                }

                const double right_g = total_g - left_g;
                const double right_h = total_h - left_h;
                if (left_h < cfg_.min_child_hessian || right_h < cfg_.min_child_hessian) {
                    continue;
                }

                const double gain = 0.5 * ((left_g * left_g) / (left_h + cfg_.l2_reg) +
                                           (right_g * right_g) / (right_h + cfg_.l2_reg) -
                                           parent_score);

                if (gain > best_gain + 1e-12) {
                    best_gain    = gain;
                    best_feature = static_cast<int32_t>(f);
                    best_split   = 0.5 * (v_cur + v_nxt);
                }
            }
        }

        if (best_feature < 0) continue;

        std::vector<size_t> left_indices;
        std::vector<size_t> right_indices;
        left_indices.reserve(frame.sample_indices.size());
        right_indices.reserve(frame.sample_indices.size());
        for (size_t idx : frame.sample_indices) {
            if (sanitize_finite(samples[idx].features[static_cast<size_t>(best_feature)]) <= best_split) {
                left_indices.push_back(idx);
            } else {
                right_indices.push_back(idx);
            }
        }

        if (left_indices.empty() || right_indices.empty()) continue;

        const int32_t left_id  = static_cast<int32_t>(tree.nodes.size());
        tree.nodes.push_back(GbdtNode{});
        const int32_t right_id = static_cast<int32_t>(tree.nodes.size());
        tree.nodes.push_back(GbdtNode{});

        GbdtNode& parent   = tree.nodes[static_cast<size_t>(frame.node_idx)];
        parent.feature_idx = best_feature;
        parent.split_val   = best_split;
        parent.left_child  = left_id;
        parent.right_child = right_id;

        stack.push_back(BuildFrame{right_id, frame.depth + 1, std::move(right_indices)});
        stack.push_back(BuildFrame{left_id, frame.depth + 1, std::move(left_indices)});
    }

    return tree;
}

bool GbdtStumpEnsemble::fit(const std::vector<ShadowSample>& train_samples) {
    fitted_     = false;
    base_score_ = 0.0;
    threshold_  = 0.5;
    trees_.clear();

    std::vector<ShadowSample> valid;
    valid.reserve(train_samples.size());
    size_t n_pos = 0;
    for (const auto& s : train_samples) {
        if (s.label == 0 || s.label == 1) {
            if (s.label == 1) ++n_pos;
            valid.push_back(s);
        }
    }
    if (valid.empty()) return false;

    const double p0 = std::clamp(static_cast<double>(n_pos) / static_cast<double>(valid.size()),
                                 1e-4,
                                 1.0 - 1e-4);
    base_score_ = std::log(p0 / (1.0 - p0));

    std::vector<double> raw_scores(valid.size(), base_score_);
    std::vector<double> grad(valid.size(), 0.0);
    std::vector<double> hess(valid.size(), 0.0);

    trees_.reserve(cfg_.num_trees);
    for (size_t t = 0; t < cfg_.num_trees; ++t) {
        for (size_t i = 0; i < valid.size(); ++i) {
            const double p = sigmoid(raw_scores[i]);
            grad[i] = p - static_cast<double>(valid[i].label);
            hess[i] = std::max(p * (1.0 - p), 1e-6);
        }

        GbdtTree tree = build_tree(valid, grad, hess);
        for (size_t i = 0; i < valid.size(); ++i) {
            raw_scores[i] += cfg_.learning_rate * tree.predict(valid[i].features);
        }
        trees_.push_back(std::move(tree));
    }

    // Calibrate probability threshold strictly on training fold for FPR <= target_max_fpr
    std::vector<double> train_probs(valid.size());
    std::vector<int>    train_labels(valid.size());
    for (size_t i = 0; i < valid.size(); ++i) {
        train_probs[i]  = sigmoid(raw_scores[i]);
        train_labels[i] = valid[i].label;
    }
    threshold_ = calibrate_threshold_for_max_fpr(train_probs, train_labels, cfg_.target_max_fpr);
    fitted_    = true;
    return true;
}

double GbdtStumpEnsemble::predict_proba(const FeatureArray& x) const noexcept {
    double score = base_score_;
    for (const auto& tree : trees_) {
        score += cfg_.learning_rate * tree.predict(x);
    }
    return sigmoid(score);
}

bool GbdtStumpEnsemble::predict(const FeatureArray& x) const noexcept {
    return predict_proba(x) >= threshold_;
}

size_t GbdtStumpEnsemble::estimated_memory_bytes() const noexcept {
    size_t total = sizeof(*this) + trees_.capacity() * sizeof(GbdtTree);
    for (const auto& t : trees_) {
        total += t.nodes.capacity() * sizeof(GbdtNode);
    }
    return total;
}

// ---------------------------------------------------------------------------
// 5-Fold Stratified Cross-Validation Entry Points
// ---------------------------------------------------------------------------

TabularMetrics evaluate_cv(const ShadowDataset&            dataset,
                           const LogisticRegressionConfig& cfg,
                           size_t                          k_folds,
                           uint64_t                        seed) {
    return run_stratified_cv<LogisticRegressionModel>(dataset, cfg, k_folds, seed);
}

TabularMetrics evaluate_cv(const ShadowDataset& dataset,
                           const GbdtConfig&    cfg,
                           size_t               k_folds,
                           uint64_t             seed) {
    return run_stratified_cv<GbdtStumpEnsemble>(dataset, cfg, k_folds, seed);
}

// ---------------------------------------------------------------------------
// Decision 2A Scientific Activation Gate
// ---------------------------------------------------------------------------

SlmGateResult evaluate_slm_activation_gate(const TabularMetrics&      tabular_metrics,
                                           const SlmCandidateMetrics& slm_metrics) {
    SlmGateResult res;
    res.f1_delta = slm_metrics.f1 - tabular_metrics.f1;

    const auto check_finite = [&](double v, const char* name) {
        if (!std::isfinite(v)) {
            res.failed_checks.push_back(std::string(name) + " is non-finite");
        }
    };
    check_finite(tabular_metrics.f1, "tabular.f1");
    check_finite(slm_metrics.f1, "slm.f1");
    check_finite(slm_metrics.fpr, "slm.fpr");
    check_finite(slm_metrics.peak_ram_mib, "slm.peak_ram_mib");
    check_finite(slm_metrics.vram_mib, "slm.vram_mib");
    check_finite(slm_metrics.p95_latency_ms, "slm.p95_latency_ms");

    if (!(slm_metrics.f1 > tabular_metrics.f1)) {
        std::ostringstream oss;
        oss << "slm.f1 (" << slm_metrics.f1 << ") does not strictly beat tabular.f1 ("
            << tabular_metrics.f1 << ")";
        res.failed_checks.push_back(oss.str());
    }
    if (!(slm_metrics.fpr <= 0.02)) {
        std::ostringstream oss;
        oss << "slm.fpr (" << slm_metrics.fpr << ") exceeds 0.02 (2.0%) cap";
        res.failed_checks.push_back(oss.str());
    }
    if (!(slm_metrics.peak_ram_mib <= 430.0)) {
        std::ostringstream oss;
        oss << "slm.peak_ram_mib (" << slm_metrics.peak_ram_mib << ") exceeds 430.0 MiB budget";
        res.failed_checks.push_back(oss.str());
    }
    if (!(slm_metrics.vram_mib == 0.0)) {
        std::ostringstream oss;
        oss << "slm.vram_mib (" << slm_metrics.vram_mib << ") must be strictly 0.0 (CPU-only)";
        res.failed_checks.push_back(oss.str());
    }
    if (!(slm_metrics.p95_latency_ms <= 150.0)) {
        std::ostringstream oss;
        oss << "slm.p95_latency_ms (" << slm_metrics.p95_latency_ms << ") exceeds 150.0 ms SLA";
        res.failed_checks.push_back(oss.str());
    }

    if (res.failed_checks.empty()) {
        res.decision = SlmGateDecision::EnableSlm;
        std::ostringstream oss;
        oss << "Decision 2A PASS: enabling CPU SLM (f1=" << slm_metrics.f1
            << " > tabular=" << tabular_metrics.f1 << ", fpr=" << slm_metrics.fpr
            << ", ram=" << slm_metrics.peak_ram_mib << " MiB, vram=0, p95="
            << slm_metrics.p95_latency_ms << " ms)";
        res.reason = oss.str();
    } else {
        res.decision = SlmGateDecision::StayOnTabularBaseline;
        std::ostringstream oss;
        oss << "Decision 2A BLOCKED (staying on deterministic L1-L7 + Tabular Baseline <0.05 ms, <1 MiB RAM): ";
        for (size_t i = 0; i < res.failed_checks.size(); ++i) {
            if (i > 0) oss << "; ";
            oss << res.failed_checks[i];
        }
        res.reason = oss.str();
    }
    return res;
}

} // namespace wh::watchdog
