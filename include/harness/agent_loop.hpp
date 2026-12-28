#pragma once
// AgentEngine: full headless libharness orchestrator combining:
//   - FastTokenizer (exact GGUF vocab or calibrated BPE)
//   - CockpitEngine (deterministic ctx/eff/cache/burn/WarpGrid /status telemetry)
//   - PrefixCacheGuardian (3-zone prompt layout aligned to 64-token blocks)
//   - GroundTruthLedger (atomic WAL + git write-tree checkpoints)
//   - ThreeTierCompactor (N0 pruning -> N1 ledger -> N2 silent smol auto-handoff)
//   - SafetyPolicy + HookRunner + ToolRegistry (built-ins + lazy MCP)
//   - LlmProvider (WarpGrid / OpenAI-compatible SSE / Mock)
// Zero POSIX TTY / UI dependencies — shared directly by warp-tui, warp-cli, and pocket-slm.

#include "agent_bus.hpp"
#include "cache_guardian.hpp"
#include "cockpit.hpp"
#include "compactor.hpp"
#include "config.hpp"
#include "context_mode.hpp"
#include "harness2.hpp"
#include "hooks.hpp"
#include "insights.hpp"
#include "ledger.hpp"
#include "machine_monitor.hpp"
#include "memory.hpp"
#include "model_catalog.hpp"
#include "platform.hpp"
#include "provider.hpp"
#include "sandbox_otel.hpp"
#include "skills_agents.hpp"
#include "supervisor/supervisor_funnel.hpp"
#include "tokenizer.hpp"
#include "tools.hpp"
#include "types.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace wh {

class SpeculativeReadPool;

enum class TurnStopReason { Completed, MaxToolRounds, LoopGuardWrapup, Cancelled, Error, BudgetExceeded };
const char* turn_stop_reason_name(TurnStopReason reason) noexcept;

// Optional per-request accounting. A goal may span many provider requests and tool batches.
struct TurnBudget {
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
    std::function<bool(uint32_t prompt_estimate, uint32_t& max_output, std::string& error)> before_request;
    std::function<TurnStopReason(const UsageStats&, std::string& error)> charge;
};

struct AgentTurnCallbacks {
    std::function<void(const std::string& delta)>           on_content_delta;
    std::function<void(const std::string& delta)>           on_reasoning_delta;
    std::function<void(const ToolCall& tc)>                 on_tool_start;
    std::function<void(const ToolResult& tr)>               on_tool_done;
    std::function<void(const FileDiff& diff)>               on_pending_diff;
    std::function<void(const HandoffPacket& pkt)>           on_auto_handoff;
    std::function<void(const CockpitSnapshot& snap)>        on_cockpit_update;
    std::function<void(const std::string& log_line)>        on_log;
    std::function<void(const LiveTokenStats& stats)>        on_live_tokens;
    std::function<ApprovalDecision(const ApprovalRequest&)> on_approval_request;
    std::atomic<bool>*                                      cancel_flag = nullptr;
    const TurnBudget* budget = nullptr;
};

class AgentEngine {
public:
    using TurnCallbacks = AgentTurnCallbacks;

    struct TurnResult {
        bool        ok = true;
        std::string assistant_text;
        std::string full_assistant_text;
        std::string error;
        uint32_t    tool_calls_executed = 0;
        uint32_t    speculative_reads_executed = 0;
        bool        failover_used = false;
        std::string provider_endpoint_used;
        bool        handoff_triggered = false;
        bool        hit_max_rounds = false;
        CockpitSnapshot cockpit;
        // Unlike hit_max_rounds, stop_reason also identifies a successful forced summary.
        TurnStopReason stop_reason = TurnStopReason::Completed;
        supervisor::SupervisorDecision supervisor_verdict;
        std::string supervisor_alert;
        bool last_test_passed_after_edit = false;
        std::vector<std::string> mid_turn_supervisor_alerts;
        std::vector<UsageStats> round_usage; // separate provenance per provider request
    };

    struct SubagentRunSummary {
        bool        ok = false;
        std::string role;
        bool        read_only = true;
        std::string output;
        std::string patch_path;
        std::string git_diff_stat;
        uint32_t    tool_calls = 0;
        uint32_t    tokens_used = 0;
        std::string error;
    };

    struct Harness2EvolutionResult {
        bool        ok = false;
        std::string winner;
        std::string report;
        std::string recorded_lesson;
        uint32_t    baseline_tools = 0;
        uint32_t    proposed_tools = 0;
        uint32_t    baseline_tokens = 0;
        uint32_t    proposed_tokens = 0;
    };

