#pragma once
// Pure C++20 deterministic context/cache/burn telemetry engine for warp-harness.
// Includes AgentCenter-inspired weighted burn economics, 30-minute rolling spend window,
// handoff payback calculation, C23 deterministic tool loop detector, and verdict ladder.
// Zero LLM, zero POSIX TTY / UI dependencies, thread-safe via std::mutex.

#include "types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace wh {

struct BurnSample {
    int64_t  timestamp_ms = 0;
    uint64_t tokens       = 0;
};

// Minute-bucketed 30-minute rolling spend window (bounded to <= 31 buckets).
// An entry at minute T is included for now_min in [T, T + 29] and expires at minute T + 30.
class SpendWindow30m {
public:
    static constexpr int64_t kWindowMin  = 30;
    static constexpr size_t  kMaxBuckets = 31;

    static int64_t ms_to_minute(int64_t ts_ms) {
        return (ts_ms >= 0) ? (ts_ms / 60000LL) : ((ts_ms - 59999LL) / 60000LL);
    }

    void add_minute(int64_t minute, double amount);
    void add_ms(int64_t ts_ms, double amount) { add_minute(ms_to_minute(ts_ms), amount); }
    void prune_to(int64_t now_min);
    double total_at_minute(int64_t now_min) const;
    double total_at_ms(int64_t now_ms) const { return total_at_minute(ms_to_minute(now_ms)); }

    size_t bucket_count() const { return buckets_.size(); }
    const std::deque<std::pair<int64_t, double>>& buckets() const { return buckets_; }
    void clear() { buckets_.clear(); }

private:
    std::deque<std::pair<int64_t, double>> buckets_;
};

class CockpitEngine {
public:
    static constexpr int64_t kBurnWindowMs      = 180000; // 3 minutes
    static constexpr size_t  kSparklineBuckets  = 12;     // 12 x 15s = 180s
    static constexpr int64_t kSparklineBucketMs = kBurnWindowMs / static_cast<int64_t>(kSparklineBuckets);

    // AgentCenter-exact cost weights, handoff economics & loop detector constants
    static constexpr double   kWeightWrite      = 1.25;
    static constexpr double   kWeightRead       = 0.1;
    static constexpr double   kWeightOut        = 5.0;
    static constexpr uint32_t kHandoffOutTokens = 2000;
    static constexpr uint32_t kLoopRepeats      = 3;
    static constexpr size_t   kLoopWindow       = 16;
    static constexpr int64_t  kSpendWindowMin   = 30;

    using ClockFn = std::function<int64_t()>;

    explicit CockpitEngine(uint32_t hard_limit = 65536, uint32_t effective_limit = 32768);
    explicit CockpitEngine(const HarnessConfig& cfg);

    static Zone compute_zone(float effective_ctx_pct) {
        if (effective_ctx_pct >= 90.0f) return Zone::Red;
        if (effective_ctx_pct >= 75.0f) return Zone::Orange;
        if (effective_ctx_pct >= 60.0f) return Zone::Yellow;
        return Zone::Green;
    }

    static double weighted_tokens(uint64_t inp,
                                  uint64_t cache_write,
                                  uint64_t cache_read,
                                  uint64_t out) {
        return (static_cast<double>(inp) +
                static_cast<double>(cache_write) * kWeightWrite +
                static_cast<double>(out) * kWeightOut) +
               static_cast<double>(cache_read) * kWeightRead;
    }

    // Payback economics for cache-aware batch Microcompact N0:
    //   Net savings = S * w_read * E[T] - R * (w_write - w_read)
    // where S = saved tokens per future turn, R = suffix tokens whose prompt/KV cache is busted.
    static double microcompact_net_savings_weighted(uint64_t saved_tokens,
                                                    uint64_t suffix_tokens,
                                                    double expected_remaining_turns = 4.0) {
        const double bust_penalty = static_cast<double>(suffix_tokens) * (kWeightWrite - kWeightRead);
        if (saved_tokens == 0 || expected_remaining_turns <= 0.0) {
            return -bust_penalty;
        }
        const double future_savings =
            static_cast<double>(saved_tokens) * kWeightRead * expected_remaining_turns;
        return future_savings - bust_penalty;
    }

