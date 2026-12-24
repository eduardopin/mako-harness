#include "harness/cockpit.hpp"

#include "harness/json.hpp"
#include "harness/model_catalog.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace wh {

namespace {

std::string to_lower_copy(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Default paid API pricing ($ per 1M input / output tokens) by model family/name.
std::pair<double, double> default_api_pricing_per_m(const std::string& model_name, bool catalog_only = false) {
    const std::string m = to_lower_copy(model_name);
    if (m.find("opus") != std::string::npos)          return {15.00, 75.00};
    if (m.find("sonnet") != std::string::npos)        return {3.00, 15.00};
    if (m.find("haiku") != std::string::npos)         return {0.80, 4.00};
    if (m.find("gpt-5") != std::string::npos)         return {2.50, 10.00};
    if (m.find("gpt-4.1-mini") != std::string::npos)  return {0.40, 1.60};
    if (m.find("gpt-4.1") != std::string::npos)       return {2.00, 8.00};
    if (m.find("gpt-4o-mini") != std::string::npos)   return {0.15, 0.60};
    if (m.find("gpt-4o") != std::string::npos)        return {2.50, 10.00};
    if (m.find("gemini-2.5-pro") != std::string::npos)   return {1.25, 10.00};
    if (m.find("gemini-2.5-flash") != std::string::npos) return {0.15, 0.60};
    if (m.find("gemini") != std::string::npos)        return {1.25, 5.00};
    if (m.find("deepseek-r1") != std::string::npos)   return {0.55, 2.19};
    if (m.find("deepseek") != std::string::npos)      return {0.27, 1.10};
    if (m.find("qwen") != std::string::npos)          return {0.30, 1.20};
    if (catalog_only) return {0.0, 0.0};
    return {1.00, 4.00};
}

} // namespace

void SpendWindow30m::add_minute(int64_t minute, double amount) {
    if (amount <= 0.0 || !std::isfinite(amount)) return;

    if (buckets_.empty()) {
        buckets_.emplace_back(minute, amount);
        return;
    }

    if (minute == buckets_.back().first) {
        buckets_.back().second += amount;
    } else if (minute > buckets_.back().first) {
        buckets_.emplace_back(minute, amount);
    } else {
        if (minute <= buckets_.back().first - kWindowMin) {
            return;
        }
        auto it = std::lower_bound(
            buckets_.begin(), buckets_.end(), minute,
            [](const std::pair<int64_t, double>& b, int64_t m) { return b.first < m; });
        if (it != buckets_.end() && it->first == minute) {
            it->second += amount;
        } else {
            buckets_.emplace(it, minute, amount);
        }
    }

    prune_to(buckets_.back().first);
}

void SpendWindow30m::prune_to(int64_t now_min) {
    const int64_t cutoff = now_min - kWindowMin;
    while (!buckets_.empty() && buckets_.front().first <= cutoff) {
        buckets_.pop_front();
    }
    while (buckets_.size() > kMaxBuckets) {
        buckets_.pop_front();
    }
}

double SpendWindow30m::total_at_minute(int64_t now_min) const {
    const int64_t cutoff = now_min - kWindowMin;
    double sum = 0.0;
    for (const auto& b : buckets_) {
        if (b.first > cutoff && b.first <= now_min) {
            sum += b.second;
        }
    }
    return sum;
}

CockpitEngine::CockpitEngine(uint32_t hard_limit, uint32_t effective_limit) {
    snap_.ctx_hard_limit      = std::max<uint32_t>(1, hard_limit);
    snap_.ctx_effective_limit = std::max<uint32_t>(1, std::min(effective_limit, snap_.ctx_hard_limit));
    ctx_base_                 = default_ctx_base(snap_.ctx_effective_limit);
    snap_.burn_sparkline.assign(kSparklineBuckets, 0.0f);
    recompute_context_pct_locked();
}

CockpitEngine::CockpitEngine(const HarnessConfig& cfg)
    : CockpitEngine(cfg.ctx_hard_limit, cfg.ctx_effective_limit) {
    snap_.model_name     = cfg.model_name;
    hicache_compact_pct_ = std::clamp(cfg.hicache_compact_pct, 30.0f, 95.0f);
    hicache_handoff_pct_ = std::clamp(cfg.hicache_handoff_pct, hicache_compact_pct_ + 2.0f, 96.0f);
}

CockpitVerdict CockpitEngine::compute_verdict(float effective_ctx_pct,
                                              float reread_share_pct,
                                              uint32_t loop_max_streak,
                                              uint32_t loop_repeated_max) {
    if (loop_max_streak >= kLoopRepeats || loop_repeated_max >= kLoopRepeats) {
        return CockpitVerdict::Loop;
    }
    if (effective_ctx_pct >= 75.0f ||
        (reread_share_pct >= 60.0f && effective_ctx_pct >= 55.0f)) {
        return CockpitVerdict::Handoff;
    }
    if (effective_ctx_pct >= 50.0f) {
        return CockpitVerdict::Compactar;
    }
    return CockpitVerdict::Ok;
}

double CockpitEngine::estimate_turn_cost_usd(const std::string& model_name,
                                             uint32_t prompt_tokens,
                                             uint32_t cached_tokens,
                                             uint32_t completion_tokens,
                                             double override_in_per_m,
                                             double override_out_per_m,
                                             bool catalog_only) {
    const ModelSpec spec = lookup_model_spec(model_name);
    const auto [def_in, def_out] = default_api_pricing_per_m(model_name, catalog_only);
    const double in_m  = (override_in_per_m > 0.0) ? override_in_per_m : def_in;
    const double out_m = (override_out_per_m > 0.0) ? override_out_per_m : def_out;

    const uint32_t cached   = std::min(cached_tokens, prompt_tokens);
    const uint32_t uncached = prompt_tokens - cached;
    const double cache_mult = std::clamp(static_cast<double>(spec.cache_read_multiplier), 0.05, 1.0);
    const double cost =
        (static_cast<double>(uncached) * in_m +
         static_cast<double>(cached) * in_m * cache_mult +
         static_cast<double>(completion_tokens) * out_m) / 1000000.0;
    return std::max(0.0, cost);
}

std::string CockpitEngine::format_usd_cost(double usd) {
    char buf[32];
    if (usd < 0.0 || !std::isfinite(usd)) usd = 0.0;
    if (usd == 0.0) {
        return "$0.00";
    } else if (usd < 0.01) {
        std::snprintf(buf, sizeof(buf), "$%.4f", usd);
    } else if (usd < 10.0) {
        std::snprintf(buf, sizeof(buf), "$%.3f", usd);
    } else {
        std::snprintf(buf, sizeof(buf), "$%.2f", usd);
    }
    return buf;
}

void CockpitEngine::set_clock(ClockFn fn) {
    std::lock_guard<std::mutex> lk(mu_);
    clock_fn_ = std::move(fn);
}

void CockpitEngine::set_limits(uint32_t hard_limit, uint32_t effective_limit) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_.ctx_hard_limit      = std::max<uint32_t>(1, hard_limit);
    snap_.ctx_effective_limit = std::max<uint32_t>(1, std::min(effective_limit, snap_.ctx_hard_limit));
    if (!custom_ctx_base_) {
        ctx_base_ = default_ctx_base(snap_.ctx_effective_limit);
    }
    recompute_context_pct_locked();
}

