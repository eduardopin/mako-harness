#pragma once
// TuiApp: Visual Studio-style interactive & headless terminal IDE controller (warp-tui v2)
// wiring Terminal + Screen + WorkbenchState + Spaces/Panes + Customizable Layout callbacks.
// Zero external dependencies, pure C++20.

#include "screen.hpp"
#include "themes.hpp"
#include "widgets.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace wh::tui {

class TuiApp {
public:
    // Clean integration callbacks (no coupling to libharness / SpaceManager internals)
    std::function<void(const std::string& prompt)>                       on_submit_prompt;
    std::function<void(const std::string& path, int hunk)>               on_accept_hunk;
    std::function<void(const std::string& path, int hunk)>               on_reject_hunk;
    std::function<void(const std::string& label)>                        on_create_checkpoint;
    std::function<void(uint32_t checkpoint_id)>                          on_restore_checkpoint;
    std::function<void(int step_index)>                                  on_toggle_step;
    std::function<void()>                                                on_clear_steps;
    std::function<void()>                                                on_manual_handoff;
    std::function<void(WorkbenchState& state)>                           on_poll_tick;

    // v2 Multi-Space/Pane & Customizable Layout callbacks
    std::function<void(const std::string& pane_id)>                      on_select_pane;
    std::function<void(const std::string& space_id)>                     on_toggle_space;
    std::function<void(const std::string& space_id)>                     on_new_pane;
    std::function<void(const std::string& pane_id)>                      on_close_pane;
    std::function<void(const std::string& theme, const LayoutConfig&)>   on_save_layout;
    std::function<void()>                                                on_cycle_profile;
    std::function<void()>                                                on_run_insights;

    // v2.3 On-Demand AgentCenter Mini, Setup & Connections, and MCP Integration callbacks
    std::function<void(bool open)>                                       on_toggle_agentcenter;
    std::function<void(const std::string& profile_id)>                   on_set_default_profile;
    std::function<void(const std::string& profile_id)>                   on_assign_pane_profile;
    std::function<void(const std::string& profile_id)>                   on_assign_space_profile;
    std::function<void()>                                                on_rediscover_connections;
    std::function<void(const std::string& integration_id)>               on_toggle_integration;
    std::function<void()>                                                on_mcp_connect_all;
    std::function<void(const std::string& server_name)>                  on_mcp_assist_server;

    // R1 Universal Paste / Drag-and-Drop & System Clipboard (Ctrl+V / Auto-Copy) callbacks
    std::function<void(const PasteParseResult& result)>                  on_paste_or_drop;
    std::function<ClipboardData(const std::string& save_dir)>            on_ctrl_v;
    std::function<bool(const std::string& utf8)>                         on_copy_to_clipboard;

    // A2 Quick-Pane Presets, Open / New Project Modal & AgenFK Board callbacks
    std::function<void(const std::string& space_id, const std::string& pane_preset)>                  on_new_pane_with_kind;
    std::function<void(const std::string& path, bool git_init, const std::string& agenfk_project_id)> on_open_or_create_project;
    std::function<void(const std::string& start_dir)>                                                 on_open_new_terminal;
    std::function<void()>                                                                             on_refresh_agenfk;
    std::function<void(const std::string& item_id)>                                                   on_work_agenfk_card;
    std::function<void(const std::string& item_id)>                                                   on_open_agenfk_ui;

    // v2.8-v3.0 Model Picker, Inline Setup (API Key / DGX Spark URL) & Sovereign Memory callbacks
    std::function<void(const std::string& profile_id, const std::string& model_id)>                   on_open_model_pane;
    std::function<void()>                                                                             on_refresh_remote_models;
    std::function<void(const std::string& profile_id, const std::string& api_key)>                    on_save_profile_api_key;
    std::function<void(const std::string& server_url)>                                                on_add_remote_server;
    std::function<void()>                                                                             on_refresh_memory;
    std::function<void(const std::string& id, bool new_pinned)>                                       on_toggle_memory_pin;
    std::function<void(const std::string& id)>                                                        on_forget_memory;
    std::function<void()>                                                                             on_consolidate_memory;

    // W6 Interactive Execution Mode, Approval Modal, Turn Cancellation & Directory Navigation callbacks
    std::function<void(int mode)>                                                                     on_change_execution_mode; // 0=PLAN, 1=MANUAL, 2=AUTO
    std::function<void(int decision)>                                                                 on_resolve_approval;      // 0=Deny, 1=AllowOnce, 2=AllowSession
    std::function<void()>                                                                             on_cancel_turn;
    std::function<void(const std::string& dir_path)>                                                  on_change_directory;

