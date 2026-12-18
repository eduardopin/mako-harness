#pragma once
// Multi-Project Spaces + Drill-Down Panes Manager (Herdr-style) for warp-harness.
// Pure C++20, thread-safe, zero POSIX TTY / UI dependencies.

#include "json.hpp"
#include "types.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace wh {

inline constexpr size_t kMaxPaneEvents  = 2000;
inline constexpr size_t kMaxDecidedAsks = 500;

int64_t spaces_now_ms();
std::string format_iso8601_utc(int64_t epoch_ms);
bool is_safe_collie_id(const std::string& id);
bool is_valid_wire_id(const std::string& id);
PaneState parse_pane_state(const std::string& s);
StepStatus parse_step_status(const std::string& s);
Zone parse_zone_name(const std::string& s);
CockpitVerdict parse_verdict_name(const std::string& s);

struct PaneAskOption {
    std::string id;
    std::string label;
    std::string effect; // "" | "allow" | "allow-always" | "deny" | "cancel" (permission only)
};

struct PaneAskField {
    std::string                id;
    std::string                label;
    std::string                kind = "text"; // "text" | "choice" | "toggle"
    bool                       required = false;
    std::vector<PaneAskOption> options;
    uint32_t                   max_length = 500;
};

struct AskOutcome {
    std::string ask_id;
    std::string decided_by;    // "phone" | "program" | "timeout"
    int64_t     decided_at_ms = 0;
    std::string option_id;     // optional (permission answered by phone)
    std::string effect;        // optional ("allow" | "allow-always" | "deny" | "cancel")
};

struct PaneAsk {
    std::string                id;
    uint32_t                   revision = 1;
    std::string                kind;         // "permission" | "choice" | "text" | "form" (legacy "diff")
    std::string                tool_call_id; // stable toolCallId
    std::string                item_id;      // associated itemId
    std::string                title;
    std::string                body;         // WIRE.md Ask.reason
    std::vector<std::string>   options;      // legacy string options
    std::vector<PaneAskOption> structured_options; // WIRE.md Option[]
    bool                       multiple = false;
    std::string                placeholder;
    uint32_t                   max_length = 500;
    std::vector<PaneAskField>  fields;
    std::string                tool_name;
    std::string                tool_summary;
    std::string                tool_output;
    std::string                push_title;
    std::string                push_line;
    int64_t                    expires_at_ms = 0;
    int64_t                    created_at_ms = 0;
    bool                       cleaned = false;
    bool                       resolved = false;
    std::string                answer;
};

struct PaneEvent {
    uint64_t    seq = 0;
    std::string kind; // "user"|"reply"|"markdown"|"thinking"|"notice"|"code"|"link"|"tool"|"ask"|"ask-closed"|"state"|"settled"|"remove"
    std::string item_id;      // stable Item.id shared across partial/upsert updates
    std::string text;
    int64_t     timestamp_ms = 0;
    std::string ask_id;
    bool        partial = false;
    std::string request_id;
    std::string lang;
    std::string href;
    std::string label;
    std::string tool_name;
    std::string tool_summary;
    std::string tool_output;
    std::string tool_status;    // "running" | "done" | "failed" | "denied"
    std::string closed_by;      // "phone" | "stopped"
    std::string decided_by;     // "phone" | "program" | "timeout"
    int64_t     decided_at_ms = 0;
    int64_t     waited_ms = 0;
    std::string input_id;
    std::string settled_status; // "answered" | "unanswered"
    std::string settled_reason;
};

struct PaneSession {
    std::string              id;       // e.g. "sp1:p1", safe Collie id: [a-zA-Z0-9:_-]+
    std::string              space_id;
    std::string              name;     // human label e.g. "Q5_K Vulkan"
    std::string              title;    // current task title
    std::string              agent_kind = "warpgrid"; // warpgrid | claude | codex | pi | agy
    std::string              model_name;
    std::string              branch;
    PaneState                state = PaneState::Idle;
    uint32_t                 unread_count = 0;
    int64_t                  created_at_ms = 0;
    int64_t                  last_active_ms = 0;
    uint64_t                 turn_seq = 1;
    std::string              turn_id = "turn-1";
    std::string              session_id;
    std::string              active_input_id;
    std::string              active_request_id;
    std::vector<std::string> settled_input_ids; // bounded to newest 64 settled inputIds
    CockpitSnapshot          cockpit;
    std::vector<Message>     messages;
    std::vector<FileDiff>    pending_diffs;
    std::vector<PlanStep>    steps;
    std::vector<Checkpoint>  checkpoints;
    std::vector<std::string> terminal_logs;
    std::vector<PaneAsk>     open_asks;
    std::vector<AskOutcome>  decided_asks; // bounded to newest 500 decided asks per pane
    std::vector<PaneEvent>   events;       // bounded to newest 2000 events (Collie durable-wire limit)
    uint64_t                 next_event_seq = 1;
};