void CockpitEngine::set_hicache_thresholds(float compact_pct, float handoff_pct) {
    std::lock_guard<std::mutex> lk(mu_);
    hicache_compact_pct_ = std::clamp(compact_pct, 30.0f, 95.0f);
    hicache_handoff_pct_ = std::clamp(handoff_pct, hicache_compact_pct_ + 2.0f, 96.0f);
}

void CockpitEngine::set_ctx_base(uint32_t base_tokens) {
    std::lock_guard<std::mutex> lk(mu_);
    ctx_base_        = base_tokens;
    custom_ctx_base_ = true;
    recompute_payback_locked();
}

uint32_t CockpitEngine::ctx_base() const {
    std::lock_guard<std::mutex> lk(mu_);
    return ctx_base_;
}

void CockpitEngine::update_from_warpgrid_status(const std::string& status_json) {
    Json root;
    const bool ok = Json::try_parse(status_json, root) && root.is_object();

    std::lock_guard<std::mutex> lk(mu_);
    if (!ok) {
        snap_.warpgrid_connected = false;
        return;
    }

    snap_.warpgrid_connected = true;

    if (root.has("backend") && root.get("backend").is_string()) {
        snap_.backend_name = root.get("backend").as_str();
    }
    if (root.has("model") && root.get("model").is_string()) {
        snap_.model_name = root.get("model").as_str();
    }
    if (root.has("ssd_cache_enabled") && root.get("ssd_cache_enabled").is_bool()) {
        snap_.ssd_cache_enabled = root.get("ssd_cache_enabled").as_bool();
    }
    if (root.has("ssd_cache") && root.get("ssd_cache").is_object()) {
        const Json& sc = root.get("ssd_cache");
        if (sc.has("enabled") && sc.get("enabled").is_bool()) {
            snap_.ssd_cache_enabled = sc.get("enabled").as_bool();
        }
    }

    if (root.has("max_slots") && root.get("max_slots").is_number()) {
        int64_t ms = root.get("max_slots").as_int(1);
        snap_.hicache_max_slots = static_cast<uint32_t>(std::max<int64_t>(1, ms));
    }

    uint32_t srv_max_seq = 0;
    if (root.has("max_seq_len") && root.get("max_seq_len").is_number()) {
        int64_t msl = root.get("max_seq_len").as_int(0);
        if (msl > 0) srv_max_seq = static_cast<uint32_t>(msl);
    }

    bool rp_low_mem = false;
    bool rp_uma = false;
    if (root.has("runtime_profile") && root.get("runtime_profile").is_object()) {
        const Json& rp = root.get("runtime_profile");
        if (rp.has("kv_format") && rp.get("kv_format").is_string()) {
            snap_.hicache_kv_format = rp.get("kv_format").as_str();
        }
        if (rp.has("kv_compression_ratio") && rp.get("kv_compression_ratio").is_number()) {
            snap_.hicache_kv_compression = static_cast<float>(std::max(0.0, rp.get("kv_compression_ratio").as_num(0.0)));
        }
        if (rp.has("kv_bytes_per_token") && rp.get("kv_bytes_per_token").is_number()) {
            snap_.hicache_kv_bytes_per_token = static_cast<uint32_t>(std::max<int64_t>(0, rp.get("kv_bytes_per_token").as_int(0)));
        }
        if (rp.has("kv_total_mib") && rp.get("kv_total_mib").is_number()) {
            snap_.hicache_kv_total_mib = static_cast<uint32_t>(std::max<int64_t>(0, rp.get("kv_total_mib").as_int(0)));
        }
        if (rp.has("prefix_snapshots") && rp.get("prefix_snapshots").is_number()) {
            snap_.hicache_prefix_snapshots = static_cast<uint32_t>(std::max<int64_t>(0, rp.get("prefix_snapshots").as_int(0)));
        }
        if (rp.has("ssd_cache_enabled") && rp.get("ssd_cache_enabled").is_bool()) {
            snap_.ssd_cache_enabled = rp.get("ssd_cache_enabled").as_bool();
        }
        if (rp.has("low_mem") && rp.get("low_mem").is_bool()) {
            rp_low_mem = rp.get("low_mem").as_bool();
        }
        if (rp.has("unified_memory") && rp.get("unified_memory").is_bool()) {
            rp_uma = rp.get("unified_memory").as_bool();
        }
    }

    bool got_kv_util = false;
    if (root.has("kv_cache") && root.get("kv_cache").is_object()) {
        const Json& kv = root.get("kv_cache");
        if (kv.has("blocks_used") && kv.get("blocks_used").is_number()) {
            int64_t v = kv.get("blocks_used").as_int(0);
            snap_.kv_blocks_used = v > 0 ? static_cast<uint32_t>(v) : 0u;
        }
        if (kv.has("blocks_total") && kv.get("blocks_total").is_number()) {
            int64_t v = kv.get("blocks_total").as_int(0);
            snap_.kv_blocks_total = v > 0 ? static_cast<uint32_t>(v) : 0u;
        }
        if (kv.has("utilization_pct") && kv.get("utilization_pct").is_number()) {
            snap_.hicache_usage_pct = static_cast<float>(std::clamp(kv.get("utilization_pct").as_num(0.0), 0.0, 100.0));
            got_kv_util = true;
        }
        if (kv.has("ssd_cache_enabled") && kv.get("ssd_cache_enabled").is_bool()) {
            snap_.ssd_cache_enabled = kv.get("ssd_cache_enabled").as_bool();
        }
    }

    if (snap_.kv_blocks_total > 0) {
        const uint32_t bsz = (snap_.hicache_block_size > 0) ? snap_.hicache_block_size : 64u;
        const uint32_t slots = std::max<uint32_t>(1u, snap_.hicache_max_slots);
        snap_.hicache_token_capacity    = snap_.kv_blocks_total * bsz;
        snap_.hicache_slot_token_budget = (snap_.kv_blocks_total / slots) * bsz;
        snap_.hicache_tokens_used       = snap_.kv_blocks_used * bsz;
        if (!got_kv_util) {
            snap_.hicache_usage_pct = std::clamp(
                100.0f * static_cast<float>(snap_.kv_blocks_used) / static_cast<float>(snap_.kv_blocks_total),
                0.0f, 100.0f);
        }
        snap_.kv_usage_pct = snap_.hicache_usage_pct;
        snap_.hicache_safe_token_limit = static_cast<uint32_t>(
            std::floor(static_cast<double>(snap_.hicache_slot_token_budget) *
                       (static_cast<double>(hicache_handoff_pct_) / 100.0)));

        if (snap_.ssd_cache_enabled) {
            snap_.hicache_tier = "T3-NVMe";
        } else if (rp_uma) {
            snap_.hicache_tier = "T1-UMA";
        } else if (rp_low_mem && (snap_.hicache_token_capacity > srv_max_seq || snap_.hicache_kv_total_mib >= 256u)) {
            snap_.hicache_tier = "T2-RAM";
        } else {
            snap_.hicache_tier = "T1-VRAM";
        }

        if (snap_.hicache_usage_pct >= hicache_handoff_pct_ ||
            (snap_.hicache_safe_token_limit > 0 && snap_.ctx_used_tokens >= snap_.hicache_safe_token_limit)) {
            snap_.hicache_pressure = 2;
        } else if (snap_.hicache_usage_pct >= hicache_compact_pct_) {
            snap_.hicache_pressure = 1;
        } else {
            snap_.hicache_pressure = 0;
        }

        // Guardrail: tighten ctx_effective_limit when WarpGrid HiCache slot budget is smaller than
        // configured effective context so EFF bar and auto-handoff NEVER let context overflow HiCache!
        if (snap_.hicache_safe_token_limit >= 2048u && snap_.hicache_safe_token_limit < snap_.ctx_effective_limit) {
            snap_.ctx_effective_limit = snap_.hicache_safe_token_limit;
            recompute_context_pct_locked();
        } else {
            recompute_verdict_locked();
        }
    }

    if (root.has("latency") && root.get("latency").is_object()) {
        const Json& lat = root.get("latency");
        double dec = 0.0;
        if (lat.has("decode_tok_per_sec") && lat.get("decode_tok_per_sec").is_number()) {
            dec = lat.get("decode_tok_per_sec").as_num(0.0);
        } else if (lat.has("decode_tok_s") && lat.get("decode_tok_s").is_number()) {
            dec = lat.get("decode_tok_s").as_num(0.0);
        }
        if (dec <= 0.0 && lat.has("live_tok_per_sec") && lat.get("live_tok_per_sec").is_number()) {
            dec = lat.get("live_tok_per_sec").as_num(0.0);
        }
        if (dec >= 0.0) snap_.decode_tok_s = static_cast<float>(dec);

        if (lat.has("prefill_tok_per_sec") && lat.get("prefill_tok_per_sec").is_number()) {
            double pf = lat.get("prefill_tok_per_sec").as_num(0.0);
            if (pf >= 0.0) snap_.prefill_tok_s = static_cast<float>(pf);
        } else if (lat.has("prefill_tok_s") && lat.get("prefill_tok_s").is_number()) {
            double pf = lat.get("prefill_tok_s").as_num(0.0);
            if (pf >= 0.0) snap_.prefill_tok_s = static_cast<float>(pf);
        }
    }

    if (root.has("slots") && root.get("slots").is_array()) {
        const auto& slots = root.get("slots").as_arr();
        if (!slots.empty()) {
            const Json* chosen = &slots[0];
            for (const auto& sl : slots) {
                if (sl.is_object() && sl.has("active") && sl.get("active").as_bool(false)) {
                    chosen = &sl;
                    break;
                }
            }
            if (chosen->is_object() && chosen->has("slot_id") && chosen->get("slot_id").is_number()) {
                snap_.active_slot_id = static_cast<int32_t>(chosen->get("slot_id").as_int(0));
            }
        }
    }
}

