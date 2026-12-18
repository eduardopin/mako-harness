#pragma once
// AgentCenter-inspired Insights Rule Engine, Metadata-Only Handoff Age Index,
// Strict Loopback LLM URL Validator, 5-Rule Guarded SLM Briefing, and
// 6-Stage Monotonic Handoff-Pickup State Machine for warp-harness.
// Pure C++20, zero external dependencies, thread-safe.

#include "spaces.hpp"
#include "types.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace wh {

// ============================================================================
// Constants
// ============================================================================

inline constexpr size_t  kMaxInsightFindings = 4;
inline constexpr double  kHandoffOldMin      = 240.0;
inline constexpr int64_t kHandoffRacySec     = 2;
inline constexpr size_t  kHandoffCacheCap    = 256;
inline constexpr int64_t kSessionAgeAlertMs  = 8LL * 3600LL * 1000LL;
inline constexpr size_t  kBriefingMinChars   = 20;
inline constexpr size_t  kBriefingMaxChars   = 420;

// ============================================================================
// Fast Metadata-Only Handoff Age Index
// ============================================================================

struct HandoffAgeResult {
    bool        found   = false;
    std::string path;
    double      age_min = -1.0;
    bool        is_old  = false;
};

bool is_handoff_due(const CockpitSnapshot& snap, const HandoffAgeResult& age);

class HandoffAgeIndex {
public:
    using FileTime = std::filesystem::file_time_type;

    explicit HandoffAgeIndex(size_t max_entries = kHandoffCacheCap)
        : max_entries_(max_entries == 0 ? 1 : max_entries) {}

    HandoffAgeResult lookup(const std::string& repo_path);
    HandoffAgeResult lookup_at(const std::string& repo_path, FileTime now);

    size_t cache_size() const;
    uint64_t cache_hits() const;
    uint64_t cache_misses() const;
    void clear();

private:
    struct DirScanResult {
        bool        has_file = false;
        std::string newest_path;
        FileTime    newest_mtime{};
    };

    struct CacheEntry {
        std::string   key;
        FileTime      dir_mtime{};
        DirScanResult result;
    };

    using LruList = std::list<CacheEntry>;

    DirScanResult scan_dir_locked(const std::filesystem::path& dir,
                                  bool md_only,
                                  FileTime now);
    void evict_key_locked(const std::string& key);
    void upsert_cache_locked(const std::string& key, FileTime dir_mtime, const DirScanResult& res);

    mutable std::mutex                                 mu_;
    size_t                                             max_entries_  = kHandoffCacheCap;
    LruList                                            lru_;
    std::unordered_map<std::string, LruList::iterator> map_;
    uint64_t                                           cache_hits_   = 0;
    uint64_t                                           cache_misses_ = 0;
};

// ============================================================================
// Deterministic Rule Engine
// ============================================================================

struct InsightOptions {
    std::map<std::string, int64_t> pane_session_age_ms;
    std::map<std::string, double>  handoff_age_min_by_id;
    int64_t                        default_session_age_ms = 0;
    int64_t                        now_ms = 0;
    HandoffAgeIndex*               handoff_index = nullptr;
};

void sort_and_cap_insights(std::vector<InsightFinding>& findings,
                           size_t max_count = kMaxInsightFindings);

std::vector<InsightFinding> evaluate_insights(const std::vector<Space>& spaces,
                                              const MachineHealth& machine = MachineHealth{},
                                              const InsightOptions& opts = InsightOptions{});

std::string format_rule_briefing(const std::vector<InsightFinding>& findings);

// ============================================================================
// Strict Loopback LLM URL Validator
// ============================================================================

bool is_loopback_llm_url(std::string_view url);

// ============================================================================
// AgentCenter 5-Rule SLM Briefing Guard
// ============================================================================

struct GuardResult {
    bool        accepted = false;
    std::string cleaned_text;
    std::string rejected_reason;
};

GuardResult guard_briefing_answer(const std::string& raw_answer,
                                  const std::vector<InsightFinding>& findings);

using SlmBriefingFn =
    std::function<std::optional<std::string>(const std::vector<InsightFinding>&)>;

BriefingResult build_guarded_briefing(const std::vector<InsightFinding>& findings,
                                      const SlmBriefingFn& optional_slm_fn = nullptr);

// ============================================================================
// 6-Stage Monotonic Handoff-Pickup State Machine
// ============================================================================

class PickupTracker {
public:
    PickupTracker() = default;

    explicit PickupTracker(std::string operation_id,
                           std::string old_session_id = "",
                           std::string old_session_file = "");

    void start(std::string operation_id,
               std::string old_session_id = "",
               std::string old_session_file = "");

    bool advance(PickupStage next_stage, const std::string& payload = "");
    bool mark_handoff_persisted(const std::string& handoff_path);
    bool mark_clearing();
    bool mark_new_session_confirmed(const std::string& new_session_id);
    bool mark_pickup_sent();
    bool mark_pickup_loaded();
    bool fail(const std::string& code = "");

    bool is_active() const;
    bool is_ok() const;
    bool is_failed() const;
    bool is_complete() const;
    PickupStage stage() const;
    PickupProgress progress() const;
    std::vector<PickupProgress> history() const;
    std::string recovery_hint() const;

    static std::string default_failure_code(PickupStage st);

private:
    mutable std::mutex          mu_;
    bool                        active_ = false;
    PickupProgress              progress_;
    std::vector<PickupProgress> history_;
};

} // namespace wh
