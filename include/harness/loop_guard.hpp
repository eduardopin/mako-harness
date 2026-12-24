#pragma once
// Deterministic tool-loop detection shared by AgentEngine (live, per round) and SupervisorFunnel (L2).
// Pure C++20, no I/O.
//
// The shell classifier here is a HEURISTIC for loop detection and telemetry. It is NOT a security
// boundary: approvals stay with SafetyPolicy and wh::cli::is_readonly_shell_command.

#include "types.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace wh {

// True when every stage of `cmd` only inspects state (cat, grep, sed -n, git diff, find... and pipes
// or chains of them). Any file redirection, command substitution or unknown program returns false.
bool is_inspection_shell_command(std::string_view cmd);
bool is_poll_shell_command(std::string_view cmd);

// Structural shape of a command: quoted strings become <STR> and standalone numbers <NUM>, so
// `grep -c "a" f.js` and `grep -c "b" f.js` share one template.
std::string shell_command_template(std::string_view cmd);

class LoopGuard {
public:
    static constexpr uint32_t kNoopStrikes           = 2;
    static constexpr uint32_t kIdenticalForceStrikes = 4;
    static constexpr uint32_t kTemplateWarnStrikes   = 6;
    static constexpr uint32_t kTemplateForceStrikes  = 10;
    static constexpr uint32_t kReadonlyWarnRounds    = 12;
    static constexpr uint32_t kReadonlyForceRounds   = 16;

    static constexpr uint32_t kFailedCommandBlockStrikes = 3;
    static constexpr uint32_t kMaxPollRounds = 12;

    struct RoundVerdict {
        std::string warning;              // non-empty => append to the round's last tool output
        bool        force_wrapup = false; // next round must answer without tools
    };

    // Call once per round, with the batch about to run. A template counts once per round, so one
    // parallel batch of similar greps is a single strike.
    RoundVerdict observe_round(const std::vector<ToolCall>& calls);

    // Feed raw results in call order, before adding any warnings or pruning the output.
    // The no-op note starts at strike 2. Check the exact cutoff after the whole batch.
    std::string observe_result(const ToolCall& call, const std::string& output, int exit_code);
    bool identical_wrapup() const { return identical_rounds_ >= kIdenticalForceStrikes; }

    bool repeated_failure_wrapup() const { return failure_strikes_ >= kFailedCommandBlockStrikes; }

    uint32_t consecutive_same_template() const { return consecutive_same_template_; }
    uint32_t consecutive_readonly_rounds() const { return consecutive_readonly_rounds_; }

private:
    std::string last_failure_;
    uint32_t failure_strikes_ = 0;
    uint32_t poll_rounds_ = 0;
    std::string                     last_template_;
    uint32_t                        consecutive_same_template_   = 0;
    uint32_t                        consecutive_readonly_rounds_ = 0;
    std::map<std::string, uint32_t> seen_results_; // since the last state-changing call
    std::string                     last_results_, round_results_;
    size_t                          results_pending_ = 0;
    uint32_t                        identical_rounds_ = 0;
};

} // namespace wh
