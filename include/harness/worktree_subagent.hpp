#pragma once
// Real Isolated Git Worktree Subagent Runner for MAKO Harness v4.
// Spawns child AgentEngine instances in detached git worktrees under
// `<workspace>/.mako/worktrees/sub_<id>` (scrubbing inherited GIT_* env vars),
// preserves produced diffs atomically as `<workspace>/.mako/artifacts/subagent_<id>.patch` (0600)
// before removing temporary worktrees, honors caller approval/security/cancellation contracts,
// and cleans up with `git worktree remove --force` + `git worktree prune`.
// Pure C++20, zero external dependencies.

#include "agent_loop.hpp"
#include "provider.hpp"
#include "types.hpp"

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace wh {

struct SubagentTask {
    using ApprovalFn = std::function<ApprovalDecision(const ApprovalRequest&)>;

    std::string        id;
    std::string        prompt;
    std::string        base_ref                 = "HEAD";
    int                max_tool_rounds          = 12;
    bool               keep_worktree            = false;
    bool               allow_unrestricted_shell = false;
    ApprovalFn         on_approval_request      = nullptr;
    std::atomic<bool>* cancel_flag              = nullptr;
};

struct SubagentResult {
    bool        ok = false;
    std::string id;
    std::string worktree_path;
    std::string patch_path;
    std::string assistant_output;
    std::string git_diff_stat;
    std::string error;
    int         tool_calls = 0;
    double      elapsed_ms = 0.0;
};

class WorktreeSubagentRunner {
public:
    using ProviderFactory = std::function<std::shared_ptr<LlmProvider>(const SubagentTask&)>;

    static constexpr size_t kMaxParallelSubagents = 3;

    // Runs a single isolated subagent task in a detached git worktree.
    static SubagentResult run(const SubagentTask& task,
                              const HarnessConfig& base_cfg,
                              std::shared_ptr<LlmProvider> provider,
                              const AgentTurnCallbacks& cb = {});

    // Runs up to `min(max_concurrency, 3)` isolated worktree subagents concurrently
    // using a per-task provider factory. Results preserve exact input task order.
    static std::vector<SubagentResult> run_parallel(
        const std::vector<SubagentTask>& tasks,
        const HarnessConfig& base_cfg,
        const ProviderFactory& provider_factory,
        size_t max_concurrency = kMaxParallelSubagents);

    // Runs up to `min(max_concurrency, 3)` isolated worktree subagents concurrently
    // sharing a thread-safe LlmProvider instance. Results preserve exact input task order.
    static std::vector<SubagentResult> run_parallel(
        const std::vector<SubagentTask>& tasks,
        const HarnessConfig& base_cfg,
        std::shared_ptr<LlmProvider> shared_provider,
        size_t max_concurrency = kMaxParallelSubagents);
};

} // namespace wh