void CockpitEngine::record_turn_usage(const UsageStats& u, int64_t now_ms, uint32_t cache_write_tokens) {
    std::lock_guard<std::mutex> lk(mu_);
    int64_t ts = (now_ms > 0) ? now_ms : current_now_ms_locked();

    // An estimate never claims a cache hit, whatever the caller filled in.
    const bool measured = u.measured && (u.prompt_tokens > 0 || u.completion_tokens > 0);
    const uint32_t cached = measured ? std::min(u.cached_tokens, u.prompt_tokens) : 0u;
    snap_.usage_measured  = snap_.usage_measured || measured;
    const uint32_t reread = u.prompt_tokens - cached;

    snap_.total_input_tokens  += static_cast<uint64_t>(u.prompt_tokens);
    snap_.total_cached_tokens += static_cast<uint64_t>(cached);
    snap_.total_reread_tokens += static_cast<uint64_t>(reread);
    snap_.total_output_tokens += static_cast<uint64_t>(u.completion_tokens);

    const uint64_t denom = snap_.total_cached_tokens + snap_.total_reread_tokens;
    if (denom > 0) {
        snap_.cache_hit_pct = static_cast<float>(
            100.0 * static_cast<double>(snap_.total_cached_tokens) / static_cast<double>(denom));
    } else {
        snap_.cache_hit_pct = 0.0f;
    }

    if (u.decode_tok_s > 0.0f)  snap_.decode_tok_s  = u.decode_tok_s;
    if (u.prefill_tok_s > 0.0f) snap_.prefill_tok_s = u.prefill_tok_s;

    const double turn_weighted = weighted_tokens(
        static_cast<uint64_t>(reread),
        static_cast<uint64_t>(cache_write_tokens),
        static_cast<uint64_t>(cached),
        static_cast<uint64_t>(u.completion_tokens));
    weighted_burn_accum_ += turn_weighted;
    snap_.weighted_burn   = static_cast<uint64_t>(std::llround(weighted_burn_accum_));

    if (weighted_burn_accum_ > 0.0) {
        const double reread_share =
            100.0 * (kWeightRead * static_cast<double>(snap_.total_cached_tokens)) / weighted_burn_accum_;
        snap_.reread_share_pct = static_cast<float>(std::clamp(reread_share, 0.0, 100.0));
    } else {
        snap_.reread_share_pct = 0.0f;
    }

    spend_30m_.add_ms(ts, turn_weighted);

    const uint64_t burn_tokens = static_cast<uint64_t>(reread) + static_cast<uint64_t>(u.completion_tokens);
    burn_samples_.push_back(BurnSample{ts, burn_tokens});
    if (ts > last_sample_ms_) last_sample_ms_ = ts;

    const int64_t cutoff = last_sample_ms_ - kBurnWindowMs;
    while (!burn_samples_.empty() && burn_samples_.front().timestamp_ms <= cutoff) {
        burn_samples_.pop_front();
    }

    snap_.spend_30m_weighted = static_cast<uint64_t>(std::llround(spend_30m_.total_at_ms(last_sample_ms_)));

    // Real USD spend & expressive token/cost savings tracking (Frontier Cloud + Local HiCache)
    const ModelSpec mspec = lookup_model_spec(snap_.model_name);
    const double cache_mult = std::clamp(static_cast<double>(mspec.cache_read_multiplier), 0.05, 1.0);
    if (cached > 0) {
        const uint64_t eff_saved = static_cast<uint64_t>(
            std::llround(static_cast<double>(cached) * (1.0 - cache_mult)));
        snap_.tokens_saved_cache += eff_saved;
        const auto [def_in, def_out] = default_api_pricing_per_m(snap_.model_name);
        (void)def_out;
        const double in_m = (snap_.input_price_per_m > 0.0) ? snap_.input_price_per_m : def_in;
        snap_.usd_saved_total += (static_cast<double>(eff_saved) * in_m) / 1000000.0;
    }

    if (static_cast<BillingMode>(snap_.billing_mode) == BillingMode::PayPerTokenApi) {
        const double turn_usd = estimate_turn_cost_usd(
            snap_.model_name, u.prompt_tokens, cached, u.completion_tokens,
            snap_.input_price_per_m, snap_.output_price_per_m);
        snap_.last_turn_cost_usd = turn_usd;
        snap_.session_cost_usd  += turn_usd;
    } else {
        snap_.last_turn_cost_usd = 0.0;
    }
    recompute_verdict_locked();
}

