#include "ecosystem/gamification.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>

namespace wh::ecosystem {

namespace {

double clamp01(double v) noexcept {
    if (!std::isfinite(v) || v <= 0.0) return 0.0;
    if (v >= 1.0) return 1.0;
    return v;
}

std::string format_compact_tokens(uint64_t tokens) {
    char buf[64];
    if (tokens >= 1000000ULL) {
        std::snprintf(buf, sizeof(buf), "%.2fM", static_cast<double>(tokens) / 1e6);
    } else if (tokens >= 1000ULL) {
        std::snprintf(buf, sizeof(buf), "%.1fk", static_cast<double>(tokens) / 1e3);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(tokens));
    }
    return std::string(buf);
}

std::string format_compact_seconds(double secs) {
    if (!std::isfinite(secs) || secs < 0.0) secs = 0.0;
    char buf[64];
    if (secs >= 60.0) {
        std::snprintf(buf, sizeof(buf), "%.1fm", secs / 60.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%.1fs", secs);
    }
    return std::string(buf);
}

std::string format_compact_usd(double usd) {
    if (!std::isfinite(usd) || usd < 0.0) usd = 0.0;
    char buf[64];
    if (usd > 0.0 && usd < 0.01) {
        std::snprintf(buf, sizeof(buf), "$%.4f", usd);
    } else {
        std::snprintf(buf, sizeof(buf), "$%.2f", usd);
    }
    return std::string(buf);
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

} // namespace

// ============================================================================
// 1. Gamification Mode & Agent Discipline Identity
// ============================================================================

const char* gamification_mode_name(GamificationMode mode) noexcept {
    switch (mode) {
        case GamificationMode::Off:     return "off";
        case GamificationMode::Minimal: return "minimal";
        case GamificationMode::Full:    return "full";
    }
    return "minimal";
}

GamificationMode parse_gamification_mode(std::string_view name) noexcept {
    std::string low = to_lower_ascii(name);
    if (low == "off" || low == "none" || low == "disabled" || low == "0") {
        return GamificationMode::Off;
    }
    if (low == "full" || low == "rich" || low == "2") {
        return GamificationMode::Full;
    }
    return GamificationMode::Minimal;
}

DisciplineIdentity discipline_identity(AgentDiscipline d) noexcept {
    switch (d) {
        case AgentDiscipline::Arquiteto:
            return {AgentDiscipline::Arquiteto, "Arquiteto", "[A]", "Arq"};
        case AgentDiscipline::Executor:
            return {AgentDiscipline::Executor, "Executor", "[E]", "Exe"};
        case AgentDiscipline::Revisor:
            return {AgentDiscipline::Revisor, "Revisor", "[R]", "Rev"};
        case AgentDiscipline::Pesquisador:
            return {AgentDiscipline::Pesquisador, "Pesquisador", "[P]", "Psq"};
        case AgentDiscipline::Watchdog:
            return {AgentDiscipline::Watchdog, "Watchdog", "[W]", "Wdg"};
    }
    return {AgentDiscipline::Executor, "Executor", "[E]", "Exe"};
}

const std::vector<DisciplineIdentity>& all_discipline_identities() {
    static const std::vector<DisciplineIdentity> kAll = {
        discipline_identity(AgentDiscipline::Arquiteto),
        discipline_identity(AgentDiscipline::Executor),
        discipline_identity(AgentDiscipline::Revisor),
        discipline_identity(AgentDiscipline::Pesquisador),
        discipline_identity(AgentDiscipline::Watchdog),
    };
    return kAll;
}

// ============================================================================
// 2. Operational Efficiency Grade (A+ .. F) — Strictly Anti-Gaming
// ============================================================================

const char* efficiency_grade_label(EfficiencyGrade grade) noexcept {
    switch (grade) {
        case EfficiencyGrade::APlus: return "A+";
        case EfficiencyGrade::A:     return "A";
        case EfficiencyGrade::B:     return "B";
        case EfficiencyGrade::C:     return "C";
        case EfficiencyGrade::D:     return "D";
        case EfficiencyGrade::F:     return "F";
    }
    return "F";
}

double EfficiencyMetrics::compute_loop_free_ratio(uint32_t loop_events) noexcept {
    if (loop_events == 0) return 1.0;
    return 1.0 / (1.0 + static_cast<double>(loop_events));
}

EfficiencyMetrics EfficiencyMetrics::from_session_counters(
    uint64_t cached_input_tokens,
    uint64_t uncached_input_tokens,
    uint64_t tokens_saved,
    uint64_t tokens_sent,
    uint32_t loop_events,
    uint32_t first_pass_green_tests,
    uint32_t total_test_runs,
    uint64_t total_tokens_burned,
    uint32_t turn_count) noexcept {
    EfficiencyMetrics m;
    const uint64_t total_in = cached_input_tokens + uncached_input_tokens;
    m.cache_hit_rate = (total_in > 0)
                           ? static_cast<double>(cached_input_tokens) / static_cast<double>(total_in)
                           : 0.0;

    const uint64_t baseline_tokens = tokens_saved + tokens_sent;
    m.tokens_saved_ratio = (baseline_tokens > 0)
                               ? static_cast<double>(tokens_saved) / static_cast<double>(baseline_tokens)
                               : 0.0;

    m.loop_free_ratio = compute_loop_free_ratio(loop_events);

    const uint32_t capped_green = std::min(first_pass_green_tests, total_test_runs);
    m.first_pass_test_green_rate = (total_test_runs > 0)
                                       ? static_cast<double>(capped_green) / static_cast<double>(total_test_runs)
                                       : 0.0;

    m.total_tokens_burned = total_tokens_burned;
    m.turn_count          = turn_count;
    m.loop_events         = loop_events;
    return m;
}

double compute_efficiency_score(const EfficiencyMetrics& metrics) noexcept {
    // STRICT ANTI-GAMING INVARIANT:
    // total_tokens_burned, turn_count, and tool_calls_count are NEVER referenced here.
    const double c = clamp01(metrics.cache_hit_rate);
    const double s = clamp01(metrics.tokens_saved_ratio);
    const double l = clamp01(metrics.loop_free_ratio);
    const double g = clamp01(metrics.first_pass_test_green_rate);

    const double raw = EfficiencyWeights::kCacheHitWeight * c +
                       EfficiencyWeights::kTokensSavedWeight * s +
                       EfficiencyWeights::kLoopFreeWeight * l +
                       EfficiencyWeights::kFirstPassGreenWeight * g;
    return clamp01(raw);
}

EfficiencyGrade grade_from_efficiency_score(double score) noexcept {
    const double s = clamp01(score);
    if (s >= 0.93) return EfficiencyGrade::APlus;
    if (s >= 0.85) return EfficiencyGrade::A;
    if (s >= 0.75) return EfficiencyGrade::B;
    if (s >= 0.62) return EfficiencyGrade::C;
    if (s >= 0.50) return EfficiencyGrade::D;
    return EfficiencyGrade::F;
}

EfficiencyGrade compute_efficiency_grade(const EfficiencyMetrics& metrics) noexcept {
    return grade_from_efficiency_score(compute_efficiency_score(metrics));
}

// ============================================================================
// 3. Verified Milestones & 250 ms One-Shot Pulse Timer
// ============================================================================

const char* milestone_kind_name(MilestoneKind kind) noexcept {
    switch (kind) {
        case MilestoneKind::GitCommitVerified:   return "GitCommitVerified";
        case MilestoneKind::TestsPassedFirstTry: return "TestsPassedFirstTry";
        case MilestoneKind::ZeroLoopSession:     return "ZeroLoopSession";
        case MilestoneKind::HandoffClean:        return "HandoffClean";
    }
    return "GitCommitVerified";
}

const char* milestone_short_tag(MilestoneKind kind) noexcept {
    switch (kind) {
        case MilestoneKind::GitCommitVerified:   return "CommitOK";
        case MilestoneKind::TestsPassedFirstTry: return "1stPassGreen";
        case MilestoneKind::ZeroLoopSession:     return "ZeroLoop";
        case MilestoneKind::HandoffClean:        return "CleanHandoff";
    }
    return "Milestone";
}

void OneShotPulseTimer::trigger(MilestoneKind kind,
                                std::string pulse_label,
                                int64_t now_ms,
                                int64_t duration_ms) {
    if (duration_ms <= 0) {
        reset();
        return;
    }
    active        = true;
    started_at_ms = now_ms;
    expires_at_ms = now_ms + duration_ms;
    milestone     = kind;
    label         = std::move(pulse_label);
}

bool OneShotPulseTimer::poll(int64_t now_ms) noexcept {
    if (!active) return false;
    if (now_ms >= expires_at_ms || now_ms < started_at_ms) {
        active        = false;
        started_at_ms = 0;
        expires_at_ms = 0;
        label.clear();
        return false;
    }
    return true;
}

int64_t OneShotPulseTimer::remaining_ms(int64_t now_ms) const noexcept {
    if (!active || now_ms >= expires_at_ms || now_ms < started_at_ms) return 0;
    return expires_at_ms - now_ms;
}

void OneShotPulseTimer::reset() noexcept {
    active        = false;
    started_at_ms = 0;
    expires_at_ms = 0;
    label.clear();
}

// ============================================================================
// 4. Real-Time Savings Ledger
// ============================================================================

void SavingsLedger::record_avoided_prefill(uint64_t avoided_tokens,
                                           const ModelPricing& pricing) noexcept {
    if (avoided_tokens == 0) return;
    tokens_saved          += avoided_tokens;
    avoided_reread_tokens += avoided_tokens;

    const double rate = (std::isfinite(pricing.prefill_tokens_per_sec) &&
                         pricing.prefill_tokens_per_sec > 0.0)
                            ? pricing.prefill_tokens_per_sec
                            : 4000.0;
    wall_seconds_saved += static_cast<double>(avoided_tokens) / rate;

    const double input_price = (std::isfinite(pricing.input_usd_per_mtok) &&
                                pricing.input_usd_per_mtok > 0.0)
                                   ? pricing.input_usd_per_mtok
                                   : 0.0;
    usd_saved += (static_cast<double>(avoided_tokens) / 1e6) * input_price;
}

void SavingsLedger::record_cache_hit(uint64_t cached_tokens,
                                     const ModelPricing& pricing) noexcept {
    if (cached_tokens == 0) return;
    tokens_saved     += cached_tokens;
    cache_hit_tokens += cached_tokens;

    const double rate = (std::isfinite(pricing.prefill_tokens_per_sec) &&
                         pricing.prefill_tokens_per_sec > 0.0)
                            ? pricing.prefill_tokens_per_sec
                            : 4000.0;
    // Prompt cache avoids ~85% of full prefill compute latency.
    wall_seconds_saved += (static_cast<double>(cached_tokens) / rate) * 0.85;

    const double in_p = (std::isfinite(pricing.input_usd_per_mtok) &&
                         pricing.input_usd_per_mtok > 0.0)
                            ? pricing.input_usd_per_mtok
                            : 0.0;
    const double cr_p = (std::isfinite(pricing.cache_read_usd_per_mtok) &&
                         pricing.cache_read_usd_per_mtok >= 0.0)
                            ? pricing.cache_read_usd_per_mtok
                            : 0.0;
    const double delta = std::max(0.0, in_p - cr_p);
    usd_saved += (static_cast<double>(cached_tokens) / 1e6) * delta;
}

void SavingsLedger::reset() noexcept {
    tokens_saved          = 0;
    avoided_reread_tokens = 0;
    cache_hit_tokens      = 0;
    wall_seconds_saved    = 0.0;
    usd_saved             = 0.0;
}

// ============================================================================
// 5. Gamification Engine & Compact 1-Line Statusbar Formatter
// ============================================================================

GamificationEngine::GamificationEngine(GamificationMode mode,
                                       AgentDiscipline discipline,
                                       ModelPricing pricing)
    : mode_(mode), discipline_(discipline), pricing_(pricing) {}

void GamificationEngine::set_mode(GamificationMode mode) noexcept {
    mode_ = mode;
    if (mode_ == GamificationMode::Off) {
        pulse_.reset();
    }
}

bool GamificationEngine::record_verified_milestone(MilestoneKind kind,
                                                   bool ground_truth_verified,
                                                   const std::string& evidence_id,
                                                   int64_t now_ms) {
    // Strictly linked to ground-truth verified events only.
    if (!ground_truth_verified || evidence_id.empty()) {
        return false;
    }

    VerifiedMilestone vm;
    vm.kind                  = kind;
    vm.evidence_id           = evidence_id;
    vm.timestamp_ms          = now_ms;
    vm.ground_truth_verified = true;
    milestones_.push_back(std::move(vm));

    if (mode_ != GamificationMode::Off) {
        pulse_.trigger(kind,
                       milestone_short_tag(kind),
                       now_ms,
                       OneShotPulseTimer::kDefaultDurationMs);
    }
    return true;
}

std::string GamificationEngine::format_statusbar(int64_t now_ms) {
    // Always advance one-shot pulse timer so it stops itself after 250 ms.
    const bool pulsing = pulse_.poll(now_ms);

    if (mode_ == GamificationMode::Off) {
        return "";
    }

    const char* grade_str  = efficiency_grade_label(efficiency_grade());
    const std::string tok  = format_compact_tokens(ledger_.tokens_saved);
    const std::string secs = format_compact_seconds(ledger_.wall_seconds_saved);
    const std::string usd  = format_compact_usd(ledger_.usd_saved);

    if (mode_ == GamificationMode::Minimal) {
        std::string line = "Eff ";
        line += grade_str;
        line += " | saved ";
        line += tok;
        line += " tok (";
        line += secs;
        line += ", ";
        line += usd;
        line += ")";
        return line;
    }

    // GamificationMode::Full: discipline badge + grade + verified milestones (+ pulse) + savings.
    const DisciplineIdentity id = discipline_identity(discipline_);
    std::string line;
    line += id.icon;
    line += " ";
    line += id.name;
    line += " | Eff ";
    line += grade_str;
    line += " | M:";
    line += std::to_string(milestones_.size());
    if (pulsing && !pulse_.label.empty()) {
        line += " *";
        line += pulse_.label;
    }
    line += " | saved ";
    line += tok;
    line += " tok (";
    line += secs;
    line += ", ";
    line += usd;
    line += ")";
    return line;
}

} // namespace wh::ecosystem
