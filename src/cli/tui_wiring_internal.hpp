#pragma once
// Private state and declarations shared by the live TUI wiring modules.

#include "cli_tui_internal.hpp"

#ifndef _WIN32
#include "daemon/daemon_client.hpp"
#include "harness/pty_shell.hpp"
#endif
#include "ecosystem/gamification.hpp"
#include "harness/agenfk.hpp"
#include "harness/agent_bus.hpp"
#include "harness/agent_loop.hpp"
#include "harness/collie_bridge.hpp"
#include "harness/hooks.hpp"
#include "harness/insights.hpp"
#include "harness/memory.hpp"
#include "harness/platform.hpp"
#include "storage/file_context_tracker.hpp"
#include "storage/mako_store.hpp"
#include "storage/shadow_git.hpp"
#include "supervisor/supervisor_funnel.hpp"
#include "supervisor/ttsr_dfa.hpp"
#include "warpgrid/telemetry_client.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace wh::cli {

namespace tui_wiring_detail {

std::string compact_snippet(const std::string& s, size_t max_len);
std::string lower_copy(std::string s);
std::string canonical_ws_path(const std::string& dir);
std::string tui_workspace_meta_key(const std::string& canon_ws);
bool atomic_write_regular_file_bytes(const std::filesystem::path& full,
                                     const std::string& data,
                                     std::string* err_out);
wh::IsolatedProcessResult run_shell_command_portable(const std::string& cmd,
                                                     const std::string& cwd,
                                                     int timeout_ms);
bool spawn_detached_process(const std::string& exe,
                            const std::vector<std::string>& args,
                            const std::string& stdin_payload = "");
void emit_collie_beacon_async(const std::string& state,
                              const std::string& detail,
                              const std::string& session_id = "",
                              const std::string& cwd = "");

} // namespace tui_wiring_detail

struct LiveTuiRuntime::Impl {
    wh::tui::TuiApp&                 app;
    CliOptions                       opts;
    wh::HarnessConfig                cfg;
    wh::ProfileManager&              profile_mgr;
    wh::DiscoveryResult&             disc;
    std::vector<SpaceLaunchSpec>     launch_spaces;

    wh::SpaceManager                                        space_mgr;
    wh::AgentBus                                            agent_bus;
    wh::HandoffAgeIndex                                     handoff_idx;
    wh::AgenFkClient                                        agenfk_client;
    wh::SovereignMemoryStore                                shared_memory;
    wh::TrustedHookStore                                    trusted_hooks;
    std::map<std::string, std::unique_ptr<wh::AgentEngine>> pane_engines;
    std::map<std::string, wh::ProfileKind>                  pane_profile_kinds;
    std::map<std::string, std::string>                      terminal_pane_cwd;
    std::map<std::string, std::string>                      terminal_pane_prev_cwd;
    std::map<std::string, std::vector<wh::Message>>         pane_ui_messages;
    std::map<std::string, size_t>                           pane_synced_history_n;
    std::map<std::string, bool>                             pane_has_optimistic_user;
    std::vector<wh::AgenFkItem>                             cached_agenfk_items;
    std::mutex                                              remote_mu;
    std::deque<std::pair<std::string, std::string>>         remote_prompts;
    int64_t                                                 last_poll_ms = 0;

    // Track F3C + W6 + P1 Live Engines
#ifndef _WIN32
    wh::daemon::DaemonClient                                             daemon_client;
    wh::PtyShellManager                                                  pty_shells;
#endif
    mutable std::mutex                                                   ckpt_mu_;
    std::map<std::string, std::unique_ptr<wh::storage::CheckpointTracker>> shadow_trackers;
    std::set<std::string>                                                shadow_unavailable;
    std::map<std::pair<std::string, uint32_t>, std::string>              ckpt_shadow_hashes;
    wh::storage::FileContextTracker                                      file_tracker;
    std::string                                                          last_watched_workspace;

    // Live SQLite WAL Store (.mako/mako.db) for /tree, /fork, /search
    mutable std::mutex     state_meta_mu_;
    wh::storage::MakoStore mako_store;
    std::string            mako_store_ws;
    std::string            store_session_id;
    std::string            store_last_turn_id;
    std::string            previous_store_session_id;
    bool                   startup_resume_done_ = false;