void CockpitEngine::record_context_tokens(uint32_t used_tokens) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_.ctx_used_tokens = used_tokens;
    recompute_context_pct_locked();
}

void CockpitEngine::record_tool_call(const std::string& tool_name, const std::string& normalized_args) {
    Sha256 hasher;
    hasher.update(tool_name.data(), tool_name.size());
    const char sep = '\0';
    hasher.update(&sep, 1);
    hasher.update(normalized_args.data(), normalized_args.size());
    const std::array<uint8_t, 32> digest = hasher.finalize();

    std::lock_guard<std::mutex> lk(mu_);
    loop_window_.push_back(digest);
    while (loop_window_.size() > kLoopWindow) {
        loop_window_.pop_front();
    }

    uint32_t max_streak = 0;
    uint32_t cur_streak = 0;
    for (size_t i = 0; i < loop_window_.size(); ++i) {
        if (i > 0 && loop_window_[i] == loop_window_[i - 1]) {
            ++cur_streak;
        } else {
            cur_streak = 1;
        }
        if (cur_streak > max_streak) max_streak = cur_streak;
    }

    uint32_t max_freq = 0;
    for (size_t i = 0; i < loop_window_.size(); ++i) {
        uint32_t freq = 0;
        for (size_t j = 0; j < loop_window_.size(); ++j) {
            if (loop_window_[i] == loop_window_[j]) ++freq;
        }
        if (freq > max_freq) max_freq = freq;
    }

    snap_.loop_max_streak   = max_streak;
    snap_.loop_repeated_max = max_freq;
    recompute_verdict_locked();
}

