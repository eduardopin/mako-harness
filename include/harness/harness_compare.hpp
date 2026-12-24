#pragma once

#include "types.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace wh {
class LlmProvider;
namespace storage { class MakoStore; }

using ProviderFactory = std::function<std::shared_ptr<LlmProvider>(const HarnessConfig&)>;

struct HarnessRunMetrics {
    bool ok = false;
    uint32_t rounds = 0;
    uint64_t uncached_tokens = 0; // uncached prompt + completion
    uint64_t cached_tokens = 0;
    int64_t wall_ms = 0;
    uint32_t supervisor_alerts = 0;
    std::string stop_reason = "Error";
};

struct HarnessCompareReport {
    HarnessRunMetrics baseline, candidate;
    std::string winner = "tie";
};

// Fresh providers and disposable workspaces. Elapsed time is reported but never breaks ties.
HarnessCompareReport compare_harness_configs(const HarnessConfig& baseline, const HarnessConfig& candidate,
                                             const std::string& prompt, ProviderFactory factory);

struct SkillCrystallizeResult {
    bool ok = false;
    std::filesystem::path path;
    std::string error;
};

std::string redact_secrets(std::string_view text);
SkillCrystallizeResult crystallize_session_draft(storage::MakoStore& store,
                                                const std::string& session_id,
                                                const std::string& slug,
                                                const std::filesystem::path& output_dir = ".mako/skills-drafts");
} // namespace wh
