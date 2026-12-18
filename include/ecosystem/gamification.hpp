#pragma once
// MAKO Harness v4 — Phase 5B: Optional Efficiency-Only Gamification Engine
//
// Pure C++20, zero external dependencies, zero background threads (0.0% idle CPU).
// Golden Rule (Enforced Mathematically):
//   NEVER rewards token volume, turn count, or busywork!
//   Efficiency Grade (A+..F) is a pure function of:
//     - cache_hit_rate             (35%)
//     - tokens_saved_ratio         (25% — via Zero-Worry / Hashline)
//     - loop_free_ratio            (20% — 0 loops = full credit; independent of turn count!)
//     - first_pass_test_green_rate (20%)

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace wh::ecosystem {

// ============================================================================
// 1. Gamification Mode & Agent Discipline Identity
// ============================================================================

enum class GamificationMode : uint8_t {
    Off     = 0,
    Minimal = 1, // default
    Full    = 2
};

const char* gamification_mode_name(GamificationMode mode) noexcept;
GamificationMode parse_gamification_mode(std::string_view name) noexcept;

enum class AgentDiscipline : uint8_t {
    Arquiteto   = 0,
    Executor    = 1,
    Revisor     = 2,
    Pesquisador = 3,
    Watchdog    = 4
};

struct DisciplineIdentity {
    AgentDiscipline discipline;
    const char*     name;
    const char*     icon;
    const char*     short_badge;
};

DisciplineIdentity discipline_identity(AgentDiscipline d) noexcept;
const std::vector<DisciplineIdentity>& all_discipline_identities();

// ============================================================================
// 2. Operational Efficiency Grade (A+ .. F) — Strictly Anti-Gaming
// ============================================================================

enum class EfficiencyGrade : uint8_t {
    F     = 0,
    D     = 1,
    C     = 2,
    B     = 3,
    A     = 4,
    APlus = 5
};

const char* efficiency_grade_label(EfficiencyGrade grade) noexcept;

struct EfficiencyWeights {
    static constexpr double kCacheHitWeight        = 0.35;
    static constexpr double kTokensSavedWeight     = 0.25;
    static constexpr double kLoopFreeWeight        = 0.20;
    static constexpr double kFirstPassGreenWeight  = 0.20;
};

struct EfficiencyMetrics {
    // Only these 4 bounded [0.0, 1.0] quality/efficiency ratios affect the grade:
    double cache_hit_rate             = 0.0; // 35%
    double tokens_saved_ratio         = 0.0; // 25% (Zero-Worry / Hashline)
    double loop_free_ratio            = 1.0; // 20% (0 loops = 1.0 full credit)
    double first_pass_test_green_rate = 0.0; // 20%

    // Volume telemetry kept strictly informational — NEVER rewarded by score/grade!
    uint64_t total_tokens_burned = 0;
    uint32_t turn_count          = 0;
    uint32_t tool_calls_count    = 0;
    uint32_t loop_events         = 0;

    // Anti-gaming helper: 0 loops -> 1.0; k loops -> 1/(1+k).
    // Independent of turn_count so adding extra turns NEVER dilutes loop penalties!
    static double compute_loop_free_ratio(uint32_t loop_events) noexcept;

    // Anti-gaming factory from raw session counters:
    // Inflating uncached tokens burned or turn count can ONLY keep or reduce ratios.
    static EfficiencyMetrics from_session_counters(uint64_t cached_input_tokens,
                                                   uint64_t uncached_input_tokens,
                                                   uint64_t tokens_saved,
                                                   uint64_t tokens_sent,
                                                   uint32_t loop_events,
                                                   uint32_t first_pass_green_tests,
                                                   uint32_t total_test_runs,
                                                   uint64_t total_tokens_burned = 0,
                                                   uint32_t turn_count = 0) noexcept;
};

// Pure deterministic score in [0.0, 1.0] — ignores volume/turns completely.
double compute_efficiency_score(const EfficiencyMetrics& metrics) noexcept;

// Pure deterministic grade mapping (A+, A, B, C, D, F).
EfficiencyGrade compute_efficiency_grade(const EfficiencyMetrics& metrics) noexcept;
EfficiencyGrade grade_from_efficiency_score(double score) noexcept;

// ============================================================================
// 3. Ground-Truth Verified Milestones & 250 ms One-Shot Pulse Timer (0.0% Idle CPU)
// ============================================================================

enum class MilestoneKind : uint8_t {
    GitCommitVerified   = 0,
    TestsPassedFirstTry = 1,
    ZeroLoopSession     = 2,
    HandoffClean        = 3
};

const char* milestone_kind_name(MilestoneKind kind) noexcept;
const char* milestone_short_tag(MilestoneKind kind) noexcept;

struct VerifiedMilestone {
    MilestoneKind kind                  = MilestoneKind::GitCommitVerified;
    std::string   evidence_id;          // non-empty ground-truth reference (commit SHA, test digest, etc.)
    int64_t       timestamp_ms          = 0;
    bool          ground_truth_verified = false;
};

// Deterministic one-shot pulse timer state (no threads, no busy polling -> 0.0% idle CPU).
// Stops itself automatically once now_ms >= expires_at_ms (250 ms after trigger).
struct OneShotPulseTimer {
    static constexpr int64_t kDefaultDurationMs = 250;

    bool          active        = false;
    int64_t       started_at_ms = 0;
    int64_t       expires_at_ms = 0;
    MilestoneKind milestone     = MilestoneKind::GitCommitVerified;
    std::string   label;

    void trigger(MilestoneKind kind,
                 std::string pulse_label,
                 int64_t now_ms,
                 int64_t duration_ms = kDefaultDurationMs);

    // Advances state deterministically; self-stops once expired. Returns true iff still active.
    bool poll(int64_t now_ms) noexcept;

    // Event-loop wakeup hint: returns expires_at_ms when active, or -1 when idle (0.0% idle CPU).
    int64_t next_deadline_ms() const noexcept { return active ? expires_at_ms : -1; }

    int64_t remaining_ms(int64_t now_ms) const noexcept;
    void reset() noexcept;
};

// ============================================================================
// 4. Real-Time Savings Ledger
// ============================================================================

struct ModelPricing {
    double input_usd_per_mtok      = 3.00;   // USD per 1M input tokens
    double cache_read_usd_per_mtok = 0.30;   // USD per 1M cached read tokens
    double output_usd_per_mtok     = 15.00;  // USD per 1M output tokens
    double prefill_tokens_per_sec  = 4000.0; // effective prefill speed for wall_seconds_saved
};

struct SavingsLedger {
    uint64_t tokens_saved          = 0;
    uint64_t avoided_reread_tokens = 0;
    uint64_t cache_hit_tokens      = 0;
    double   wall_seconds_saved    = 0.0;
    double   usd_saved             = 0.0;

    // Records tokens saved by Zero-Worry / Hashline avoided re-reads or pruned prefills.
    void record_avoided_prefill(uint64_t avoided_tokens, const ModelPricing& pricing) noexcept;

    // Records prompt-cache hits (saves delta cost + prefill wall time).
    void record_cache_hit(uint64_t cached_tokens, const ModelPricing& pricing) noexcept;

    void reset() noexcept;
};

// ============================================================================
// 5. Efficiency Gamification Engine & 1-Line Statusbar Formatter
// ============================================================================

class GamificationEngine {
public:
    explicit GamificationEngine(GamificationMode mode = GamificationMode::Minimal,
                                AgentDiscipline discipline = AgentDiscipline::Executor,
                                ModelPricing pricing = {});

    GamificationMode mode() const noexcept { return mode_; }
    void set_mode(GamificationMode mode) noexcept;

    AgentDiscipline discipline() const noexcept { return discipline_; }
    void set_discipline(AgentDiscipline d) noexcept { discipline_ = d; }
    DisciplineIdentity current_identity() const noexcept { return discipline_identity(discipline_); }

    const ModelPricing& pricing() const noexcept { return pricing_; }
    void set_pricing(const ModelPricing& p) noexcept { pricing_ = p; }

    void update_metrics(const EfficiencyMetrics& metrics) noexcept { metrics_ = metrics; }
    const EfficiencyMetrics& metrics() const noexcept { return metrics_; }

    double efficiency_score() const noexcept { return compute_efficiency_score(metrics_); }
    EfficiencyGrade efficiency_grade() const noexcept { return compute_efficiency_grade(metrics_); }

    // Records a milestone ONLY if ground_truth_verified == true and evidence_id is non-empty.
    // Triggers the 250 ms one-shot pulse timer when mode != Off.
    bool record_verified_milestone(MilestoneKind kind,
                                   bool ground_truth_verified,
                                   const std::string& evidence_id,
                                   int64_t now_ms);

    const std::vector<VerifiedMilestone>& verified_milestones() const noexcept {
        return milestones_;
    }

    // Polls the 250 ms one-shot pulse timer (returns true while active, false once expired).
    bool poll_pulse(int64_t now_ms) noexcept { return pulse_.poll(now_ms); }
    const OneShotPulseTimer& pulse_timer() const noexcept { return pulse_; }
    int64_t next_pulse_deadline_ms() const noexcept { return pulse_.next_deadline_ms(); }

    void record_avoided_prefill(uint64_t avoided_tokens) noexcept {
        ledger_.record_avoided_prefill(avoided_tokens, pricing_);
    }
    void record_cache_hit(uint64_t cached_tokens) noexcept {
        ledger_.record_cache_hit(cached_tokens, pricing_);
    }
    const SavingsLedger& savings_ledger() const noexcept { return ledger_; }

    // Compact 1-line statusbar formatter:
    //   - Off:     "" (empty string)
    //   - Minimal: compact grade + savings (e.g. "Eff A+ | saved 42.5k tok (10.6s, $0.13)")
    //   - Full:    discipline badge + grade + milestones (+ active 250 ms pulse) + savings
    std::string format_statusbar(int64_t now_ms);

private:
    GamificationMode               mode_       = GamificationMode::Minimal;
    AgentDiscipline                discipline_ = AgentDiscipline::Executor;
    ModelPricing                   pricing_;
    EfficiencyMetrics              metrics_;
    SavingsLedger                  ledger_;
    OneShotPulseTimer              pulse_;
    std::vector<VerifiedMilestone> milestones_;
};

} // namespace wh::ecosystem

namespace wh {
using ecosystem::GamificationMode;
using ecosystem::gamification_mode_name;
using ecosystem::parse_gamification_mode;
using ecosystem::AgentDiscipline;
using ecosystem::DisciplineIdentity;
using ecosystem::discipline_identity;
using ecosystem::all_discipline_identities;
using ecosystem::EfficiencyGrade;
using ecosystem::efficiency_grade_label;
using ecosystem::EfficiencyWeights;
using ecosystem::EfficiencyMetrics;
using ecosystem::compute_efficiency_score;
using ecosystem::compute_efficiency_grade;
using ecosystem::grade_from_efficiency_score;
using ecosystem::MilestoneKind;
using ecosystem::milestone_kind_name;
using ecosystem::milestone_short_tag;
using ecosystem::VerifiedMilestone;
using ecosystem::OneShotPulseTimer;
using ecosystem::ModelPricing;
using ecosystem::SavingsLedger;
using ecosystem::GamificationEngine;
} // namespace wh