    explicit AgentEngine(HarnessConfig cfg, std::shared_ptr<LlmProvider> provider = nullptr);

    HarnessConfig&       config()       { return cfg_; }
    const HarnessConfig& config() const { return cfg_; }
    FastTokenizer&       tokenizer()    { return tokenizer_; }
    CockpitEngine&       cockpit()      { return cockpit_; }
    const supervisor::SupervisorFunnel& supervisor_funnel() const { return supervisor_funnel_; }
    PrefixCacheGuardian& guardian()     { return guardian_; }
    GroundTruthLedger&   ledger()       { return ledger_; }
    SovereignMemoryStore&       memory()       { return memory_; }
    const SovereignMemoryStore& memory() const { return memory_; }
    Harness2Manager&            harness2()       { return harness2_; }
    const Harness2Manager&      harness2() const { return harness2_; }
    ThreeTierCompactor&  compactor()    { return compactor_; }
    SafetyPolicy&        policy()       { return policy_; }
    HookRunner&          hooks()        { return hooks_; }
    ToolRegistry&        tools()        { return tools_; }
    const std::vector<Message>& history() const { return history_; }
    const std::string& frozen_prefix() const { return frozen_prefix_; }
    std::vector<FileDiff>&       pending_diffs()       { return pending_diffs_; }
    const std::vector<FileDiff>& pending_diffs() const { return pending_diffs_; }
    const std::vector<FileDiff>& diffs() const         { return pending_diffs_; }
    bool is_diff_applied(size_t idx) const;
    bool is_diff_accepted(size_t idx) const;
    const std::vector<SkillMeta>& skills() const { return skills_; }
    SpaceGovernance&       governance()       { return governance_; }
    const SpaceGovernance& governance() const { return governance_; }
    JsonlTraceExporter&    trace_exporter()   { return trace_exporter_; }
    uint32_t turn_index() const { return turn_index_; }

    void set_provider(std::shared_ptr<LlmProvider> p) {
        if (p) provider_ = std::move(p);
    }
    std::shared_ptr<LlmProvider> provider() const { return provider_; }

    void set_execution_mode(AgentExecutionMode m) {
        execution_mode_     = m;
        cfg_.execution_mode = m;
    }
    AgentExecutionMode execution_mode() const { return execution_mode_; }
    void clear_session_approvals() { session_approved_tools_.clear(); }

    void set_max_tool_rounds(int rounds) {
        default_max_tool_rounds_ = rounds > 0 ? rounds : 32;
        cfg_.max_tool_rounds     = default_max_tool_rounds_;
    }
    int max_tool_rounds() const {
        return cfg_.max_tool_rounds > 0 ? cfg_.max_tool_rounds : default_max_tool_rounds_;
    }

    void set_workspace_dir(const std::string& new_dir);

    void freeze_static_prefix(const std::string& system_prompt);

    // Auto-tune hard/effective context & pruning thresholds from ModelCatalog for maximum token savings.
    TokenBudgetPlan apply_model_token_budget(uint32_t user_hard_override = 0, uint32_t user_eff_override = 0);

    // On-demand telemetry: collect_machine_metrics defaults to FALSE so AgentCenter consumes 0% CPU when closed!
    void poll_warpgrid_status(bool collect_machine_metrics = false,
                              warpgrid::WarpGridSnapshot* snapshot = nullptr);

    // Vision capability of the ACTIVE endpoint+model (learned from WarpGrid /status vision_enabled
    // or from an HTTP 400 vision rejection). Switching endpoint/model resets it automatically.
    bool vision_input_known_disabled() const;
    void set_vision_input_disabled(bool disabled);

    // Replace image/video attachment refs in every User message of history_ with a text notice so
    // a text-only checkpoint never receives (and is never re-sent) image_url parts. Returns count.
    size_t sanitize_history_vision_media();

    Checkpoint create_checkpoint(const std::string& label) {
        return ledger_.create_checkpoint(label);
    }

    bool restore_checkpoint(uint32_t id) {
        return ledger_.restore_checkpoint(id);
    }

    // Apply a staged diff by index (mutates live pending_diffs_, writes after_content atomically;
    // idempotent no-op if already applied so newer edits are never clobbered).
    bool accept_diff(size_t idx, std::string* err_out = nullptr);

    // Apply all unapplied pending diffs to disk. Returns number of diffs newly applied.
    size_t accept_all_diffs(std::string* err_out = nullptr);