    // P1 Multiline Composer History Persistence callback
    std::function<void(const std::string& entry)>                                                     on_history_pushed;

    TuiApp() = default;

    WorkbenchState&       state()       { return state_; }
    const WorkbenchState& state() const { return state_; }
    Screen&               screen()      { return screen_; }
    const Screen&         screen() const { return screen_; }

    void set_theme(const std::string& name);
    void set_cockpit_dock(CockpitDock dock);
    void cycle_cockpit_dock();
    void set_mobile_sidebar_open(bool open);
    void toggle_mobile_sidebar();
    void set_compact_mode(bool enabled);
    void toggle_compact_mode();
    bool is_compact_active() const;
    void toggle_explorer();
    void toggle_cockpit();
    void toggle_terminal();
    void toggle_split_pane();
    void toggle_zoom();
    void toggle_copy_on_select();
    void copy_text_to_clipboard(const std::string& text, const std::string& toast_prefix = "Copiado");
    void copy_last_assistant_reply(bool code_only = false);
    void show_toast(const std::string& msg, int duration_ms = 1800);
    void clear_selection();
    void cycle_sidebar_subtab();
    void set_agentcenter_open(bool open);
    void toggle_agentcenter();
    void close_all_modals();
    void open_setup_modal();
    void open_add_server_modal();
    void open_model_picker_modal();
    void open_memory_modal();
    void open_mcp_modal();
    void open_help_modal();
    void open_project_modal();
    void open_agenfk_modal();
    void set_execution_mode(int mode);
    void cycle_execution_mode();
    void open_approval_modal(const std::string& tool, const std::string& target,
                             const std::string& reason, const std::string& mode_label = "");
    void close_approval_modal();
    bool set_dir_expanded(const std::string& dir_path, bool expand);
    bool toggle_dir(const std::string& dir_path);
    void resize_sidebar(int delta);
    void toggle_space(const std::string& space_id);
    void select_pane(const std::string& pane_id);
    void new_pane(const std::string& space_id = "");
    void new_pane_with_kind(const std::string& pane_preset, const std::string& space_id = "");
    void close_active_pane();
    void save_layout();
    void cycle_theme();
    bool remove_attachment(size_t index);
    PasteParseResult apply_paste_payload(const std::string& raw);
    bool apply_ctrl_v();
    void populate_demo_state();
    static FileDiff make_demo_diff();
    bool accept_active_hunk();
    bool reject_active_hunk();
    bool accept_all_hunks();
    bool execute_palette_command(const std::string& id);
    bool handle_event(const InputEvent& ev);
    std::string render_single_frame(int width, int height);
    std::string render_plain_snapshot(int width, int height);
    int run_interactive();

private:
    std::string resolve_target_space_id(const std::string& explicit_space_id) const;
    static void pop_utf8_char(std::string& s);
    void composer_clamp_cursor();
    void composer_sync_scroll();
    void composer_insert_text(const std::string& utf8);
    void composer_insert_newline();
    void composer_backspace();
    void composer_delete();
    void composer_move_left();
    void composer_move_right();
    void composer_move_home();
    void composer_move_end();
    bool composer_move_up();
    bool composer_move_down();
    void composer_history_prev();
    void composer_history_next();
    void composer_submit();
    bool activate_selected_space_row();
    bool activate_selected_file_row();
    void advance_next_pending_hunk(const FileDiff& diff);
    bool handle_quick_open_event(const InputEvent& ev);
    bool handle_palette_event(const InputEvent& ev);
    bool handle_setup_modal_event(const InputEvent& ev);
    bool handle_help_modal_event(const InputEvent& ev);
    void submit_new_terminal_modal(const std::string& explicit_dir = "");
    void submit_project_modal(bool git_init);
    bool handle_project_modal_event(const InputEvent& ev);
    bool handle_agenfk_modal_event(const InputEvent& ev);
    void submit_model_picker_selection();
    bool handle_model_picker_event(const InputEvent& ev);
    void toggle_selected_memory_pin();
    void forget_selected_memory();
    bool handle_memory_modal_event(const InputEvent& ev);
    bool handle_mcp_modal_event(const InputEvent& ev);
    void resolve_approval_decision(int decision);
    bool handle_approval_modal_event(const InputEvent& ev);
    void handle_left_sidebar_click(const WorkbenchLayout& L, const InputEvent& ev);
    bool handle_mouse_event(const InputEvent& ev);

    WorkbenchState  state_;
    Screen          screen_{120, 36};
    WorkbenchLayout last_layout_;
    CockpitDock     last_visible_dock_ = CockpitDock::LeftBottom;
    bool            running_ = false;
};

} // namespace wh::tui

namespace wh {
using tui::TuiApp;
} // namespace wh