void CockpitEngine::reset_loop_window() {
    std::lock_guard<std::mutex> lk(mu_);
    reset_loop_window_locked();
}

void CockpitEngine::update_machine_health(const MachineHealth& mh) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_.machine = mh;
}

void CockpitEngine::set_collie_status(bool listening, bool phone_active, const std::string& sock_path) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_.collie_listening    = listening;
    snap_.collie_phone_active = phone_active;
    snap_.collie_socket_path  = sock_path;
}

void CockpitEngine::set_profile_info(const std::string& id,
                                     const std::string& label,
                                     BillingMode billing,
                                     const std::string& account_hint,
                                     const std::string& provider_kind_label,
                                     const std::string& model_name) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_.active_profile_id    = id;
    snap_.active_profile_label = label;
    snap_.billing_mode         = static_cast<uint8_t>(billing);
    snap_.active_account_hint  = account_hint;
    snap_.provider_kind_label  = provider_kind_label;
    if (!model_name.empty()) {
        snap_.model_name = model_name;
    }
    if (billing == BillingMode::PayPerTokenApi &&
        snap_.input_price_per_m <= 0.0 && snap_.output_price_per_m <= 0.0 &&
        !snap_.model_name.empty()) {
        const auto [def_in, def_out] = default_api_pricing_per_m(snap_.model_name);
        snap_.input_price_per_m  = def_in;
        snap_.output_price_per_m = def_out;
    }
}