struct Space {
    std::string              id;        // e.g. "sp1"
    std::string              name;      // e.g. "warpgrid"
    std::string              tab_title; // optional override when tab renamed independently
    bool                     tab_closed = false;
    std::string              repo_path;
    std::string              branch;
    bool                     expanded = true; // controls drill-down ▾ / ▸ arrow in sidebar
    int                      modified_count = 0;
    int                      added_count = 0;
    std::vector<PaneSession> panes;
};

struct ClosedConversation {
    PaneSession pane;
    std::string space_id;
    std::string space_name;
    std::string space_repo_path;
    std::string space_branch;
    std::string tab_id;
    int64_t     ended_at_ms = 0;
};

enum class AskResolveStatus {
    Taken,
    NoSuchPane,
    TooLate,
    Decided,
    StaleRevision,
    BadOption,
    BadBody,
};

struct AskResolveResult {
    AskResolveStatus status = AskResolveStatus::TooLate;
    AskOutcome       outcome;
    PaneAsk          current_ask;
    std::string      resolved_text;
    std::string      option_id;
    std::string      effect;
};

enum class ReopenStatus {
    Ok,
    AlreadyOpen,
    NotFound,
};

struct SpacesSummary {
    uint32_t                                      total_spaces = 0;
    uint32_t                                      total_panes = 0;
    uint32_t                                      working_panes = 0;
    uint32_t                                      waiting_panes = 0;
    uint64_t                                      total_spend_30m = 0;
    std::vector<std::pair<std::string, uint64_t>> panes_by_spend_desc;
};

class SpaceManager {
public:
    SpaceManager() = default;

    uint64_t revision() const;
    void set_runtime_nonce(const std::string& nonce);

    std::string add_space(const std::string& name,
                          const std::string& repo_path,
                          const std::string& branch = "main",
                          bool expanded = true,
                          const std::string& explicit_space_id = "");
    bool remove_space(const std::string& space_id);
    bool toggle_space_expanded(const std::string& space_id);
    bool set_space_expanded(const std::string& space_id, bool expanded);
    bool rename_space(const std::string& space_id, const std::string& new_name);
    bool set_space_git_counts(const std::string& space_id,
                              int modified_count,
                              int added_count,
                              const std::string& branch = "");
    bool update_space_path(const std::string& space_id,
                           const std::string& new_repo_path,
                           const std::string& new_name = "",
                           const std::string& new_branch = "",
                           int modified_count = 0,
                           int added_count = 0);

    std::string add_pane(const std::string& space_id,
                         const std::string& name,
                         const std::string& agent_kind = "warpgrid",
                         const std::string& model_name = "",
                         const std::string& branch = "",
                         const std::string& explicit_pane_id = "");
    bool close_pane(const std::string& pane_id);
    bool rename_pane(const std::string& pane_id, const std::string& new_name);
    bool select_pane(const std::string& pane_id);

    std::string active_pane_id() const;
    std::string secondary_pane_id() const;
    bool select_secondary_pane(const std::string& pane_id);
    std::string cycle_active_pane(int delta = 1);