    // Reject a staged (unapplied) diff by index without modifying disk.
    bool reject_diff(size_t idx, std::string* err_out = nullptr);

    // Discard a diff from pending_diffs_ keeping internal applied state synchronized.
    bool discard_diff(size_t idx);

    // Restore prior conversation turns (User/Assistant) into history_ after Zone 1 frozen prefix.
    void restore_history(const std::vector<Message>& prior_msgs);

    // Apply accepted (or all pending) hunks from a pending diff by path to disk and record in ledger.
    bool apply_pending_diff(const std::string& path, std::string* err_out = nullptr);

    HandoffPacket trigger_handoff(const TurnCallbacks& cb = {}, bool due_to_hicache = false);

    // Next-day / new-session Auto-Pickup N2 from latest .mako/handoffs/*.md (keeps Zone 1 untouched).
    PickupResult auto_pickup_latest_handoff(bool inject_into_history = true);

    // Run one complete user turn (supports multi-step tool loop + automatic N0 pruning + N2 handoff).
    // Pass max_tool_rounds < 0 to use set_max_tool_rounds() / cfg_.max_tool_rounds (default 32).
    TurnResult run_turn(const std::string& user_prompt,
                        const TurnCallbacks& cb = {},
                        int max_tool_rounds = -1,
                        bool preview_edits = false);

    // Antigravity-style Specialist Subagent execution:
    // - Read-only specialists run in an isolated Plan-mode child AgentEngine (0 parent context pollution).
    // - Write-enabled specialists run in an isolated git worktree via WorktreeSubagentRunner.
    SubagentRunSummary run_specialist_subagent(const std::string& role_or_id,
                                               const std::string& task,
                                               bool force_read_only = false,
                                               const TurnCallbacks& cb = {});

    // Google Research Harness² (arXiv:2610.14224) Propose -> Probe -> Compose cycle:
    // Probes baseline vs proposed sharpened Harness² guidance in isolated read-only sub-sessions,
    // compares behavioral contrast (ok, tool efficiency, response density), and distills a lesson
    // into .mako/harness/EXPERIENCE.md.
    Harness2EvolutionResult run_propose_probe_compose(const std::string& task,
                                                      const TurnCallbacks& cb = {});

private:
    struct TurnSupervision;
    TurnResult run_tool_rounds(const std::string& user_prompt, const TurnCallbacks& cb,
                               int max_tool_rounds, bool preview_edits,
                               TurnSupervision& supervision);
    bool execute_tool_batch(const std::vector<ToolCall>& acc_calls, const TurnCallbacks& cb,
                            bool preview_edits, bool round_truncated, TurnResult& res, SpeculativeReadPool& reads,
                            const std::function<void(const std::string&)>& emit_live_tool_stats,
                            const std::function<void(const ToolCall&, ToolResult&, const FileDiff&, bool)>& finalize_tool_result);
    static int64_t now_ms();
    void freeze_default_prefix();
    void refresh_context_count();

    HarnessConfig                cfg_;
    FastTokenizer                tokenizer_;
    CockpitEngine                cockpit_;
    supervisor::SupervisorFunnel supervisor_funnel_;
    std::chrono::steady_clock::time_point supervisor_start_;
    std::chrono::steady_clock::time_point turn_start_{};
    PrefixCacheGuardian          guardian_;
    GroundTruthLedger            ledger_;
    SovereignMemoryStore         memory_;
    Harness2Manager              harness2_;
    ThreeTierCompactor           compactor_;
    SafetyPolicy                 policy_;
    HookRunner                   hooks_;
    ToolRegistry                 tools_;
    std::shared_ptr<LlmProvider> provider_;

    std::string                  system_prompt_;
    std::string                  frozen_prefix_;
    std::vector<Message>         history_;
    std::vector<FileDiff>        pending_diffs_;
    std::vector<SkillMeta>       skills_;
    SpaceGovernance              governance_;
    JsonlTraceExporter           trace_exporter_;
    std::string                  trace_id_;
    HandoffAgeIndex              handoff_index_;
    uint32_t                     turn_index_ = 0;
    int                          default_max_tool_rounds_ = 32;
    AgentExecutionMode           execution_mode_ = AgentExecutionMode::Manual;
    std::set<std::string>        session_approved_tools_;
    bool                         sticky_local_tools_active_ = false;
    std::string                  vision_disabled_key_; // "<endpoint>\n<model>" known to lack vision
};

} // namespace wh