void CockpitEngine::set_billing_mode(BillingMode billing) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_.billing_mode = static_cast<uint8_t>(billing);
}

void CockpitEngine::set_model_pricing(double in_per_m, double out_per_m) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_.input_price_per_m  = std::max(0.0, in_per_m);
    snap_.output_price_per_m = std::max(0.0, out_per_m);
}

void CockpitEngine::set_handoff_age(double age_min, bool due) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_.handoff_age_min = age_min;
    snap_.handoff_due     = due;
}

void CockpitEngine::set_platform_name(const std::string& name) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_.platform_name = name;
}

size_t CockpitEngine::spend_30m_bucket_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return spend_30m_.bucket_count();
}

void CockpitEngine::record_prefix_state(uint32_t frozen_toks,
                                        uint32_t frozen_blocks,
                                        uint32_t mutations,
                                        int32_t last_mut_blk,
                                        const std::string& reason) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_.frozen_prefix_tokens = frozen_toks;
    snap_.frozen_prefix_blocks = frozen_blocks;
    snap_.prefix_mutations     = mutations;
    snap_.last_mutation_block  = last_mut_blk;
    snap_.last_mutation_reason = reason;
}

void CockpitEngine::record_pruned(uint32_t count) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_.artifacts_pruned += count;
}

void CockpitEngine::record_compaction_savings(uint64_t tokens_saved) {
    if (tokens_saved == 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    snap_.tokens_saved_compaction += tokens_saved;
    const auto [def_in, def_out] = default_api_pricing_per_m(snap_.model_name);
    (void)def_out;
    const double in_m = (snap_.input_price_per_m > 0.0) ? snap_.input_price_per_m : def_in;
    snap_.usd_saved_total += (static_cast<double>(tokens_saved) * in_m) / 1000000.0;
}

void CockpitEngine::record_handoff(bool due_to_hicache) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_.handoff_count += 1;
    if (due_to_hicache) {
        snap_.hicache_handoffs += 1;
    }
    reset_loop_window_locked();
}

