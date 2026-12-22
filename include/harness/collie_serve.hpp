#pragma once
// Pilar 2: Headless Always-On Collie Durable Agent (`mako collie-serve`).
// Exposes MAKO AgentEngine(s) + MakoStore SQLite persistence over Collie durable-wire v1
// with zero desktop TUI / TTY dependencies.

#include "harness/agent_loop.hpp"
#include "harness/collie_bridge.hpp"
#include "harness/collie_spaces_adapter.hpp"
#include "harness/profiles.hpp"
#include "harness/provider.hpp"
#include "harness/spaces.hpp"
#include "harness/types.hpp"
#include "storage/mako_store.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wh {

struct CollieWorkspaceSpec {
    std::string name;
    std::string path;
    std::string profile_id;
};

struct CollieServeOptions {
    std::string                      host_name = "mako";
    std::string                      socket_path;       // empty => COLLIE_DURABLE_SOCKET or default
    std::string                      http_bind;         // optional loopback host:port
    std::string                      bearer_token;      // required when http_bind is set
    std::string                      db_path;           // empty => $XDG_STATE_HOME/mako/mako.db
    std::string                      trace_path;        // empty => off; JSONL spans of every pane's engine
    std::vector<CollieWorkspaceSpec> workspaces;        // defaults to {base_cfg.workspace_dir}
    HarnessConfig                    base_cfg;
    bool                             auto_approve = false;
    bool                             safe_mode    = false;
    bool                             mock_mode    = false;
    int                              approval_timeout_sec = 600; // 10 minutes default
    // Optional provider factory override (e.g. MockProvider for deterministic tests).
    std::function<std::shared_ptr<LlmProvider>(const HarnessConfig&)> provider_factory;
    // Optional external ProfileManager (non-owning). If null, host owns a local ProfileManager.
    ProfileManager*                  profile_mgr = nullptr;
};

class CollieHeadlessHost {
public:
    explicit CollieHeadlessHost(CollieServeOptions opts);
    ~CollieHeadlessHost();

    CollieHeadlessHost(const CollieHeadlessHost&)            = delete;
    CollieHeadlessHost& operator=(const CollieHeadlessHost&) = delete;

    // Initializes SQLite store, Spaces, deterministic panes + AgentEngines, restores latest turns,
    // binds CollieDurableServer, and marks ready=true only after layout is complete.
    bool start(std::string& err_out);

    // Clean shutdown: stops CollieDurableServer (unlinks socket), cancels all turns,
    // wakes blocked approval waiters with Deny, joins worker threads, closes MakoStore.
    void stop();

    bool running() const;
    const std::string& bound_address() const { return bound_address_; }
    const std::string& server_epoch() const { return server_.epoch(); }
    const std::string& db_path() const { return resolved_db_path_; }
    SpaceManager& space_manager() { return space_mgr_; }
    const SpaceManager& space_manager() const { return space_mgr_; }
    storage::MakoStore& store() { return store_; }
    std::vector<std::string> initial_pane_ids() const;
    std::string startup_summary() const;

    static std::string resolve_default_socket_path(const std::string& explicit_path = "");
    static std::string resolve_default_db_path(const std::string& explicit_path,
                                               const std::string& fallback_workspace);
    static std::string make_space_slug(const std::string& name);
    static std::string canonical_path_hash8(const std::string& workspace_path);
    static std::string make_canonical_space_id(const std::string& name, const std::string& workspace_path);
    static std::string make_canonical_pane_id(const std::string& name, const std::string& workspace_path);

private:
    struct QueuedTurn {
        std::string                        text;
        bool                               steer = false;
        std::string                        request_id;
        std::string                        input_id;
        std::string                        turn_id;
        std::shared_ptr<std::atomic<bool>> cancel_token;
    };