    // AgentEngine evaluates L1-L7. The TUI records its decision and runs streaming TTSR.
    wh::supervisor::ShadowModeRecorder shadow_recorder;
    wh::supervisor::TtsrEngine         ttsr_engine;

    // Live Efficiency-Only Gamification Engine (Full by default)
    wh::ecosystem::GamificationEngine gamification{
        wh::ecosystem::GamificationMode::Full,
        wh::ecosystem::AgentDiscipline::Executor
    };
    uint32_t gamify_turn_count        = 0;
    uint32_t gamify_total_tests       = 0;
    uint32_t gamify_first_pass_tests  = 0;
    uint32_t gamify_loop_events       = 0;
    uint64_t gamify_tokens_saved_cum  = 0;
    uint64_t gamify_last_cached_tok   = 0;
    uint64_t gamify_last_pruned_cnt   = 0;
    wh::AgentExecutionMode current_exec_mode = wh::AgentExecutionMode::Manual;
    std::atomic<int>       remote_mode_request_{-1};

    // Async Turn Runner (RAII joined in ~Impl — NEVER calls std::terminate!)
    std::thread             turn_worker_;
    std::mutex              turn_mu_;
    std::atomic<bool>       turn_running_{false};
    std::atomic<bool>       turn_cancel_{false};
    std::atomic<bool>       app_exiting_{false};
    std::condition_variable approval_cv_;

    struct SharedTurnState {
        std::string                        pane_id;
        std::string                        phase;
        std::string                        active_tool;
        uint64_t                           live_tokens = 0;
        uint64_t                           uncommitted_tokens = 0; // streamed, not yet in engine totals
        float                              live_tok_s  = 0.0f;
        double                             elapsed_sec = 0.0;
        std::chrono::steady_clock::time_point started_at{};
        std::chrono::steady_clock::time_point round_started_at{}; // epoch = no LLM round yet
        std::string                        streaming_reasoning;
        std::string                        streaming_content;
        std::string                        ttsr_alert;
        std::vector<std::string>           pending_logs;
        std::vector<std::string>           pending_skill_notices;
        std::vector<wh::FileDiff>          live_pending_diffs;
        bool                               has_live_diffs = false;
        std::vector<wh::PlanStep>          live_steps;
        bool                               has_live_steps = false;
        std::vector<wh::Checkpoint>        live_checkpoints;
        bool                               has_live_checkpoints = false;

        bool                               approval_pending  = false;
        bool                               approval_resolved = false;
        bool                               approval_resolved_remotely = false;
        std::string                        pending_approval_ask_id;
        std::string                        pending_approval_pane_id;
        wh::ApprovalRequest                pending_approval_req;
        wh::ApprovalDecision               pending_approval_decision = wh::ApprovalDecision::Deny;

        bool                               turn_finished = false;
        bool                               is_shell_task = false;
        bool                               is_subagent_task = false;
        std::optional<wh::IsolatedProcessResult> terminal_result;
        std::string                        finished_shell_reply;
        int                                finished_shell_exit = 0;
        bool                               finished_subagent_ok = false;
        std::string                        finished_subagent_reply;
        std::string                        finished_subagent_summary;
        wh::AgentEngine::TurnResult        finished_result;
        std::string                        finished_supervisor_alert;
        std::string                        finished_gamification_badge;
        float                              finished_tok_s  = 0.0f;
        uint64_t                           finished_tokens = 0;
        bool                               collie_reply_finalized = false;
    } shared_turn_;
    std::string live_turn_pid_; // UI thread only: pane the running turn belongs to

    // Persistent interactive /goal loop state (TUI + Collie)
    struct ActiveGoalState {
        bool        active = false;
        std::string pane_id;
        std::string goal_id;
        std::string objective;
        std::string verify_cmd;
        int         max_iterations = 8;
        int         current_iter   = 0;
        int         last_verify_exit = -1;
        std::string last_verify_tail;
    };
    ActiveGoalState active_goal_;