void CockpitEngine::set_mcp_ok(uint32_t n) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_.mcp_servers_ok = n;
}

bool CockpitEngine::should_hicache_compact(float hicache_compact_pct) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!snap_.warpgrid_connected || snap_.kv_blocks_total == 0) return false;
    const float thr = (hicache_compact_pct > 0.0f) ? hicache_compact_pct : hicache_compact_pct_;
    if (snap_.hicache_usage_pct >= thr) return true;
    if (snap_.hicache_slot_token_budget > 0) {
        const uint32_t compact_toks = static_cast<uint32_t>(
            std::floor(static_cast<double>(snap_.hicache_slot_token_budget) * (static_cast<double>(thr) / 100.0)));
        if (compact_toks > 0 && snap_.ctx_used_tokens >= compact_toks) return true;
    }
    return false;
}

bool CockpitEngine::should_auto_handoff(float threshold_pct, float hicache_threshold_pct) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (snap_.effective_ctx_pct >= threshold_pct) return true;
    if (snap_.warpgrid_connected && snap_.kv_blocks_total > 0) {
        const float hthr = (hicache_threshold_pct > 0.0f) ? hicache_threshold_pct : hicache_handoff_pct_;
        if (snap_.hicache_usage_pct >= hthr) return true;
        if (snap_.hicache_safe_token_limit > 0 && snap_.ctx_used_tokens >= snap_.hicache_safe_token_limit) {
            return true;
        }
    }
    return false;
}