    bool set_pane_state(const std::string& pane_id, PaneState st);
    bool update_pane_cockpit(const std::string& pane_id, const CockpitSnapshot& snap);
    uint64_t append_pane_event(const std::string& pane_id,
                               const std::string& kind,
                               const std::string& text,
                               const std::string& ask_id = "");
    uint64_t upsert_pane_item(const std::string& pane_id,
                              const std::string& item_id,
                              const std::string& kind,
                              const std::string& text,
                              bool partial = false,
                              const std::string& request_id = "",
                              const std::string& lang = "",
                              const std::string& href = "",
                              const std::string& label = "");
    uint64_t upsert_pane_tool_item(const std::string& pane_id,
                                   const std::string& item_id,
                                   const std::string& tool_name,
                                   const std::string& summary,
                                   const std::string& status,
                                   const std::string& output = "");
    std::string open_pane_ask(const std::string& pane_id,
                              const std::string& kind,
                              const std::string& title,
                              const std::string& body,
                              const std::vector<std::string>& options);
    std::string open_pane_ask_structured(const std::string& pane_id, PaneAsk ask);
    bool answer_pane_ask(const std::string& pane_id,
                         const std::string& ask_id,
                         const std::string& answer);
    AskResolveResult resolve_pane_ask_wire(const std::string& pane_id,
                                           const std::string& ask_id,
                                           uint32_t revision,
                                           const Json& answer_json,
                                           bool allow_always_enabled,
                                           const std::string& decided_by = "phone");
    bool start_pane_turn(const std::string& pane_id,
                         const std::string& text,
                         const std::string& request_id,
                         bool steer,
                         uint64_t& out_seq,
                         std::string* out_input_id = nullptr,
                         std::string* out_turn_id = nullptr,
                         const std::string& explicit_item_id = "");
    bool activate_pane_turn(const std::string& pane_id,
                            const std::string& input_id,
                            const std::string& request_id,
                            const std::string& turn_id = "");
    bool emit_pane_settled(const std::string& pane_id,
                           const std::string& status = "answered",
                           const std::string& reason = "",
                           bool transition_to_idle = true,
                           const std::string& explicit_input_id = "",
                           const std::string& explicit_request_id = "");
    bool abort_pane_turn(const std::string& pane_id);
    bool rename_tab(const std::string& tab_id, const std::string& new_title);
    bool close_tab(const std::string& tab_id);
    void expire_overdue_asks();
    std::vector<ClosedConversation> snapshot_closed_conversations() const;
    ReopenStatus reopen_conversation(const std::string& conv_id);
    bool get_pane_events_after(const std::string& pane_id,
                               uint64_t after_seq,
                               std::vector<PaneEvent>& out,
                               uint64_t& latest_seq,
                               bool& full_resync) const;

    std::vector<Space> snapshot_spaces() const;
    std::vector<Space> snapshot_spaces_with_rev(uint64_t& out_rev,
                                                std::string* out_active_pane_id = nullptr) const;
    bool get_space(const std::string& space_id, Space& out) const;
    bool get_pane(const std::string& pane_id, PaneSession& out) const;
    bool mutate_pane(const std::string& pane_id, const std::function<void(PaneSession&)>& fn);

    SpacesSummary summarize() const;
    std::string serialize_spaces_json() const;
    bool load_spaces_json(const std::string& json_str);
    void populate_demo_spaces();

private:
    static uint64_t parse_suffix_number(const std::string& id, const std::string& prefix);
    static void trim_events_locked(PaneSession& p);
    static void record_decided_ask_locked(PaneSession& p, AskOutcome outcome);
    static void prune_resolved_asks_locked(PaneSession& p);
    static bool is_input_settled_locked(const PaneSession& p, const std::string& input_id);
    static void record_settled_input_locked(PaneSession& p, const std::string& input_id);
    static std::vector<PaneAskOption> build_structured_options(const std::string& kind,
                                                               const std::vector<std::string>& options);

    std::string next_space_id_locked();
    std::string next_pane_id_locked(const std::string& space_id);
    std::string next_ask_id_locked();
    std::string next_tool_call_id_locked();

    std::vector<Space>::iterator find_space_locked(const std::string& space_id);
    PaneSession* find_pane_locked(const std::string& pane_id);
    const PaneSession* find_pane_locked(const std::string& pane_id) const;
    std::string first_pane_id_locked() const;

    uint64_t append_event_locked(PaneSession& p,
                                 const std::string& kind,
                                 const std::string& text,
                                 const std::string& ask_id);
    uint64_t append_event_struct_locked(PaneSession& p, PaneEvent ev);
    void finalize_open_partials_locked(PaneSession& p);
    void close_open_asks_stopped_locked(PaneSession& p, const std::string& decided_by);
    bool expire_overdue_asks_pane_locked(PaneSession& p, int64_t now_ms);
    void archive_closed_pane_locked(const Space& sp, const PaneSession& p, int64_t now_ms);

    mutable std::mutex               mu_;
    uint64_t                         revision_ = 0;
    uint64_t                         next_space_num_ = 1;
    uint64_t                         next_ask_num_ = 1;
    std::map<std::string, uint64_t>  next_pane_seq_by_space_;
    std::map<std::string, PaneState> pre_ask_state_;
    std::vector<Space>               spaces_;
    std::vector<ClosedConversation>  closed_conversations_;
    std::string                      active_pane_id_;
    std::string                      secondary_pane_id_;
    std::string                      runtime_nonce_;
};

} // namespace wh
