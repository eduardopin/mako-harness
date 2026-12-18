#pragma once
// Bridges SpaceManager <-> CollieDurableServer using Collie's durable-wire v1 schema:
//   - workspaces (Spaces) + tabs + panes (with cockpit & agent metadata) + open asks + starters + belt
//   - GET /pane/:id/events?after=N&epoch=E (cursor-based + full resync on stale epoch/eviction)
//   - POST /pane/:id/{send,answer,abort,action}, POST /{rename,close}, POST /starter/:id
// Pure C++20, zero UI dependencies.

#include "harness/collie_bridge.hpp"
#include "harness/spaces.hpp"

#include <functional>
#include <string>

namespace wh {

namespace collie_detail {

std::string utf8_truncate(const std::string& s, size_t max_bytes, bool with_ellipsis = true);
std::string utf8_truncate_chars(const std::string& s, size_t max_chars, bool with_ellipsis = true);
std::string sanitize_multiline(const std::string& s);
std::string sanitize_singleline(const std::string& s);
int clamp_pct(float v);
bool has_markdown_syntax(const std::string& text);

} // namespace collie_detail

struct CollieSpaceHooks {
    // Advertise caps.steer when true (WIRE.md §7.4).
    bool supports_steer = false;
    // Optional pre-send validator (e.g., verify live PaneRuntime exists before recording turn).
    std::function<bool(const std::string& pane_id, int& err_status, Json& err_body)> validate_send_pane;
    // Optional allocator for deterministic/DB-aligned user itemId on POST /pane/:id/send.
    std::function<std::string(const std::string& pane_id)> make_user_item_id;
    // Optional callback invoked after Collie POST /pane/:id/send records the user event.
    std::function<void(const std::string& pane_id, const std::string& text)> on_remote_send;
    // Optional extended callback receiving steer + requestId.
    std::function<void(const std::string& pane_id,
                       const std::string& text,
                       bool steer,
                       const std::string& request_id)> on_remote_send_ex;
    // Optional extended callback receiving steer + requestId + allocated inputId & turnId.
    std::function<void(const std::string& pane_id,
                       const std::string& text,
                       bool steer,
                       const std::string& request_id,
                       const std::string& input_id,
                       const std::string& turn_id)> on_remote_send_turn;
    // Optional callback invoked after Collie POST /pane/:id/answer records the answer on SpaceManager.
    std::function<void(const std::string& pane_id, const std::string& ask_id, const std::string& answer)> on_remote_answer;
    // Optional extended callback receiving structured option_id + effect + resolved text.
    std::function<void(const std::string& pane_id,
                       const std::string& ask_id,
                       const std::string& option_id,
                       const std::string& effect,
                       const std::string& resolved_text)> on_remote_answer_ex;
    // Optional callback invoked after Collie POST /pane/:id/abort records the abort on SpaceManager.
    std::function<void(const std::string& pane_id)> on_remote_abort;
    // Optional callback invoked for custom actions (e.g., "handoff", "checkpoint", "repo_map", "switch_profile", "cycle_mode", "warpgrid_status").
    std::function<bool(const std::string& pane_id, const std::string& action_id, std::string& note)> on_remote_action;
};

CollieAdapter make_collie_space_adapter(SpaceManager& mgr,
                                        const std::string& host_name = "warp-harness",
                                        CollieSpaceHooks hooks = {});

} // namespace wh