    static bool microcompact_payback_positive(uint64_t saved_tokens,
                                              uint64_t suffix_tokens,
                                              double expected_remaining_turns = 4.0) {
        return microcompact_net_savings_weighted(saved_tokens, suffix_tokens, expected_remaining_turns) > 0.0;
    }

    // Real USD cost estimator for PayPerTokenApi sessions (uncached input, cached input, output).
    static double estimate_turn_cost_usd(const std::string& model_name,
                                         uint32_t prompt_tokens,
                                         uint32_t cached_tokens,
                                         uint32_t completion_tokens,
                                         double override_in_per_m = 0.0,
                                         double override_out_per_m = 0.0,
                                         bool catalog_only = false);

    static std::string format_usd_cost(double usd);

    static CockpitVerdict compute_verdict(float effective_ctx_pct,
                                          float reread_share_pct,
                                          uint32_t loop_max_streak,
                                          uint32_t loop_repeated_max);

    void set_clock(ClockFn fn);
    void set_limits(uint32_t hard_limit, uint32_t effective_limit);
    void set_hicache_thresholds(float compact_pct, float handoff_pct);
    void set_ctx_base(uint32_t base_tokens);
    uint32_t ctx_base() const;

    void update_from_warpgrid_status(const std::string& status_json);
    void record_turn_usage(const UsageStats& u, int64_t now_ms = 0, uint32_t cache_write_tokens = 0);
    void record_context_tokens(uint32_t used_tokens);
    void record_tool_call(const std::string& tool_name, const std::string& normalized_args);
    void reset_loop_window();
    void update_machine_health(const MachineHealth& mh);
    void set_collie_status(bool listening, bool phone_active, const std::string& sock_path = "");
    void set_profile_info(const std::string& id,
                          const std::string& label,
                          BillingMode billing = BillingMode::LocalFree,
                          const std::string& account_hint = "",
                          const std::string& provider_kind_label = "",
                          const std::string& model_name = "");
    void set_billing_mode(BillingMode billing);
    void set_model_pricing(double in_per_m, double out_per_m);
    void set_handoff_age(double age_min, bool due);
    void set_platform_name(const std::string& name);
    size_t spend_30m_bucket_count() const;

    void record_prefix_state(uint32_t frozen_toks,
                             uint32_t frozen_blocks,
                             uint32_t mutations,
                             int32_t last_mut_blk,
                             const std::string& reason);

    void record_pruned(uint32_t count);
    void record_compaction_savings(uint64_t tokens_saved);
    void record_handoff(bool due_to_hicache = false);
    void set_mcp_ok(uint32_t n);
    bool should_hicache_compact(float hicache_compact_pct = -1.0f) const;
    bool should_auto_handoff(float threshold_pct = 75.0f, float hicache_threshold_pct = -1.0f) const;
    CockpitSnapshot snapshot(int64_t now_ms = 0) const;

private:
    mutable std::mutex                   mu_;
    CockpitSnapshot                      snap_;
    std::deque<BurnSample>               burn_samples_;
    SpendWindow30m                       spend_30m_;
    std::deque<std::array<uint8_t, 32>>  loop_window_;
    double                               weighted_burn_accum_ = 0.0;
    uint32_t                             ctx_base_            = 4000;
    bool                                 custom_ctx_base_     = false;
    float                                hicache_compact_pct_ = 70.0f;
    float                                hicache_handoff_pct_ = 80.0f;
    ClockFn                              clock_fn_;
    int64_t                              last_sample_ms_      = 0;

    static uint32_t default_ctx_base(uint32_t effective_limit);
    static int64_t default_now_ms();
    int64_t current_now_ms_locked() const;
    void reset_loop_window_locked();
    void recompute_payback_locked();
    void recompute_verdict_locked();
    void recompute_context_pct_locked();
};

} // namespace wh