    // Background WarpGrid telemetry poller
    std::mutex                     wg_mu;
    std::string                    wg_target_endpoint;
    wh::warpgrid::WarpGridSnapshot wg_cached_snap;
    wh::warpgrid::AdvisorActions   wg_cached_actions;
    uint64_t                       wg_cached_seq  = 0;
    uint64_t                       wg_applied_seq = 0;
    std::string                    last_wg_advisor_reason_;
    std::atomic<bool>              wg_stop{false};
    std::thread                    wg_thread;

    // Optional Collie server
    wh::CollieDurableServer collie_server;
    bool                    collie_external_active = false;
    std::string             collie_bound_desc;
    std::string             collie_runtime_nonce_;
    std::atomic<uint64_t>   collie_item_seq_{0};

    // Remote models cache
    std::vector<wh::tui::ModelPickerItem> live_remote_models_cache;

    std::map<std::string, std::string> mcp_last_errors_;
    std::string                        last_explorer_ws_;

    // tui_wiring_core.cpp
    Impl(wh::tui::TuiApp& app_in,
         const CliOptions& opts_in,
         const wh::HarnessConfig& cfg_in,
         wh::ProfileManager& profile_mgr_in,
         wh::DiscoveryResult& disc_in,
         const std::vector<SpaceLaunchSpec>& launch_spaces_in);
    ~Impl();
    void init_daemon_and_security();
    void init_mako_store_and_supervisor(const std::string& ws_dir);
    std::string input_history_path_for(const std::string& ws_dir) const;
    void load_workspace_input_history(const std::string& ws_dir);
    void save_workspace_input_history(const std::string& ws_dir) const;
    wh::storage::CheckpointTracker* get_shadow_tracker_locked(const std::string& ws_dir);
    wh::storage::CheckpointTracker* get_shadow_tracker(const std::string& ws_dir);
    wh::Checkpoint create_workspace_checkpoint(wh::AgentEngine* eng,
                                               const std::string& label,
                                               std::string* msg_out = nullptr);
    bool restore_workspace_checkpoint(wh::AgentEngine* eng,
                                      uint32_t id,
                                      std::string* msg_out = nullptr);
    void seed_file_watches(const std::string& ws_dir,
                           const std::vector<wh::tui::ExplorerEntry>& entries);
    static std::string read_last_session_id(const std::string& ws_dir);
    static void write_last_session_pointer(const std::string& ws_dir,
                                           const std::string& sid,
                                           const std::string& last_turn_id);
    wh::AgentEngine* active_engine();
    std::string format_gamification_badge_now();
    void append_chat_message(const std::string& pid,
                             wh::Role role,
                             const std::string& content,
                             bool mirror_to_space = true);
    void sync_engine_history_into_ui(const std::string& pid, wh::AgentEngine* eng);
    std::string spawn_terminal_pane_for_space(const std::string& sid);
    void refresh_project_candidates();
    void refresh_agenfk_board();
    bool restore_session_into_pane(const std::string& pid,
                                   const std::string& raw_target,
                                   bool is_startup,
                                   std::string* out_note = nullptr);
    std::string spawn_pane_for_space(const std::string& sid,
                                     const std::string& label_override = "",
                                     const std::string& explicit_profile = "");
    void init_spaces_and_panes();
    void apply_explorer_scan_collapsed_default(wh::tui::WorkbenchState& st,
                                               const std::string& ws_dir,
                                               std::vector<wh::tui::ExplorerEntry> scanned);
    void refresh_agentcenter_on_demand();
    wh::GitState sync_terminal_space_metadata(const std::string& pid, const std::string& cwd);
    void sync_state();
    void refresh_memory_view();
    std::string active_workspace_dir() const;
    void init_ui_state();
    bool handle_steps_command(const std::string& active_pid, const std::string& trimmed,
                              const std::string& rest, wh::AgentEngine* eng);
    void wire_checkpoint_and_step_callbacks();