CockpitSnapshot CockpitEngine::snapshot(int64_t now_ms) const {
    std::lock_guard<std::mutex> lk(mu_);
    CockpitSnapshot out = snap_;

    int64_t ref_ms = now_ms;
    if (ref_ms <= 0) {
        if (clock_fn_) {
            ref_ms = clock_fn_();
        } else if (last_sample_ms_ > 0 && last_sample_ms_ < 1000000000000LL) {
            ref_ms = last_sample_ms_;
        } else {
            ref_ms = default_now_ms();
        }
    }

    out.burn_sparkline.assign(kSparklineBuckets, 0.0f);
    uint64_t window_tokens = 0;

    for (const auto& s : burn_samples_) {
        const int64_t age = ref_ms - s.timestamp_ms;
        if (age < 0 || age >= kBurnWindowMs) continue;
        window_tokens += s.tokens;
        size_t rev_idx = static_cast<size_t>(age / kSparklineBucketMs);
        if (rev_idx >= kSparklineBuckets) rev_idx = kSparklineBuckets - 1;
        const size_t bucket = (kSparklineBuckets - 1) - rev_idx;
        out.burn_sparkline[bucket] += static_cast<float>(s.tokens);
    }

    constexpr double kWindowMinutes = static_cast<double>(kBurnWindowMs) / 60000.0;
    out.burn_tok_per_min = static_cast<float>(static_cast<double>(window_tokens) / kWindowMinutes);
    out.spend_30m_weighted = static_cast<uint64_t>(std::llround(spend_30m_.total_at_ms(ref_ms)));
    return out;
}

uint32_t CockpitEngine::default_ctx_base(uint32_t effective_limit) {
    return std::min<uint32_t>(4000u, effective_limit / 4u);
}

int64_t CockpitEngine::default_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

int64_t CockpitEngine::current_now_ms_locked() const {
    return clock_fn_ ? clock_fn_() : default_now_ms();
}

void CockpitEngine::reset_loop_window_locked() {
    loop_window_.clear();
    snap_.loop_max_streak   = 0;
    snap_.loop_repeated_max = 0;
    recompute_verdict_locked();
}

void CockpitEngine::recompute_payback_locked() {
    if (snap_.ctx_used_tokens > ctx_base_) {
        const double saving = static_cast<double>(snap_.ctx_used_tokens - ctx_base_) * kWeightRead;
        const double restart =
            static_cast<double>(ctx_base_) * kWeightWrite +
            static_cast<double>(kHandoffOutTokens) * kWeightOut;
        snap_.payback_turns = (saving > 0.0) ? static_cast<float>(restart / saving) : -1.0f;
    } else {
        snap_.payback_turns = -1.0f;
    }
}

void CockpitEngine::recompute_verdict_locked() {
    CockpitVerdict v = compute_verdict(snap_.effective_ctx_pct,
                                       snap_.reread_share_pct,
                                       snap_.loop_max_streak,
                                       snap_.loop_repeated_max);
    if (snap_.warpgrid_connected && snap_.kv_blocks_total > 0) {
        if (snap_.hicache_pressure >= 2 && v != CockpitVerdict::Loop) {
            v = CockpitVerdict::Handoff;
        } else if (snap_.hicache_pressure == 1 && v == CockpitVerdict::Ok) {
            v = CockpitVerdict::Compactar;
        }
    }
    snap_.verdict = v;
}

void CockpitEngine::recompute_context_pct_locked() {
    snap_.ctx_pct = (snap_.ctx_hard_limit > 0)
        ? static_cast<float>(100.0 * static_cast<double>(snap_.ctx_used_tokens) /
                             static_cast<double>(snap_.ctx_hard_limit))
        : 0.0f;
    snap_.effective_ctx_pct = (snap_.ctx_effective_limit > 0)
        ? static_cast<float>(100.0 * static_cast<double>(snap_.ctx_used_tokens) /
                             static_cast<double>(snap_.ctx_effective_limit))
        : 0.0f;
    snap_.zone = compute_zone(snap_.effective_ctx_pct);
    recompute_payback_locked();
    recompute_verdict_locked();
}

} // namespace wh
