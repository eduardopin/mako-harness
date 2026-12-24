#pragma once

#include "agent_loop.hpp"

namespace wh {
namespace storage { class MakoStore; }

struct GoalOptions {
    std::string text;
    std::string verify;
    int64_t max_tokens = 0; // total prompt (including cached) + completion, 0 = uncapped
    double max_usd = 0;
    int64_t max_wall_sec = 0;
    int max_verify_retries = 2;
};

struct GoalResult {
    std::string id;
    TurnStopReason stop_reason = TurnStopReason::Error;
    std::string reason;
    int verify_attempts = 0;
    int64_t tokens = 0;
    double usd = 0;
    bool unknown_cost = false;
    int64_t wall_ms = 0;

    bool passed() const { return stop_reason == TurnStopReason::Completed; }
};

SandboxedProbeResult run_goal_verifier(const HarnessConfig& cfg, const std::string& command,
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max());

// Snapshot options by value before any model or hook can run.
GoalResult run_goal(AgentEngine& engine, storage::MakoStore& store, GoalOptions options,
                    bool local_provider = false);
} // namespace wh