    // tui_wiring_session.cpp
    void join_previous_worker_if_done();
    void start_async_llm_turn(const std::string& pid, const std::string& text, bool from_remote = false);
    void start_async_goal_loop(const std::string& pid,
                               const std::string& objective,
                               const std::string& verify_cmd,
                               int max_iterations,
                               bool from_remote = false);
    void start_async_shell_command(const std::string& pid,
                                   const std::string& cmd,
                                   const std::string& cwd,
                                   bool require_approval,
                                   const std::string& reason,
                                   const std::string& mode_label,
                                   std::optional<std::string> terminal_oldpwd = std::nullopt);
    wh::ApprovalDecision request_interactive_approval_from_worker(const std::string& pid,
                                                                  const std::string& ws_dir,
                                                                  const wh::ApprovalRequest& req);
    void start_async_subagent_task(const std::string& pid,
                                   wh::AgentEngine* eng,
                                   const std::string& prompt);
    void start_async_specialist_subagent(const std::string& pid,
                                         wh::AgentEngine* eng,
                                         const std::string& role,
                                         const std::string& task_prompt,
                                         bool force_read_only);
    void start_async_harness2_evolve(const std::string& pid,
                                     wh::AgentEngine* eng,
                                     const std::string& probe_task);
    void wire_approval_callbacks();
    void wire_diff_callbacks();

    // tui_wiring_commands.cpp
    bool handle_slash_command(const std::string& active_pid, const std::string& trimmed);
    void handle_bang_command(const std::string& pid, const std::string& trimmed);

    // tui_wiring_integrations.cpp
    void init_warpgrid_poller();
    bool active_pane_uses_local_warpgrid();
    void update_wg_target_for_active_pane();
    std::string format_warpgrid_status_text(const wh::warpgrid::WarpGridSnapshot& snap,
                                            const wh::warpgrid::AdvisorActions& actions,
                                            const std::string& ep) const;
    void enrich_cockpit_snapshot(wh::CockpitSnapshot& snap,
                                 const std::string& ws_dir,
                                 const std::string& branch,
                                 const std::string& git_remote,
                                 const std::string& endpoint,
                                 wh::ProfileKind pk);
    static void set_cockpit_ctx_tokens(wh::CockpitSnapshot& cs, uint64_t used);
    static void merge_warpgrid_into_cockpit(wh::CockpitSnapshot& cs,
                                            const wh::warpgrid::WarpGridSnapshot& wg,
                                            bool live_active,
                                            uint64_t live_tokens,
                                            uint32_t base_ctx_tokens);
    wh::CockpitSnapshot build_live_cockpit(wh::AgentEngine& eng, const std::string& pid, const std::string& ws_dir,
                                           const std::string& branch, const std::string& remote);
    void sync_mcp_runtime_status_into_integrations();
    void connect_or_toggle_mcp_server(const std::string& id_or_name);
    void refresh_integrations();
    const wh::AccountProfile* find_profile_for_preset(const std::string& /*preset*/);
    void apply_profile_to_pane(const std::string& pid, const wh::AccountProfile& prof);
    static bool probe_endpoint_tcp_fast(const std::string& endpoint, int timeout_ms, std::string& host_port_out);
    void refresh_local_profile_readiness();
    static std::string short_model_pane_name(const std::string& model_id);
    static std::string badge_for_model(const std::string& model_id, wh::ProfileKind pk, bool vision_hint = false);
    void refresh_model_picker_items(bool probe_remote);
    bool handle_dashboard_command(const std::string& active_pid, const std::string& trimmed,
                                  const std::string& rest, wh::AgentEngine* eng);
    void wire_model_callbacks();
    void wire_integration_callbacks();
    void sync_warpgrid_telemetry(wh::tui::WorkbenchState& st);

    // tui_wiring_collie.cpp
    std::string resolve_collie_socket_path() const;
    bool should_enable_collie() const;
    void init_collie();
    void drain_collie_prompts(wh::tui::WorkbenchState& st);

    // tui_wiring_callbacks.cpp
    void run_terminal_pane_command(const std::string& pid, const std::string& text, bool from_remote);
    static wh::IsolatedProcessResult run_terminal_process(const std::string& cmd, const std::string& cwd,
                                                          const std::string& oldpwd);
    void finish_terminal_pane_command(const std::string& pid, wh::IsolatedProcessResult res);
    bool change_active_directory(const std::string& target, std::string* err_out = nullptr);
    void wire_callbacks();
};

} // namespace wh::cli