    struct PaneRuntime {
        std::string                        pane_id;
        std::string                        space_id;
        std::string                        workspace_dir;
        std::string                        profile_id;
        std::string                        branch;
        std::unique_ptr<AgentEngine>       engine;
        std::mutex                         engine_mu;

        std::mutex                         queue_mu;
        std::condition_variable            queue_cv;
        std::deque<QueuedTurn>             queue;
        std::shared_ptr<std::atomic<bool>> active_cancel; // guarded by queue_mu
        std::atomic<bool>                  stop_worker{false};
        std::atomic<bool>                  worker_exited{false};
        std::atomic<bool>                  turn_active{false};
        std::thread                        worker;

        std::mutex                         approval_mu;
        std::condition_variable            approval_cv;
        bool                               approval_pending = false;
        bool                               approval_resolved = false;
        std::string                        pending_ask_id;
        ApprovalDecision                   approval_decision = ApprovalDecision::Deny;

        std::string                        last_store_turn_id;
        std::atomic<uint64_t>              item_seq{0};
        std::atomic<uint64_t>              approval_seq{0};
    };

    std::shared_ptr<PaneRuntime> find_pane_runtime(const std::string& pane_id) const;
    std::shared_ptr<PaneRuntime> create_pane_runtime(const std::string& space_id,
                                                     const std::string& pane_id,
                                                     const std::string& workspace_dir,
                                                     const std::string& profile_id,
                                                     const std::string& branch,
                                                     bool restore_from_store,
                                                     bool replay_events_to_space);
    void signal_pane_runtime_stop(const std::shared_ptr<PaneRuntime>& rt);
    void retire_pane_runtime_async(const std::string& pane_id);
    void reap_exited_runtimes();
    void worker_loop(const std::shared_ptr<PaneRuntime>& rt);
    void run_one_turn(const std::shared_ptr<PaneRuntime>& rt, const QueuedTurn& turn);
    void enrich_and_push_cockpit(const std::shared_ptr<PaneRuntime>& rt, CockpitSnapshot snap);

    bool handle_remote_action(const std::string& pane_id,
                              const std::string& action_id,
                              std::string& note);
    bool handle_starter(const std::string& starter_id,
                        Json& out,
                        int& err_status,
                        Json& err_body);
    bool handle_close(const std::string& kind,
                      const std::string& target_id,
                      int& err_status,
                      Json& err_body);
    bool handle_list_conversations(const std::string& after_cursor,
                                   uint32_t limit,
                                   Json& out,
                                   int& err_status,
                                   Json& err_body);
    bool handle_get_conversation_items(const std::string& conv_id,
                                       const std::string& after_cursor,
                                       uint32_t limit,
                                       Json& out,
                                       int& err_status,
                                       Json& err_body);
    bool handle_reopen(const std::string& conv_id,
                       int& err_status,
                       Json& err_body);

    CollieServeOptions                             opts_;
    std::unique_ptr<ProfileManager>                owned_profile_mgr_;
    ProfileManager*                                profile_mgr_ = nullptr;
    SpaceManager                                   space_mgr_;
    storage::MakoStore                             store_;
    CollieDurableServer                            server_;
    CollieAdapter                                  base_space_adapter_;
    std::string                                    bound_address_;
    std::string                                    resolved_db_path_;
    std::string                                    primary_model_name_;
    std::string                                    runtime_nonce_;
    std::vector<std::string>                       initial_pane_ids_;
    std::map<std::string, std::string>             space_profile_by_id_;

    std::mutex                                     lifecycle_mu_;
    mutable std::mutex                             panes_mu_;
    std::map<std::string, std::shared_ptr<PaneRuntime>> panes_by_id_;
    std::vector<std::shared_ptr<PaneRuntime>>      retired_runtimes_;
    std::atomic<uint64_t>                          global_item_seq_{0};
    std::atomic<uint64_t>                          starter_seq_{1};
    std::atomic<bool>                              started_{false};
    std::atomic<bool>                              stopping_{false};
};

} // namespace wh
