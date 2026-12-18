#pragma once
// Visual Studio-style multi-panel workbench widgets for warp-tui v2.
// Multi-Space/Pane drill-down sidebar, Bottom-Left Cockpit default,
// AgentCenter metrics, Linux MachineHealth, Collie status, and customizable layouts.
// Depends ONLY on harness/types.hpp, tui/themes.hpp, and tui/screen.hpp.

#include "../harness/clipboard_drop.hpp"
#include "../harness/types.hpp"
#include "screen.hpp"
#include "themes.hpp"

#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace wh::tui {

// ---------------------------------------------------------------------------
// Data Structures
// ---------------------------------------------------------------------------

struct ExplorerEntry {
    std::string path;
    std::string display;
    bool is_dir = false;
    int  depth  = 0;
    char git_badge = ' '; // 'M', 'A', '?', ' '
    bool expanded = true;
};

struct PaneView {
    std::string id;
    std::string space_id;
    std::string name;
    std::string title;
    std::string agent_kind;
    std::string model_name;
    std::string branch;
    PaneState   state       = PaneState::Idle;
    uint32_t    unread      = 0;
    uint64_t    spend_30m   = 0;
    float       eff_ctx_pct = 0.0f;
};

using PaneSummaryView = PaneView;

struct SpaceView {
    std::string id;
    std::string name;
    std::string repo_path;
    std::string branch;
    bool        expanded = true;
    int         modified = 0;
    int         added    = 0;
    std::vector<PaneView> panes;
};

struct SpaceTreeItem {
    bool        is_space  = true;
    int         space_idx = 0;
    int         pane_idx  = -1; // -1 for space rows
    std::string space_id;
    std::string pane_id;
};

struct PaletteCommand {
    std::string id;
    std::string label;
    std::string shortcut;
    std::string category;
};

struct ProjectCandidate {
    std::string name;
    std::string path;
    std::string source;     // "dir" | "agenfk"
    std::string agenfk_id;
};

struct AgenFkCardView {
    std::string id;
    std::string short_id;
    std::string type;       // "EPIC" | "STORY" | "TASK" | "BUG"
    std::string title;
    std::string status;     // "TODO" | "IN_PROGRESS" | "REVIEW" | "TEST" | "DONE" | "BLOCKED"
    std::string branch;
};

struct ModelPickerItem {
    std::string profile_id;
    std::string provider_label;
    std::string model_id;
    std::string badge;      // "TEXT"|"VISION"|"IMG"|"VID"|"CLI"
    bool        ready = false;
    uint32_t    context_length = 0;
};

struct MemoryItemView {
    std::string id;
    std::string scope;      // "GLOBAL"|"PROJ"
    std::string category;
    std::string title;
    std::string content;
    bool        pinned = false;
    std::string source_model;
};

struct LiveActivityState {
    bool        active          = false;
    std::string phase;          // "conectando" | "pensando" | "gerando" | "tool" | "aguardando aprovacao"
    std::string active_tool;
    std::string phase_detail;   // shown verbatim after the phase, e.g. "(812 tok · 3.1 KB)"
    uint64_t    live_tokens     = 0;
    uint64_t    uncommitted_tokens = 0; // streamed this round, not yet in the engine's session totals
    float       live_tok_s      = 0.0f;
    double      elapsed_sec     = 0.0;  // whole turn
    double      round_sec       = 0.0;  // current LLM round (0 = unknown)
    uint32_t    anim_frame      = 0;
    std::string streaming_reasoning; // tail of live thinking text
    std::string streaming_content;   // live streamed assistant answer
};

// Server-side view of the active slot, used when the stream itself is silent (prefill, tool JSON).
struct LiveSlotStats {
    bool        active          = false;
    std::string parse_mode;
    uint64_t    pos             = 0;
    uint64_t    generated       = 0;
    uint64_t    cached_tokens   = 0;
    uint64_t    tool_buf_bytes  = 0;
    float       decode_tok_s    = 0.0f;
};

// Overrides phase/detail while the server prefills or writes a tool call the client cannot see yet.
void apply_live_slot_stats(LiveActivityState& live, const LiveSlotStats& slot);

struct ApprovalModalState {
    bool        visible = false;
    std::string tool_name;
    std::string target;
    std::string reason;
    std::string mode_label;
    int         selected = 0; // 0 = AllowOnce, 1 = AllowSession, 2 = Deny
};

struct ComposerCursorPos {
    int    line        = 0; // 0-based logical line index
    int    col_bytes   = 0; // byte offset from start of current logical line
    int    col_cols    = 0; // display column offset from start of current logical line
    size_t line_start  = 0; // byte offset of start of current logical line
    size_t line_end    = 0; // byte offset of '\n' or text.size()
    int    total_lines = 1; // total logical lines (>= 1)
};

struct ComposerState {
    static constexpr size_t kMaxHistory      = 200u;
    static constexpr int    kMaxVisibleLines = 6;

    std::vector<std::string> history;        // oldest..newest, max kMaxHistory, consecutive deduped
    int                      history_idx = -1; // -1 = editing live draft; 0..size()-1 = recalled entry
    std::string              draft_stash;    // unsent draft preserved during Up/Down history recall
    int                      scroll_line = 0;  // top visible logical line when > kMaxVisibleLines
    bool                     esc_meta_armed = false; // legacy ESC+\r or ESC+\n Alt+Enter fallback
    int64_t                  esc_meta_ts_ms = 0;     // steady_clock ms timestamp (expires after 150ms)

    void push_history(const std::string& entry);
    static std::string escape_history_entry(const std::string& raw);
    static std::string unescape_history_entry(const std::string& escaped);
    bool load_history_file(const std::string& path);
    bool save_history_file(const std::string& path) const;
};

inline const char* execution_mode_label(int m) {
    switch (m) {
        case 0:  return "PLAN";
        case 2:  return "AUTO";
        default: return "MANUAL";
    }
}

struct Rect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;

    bool empty() const { return w <= 0 || h <= 0; }
    bool contains(int px, int py) const {
        return px >= x && px < x + w && py >= y && py < y + h;
    }
};

inline bool is_mobile_viewport(int w, int h) { return w < 72 || h < 20; }
inline bool is_compact_viewport(int w) { return w < 80; }
inline bool is_effective_compact(int w, const LayoutConfig& layout) {
    return layout.compact_mode || is_compact_viewport(w);
}

// Draggable vertical scrollbar of a chat pane, as last drawn. Empty track = no bar.
struct ChatScrollbar {
    Rect track;          // 1 column, as tall as the visible text
    int  max_scroll = 0; // largest useful chat_scroll (0 = latest line at the bottom)
    int  thumb_y    = 0; // absolute row of the thumb's first cell
    int  thumb_h    = 0;

    bool empty() const { return track.empty(); }
    // chat_scroll that puts the thumb's first cell at absolute row `y` (clamped to the track).
    int scroll_for_thumb_y(int y) const;
};

struct WorkbenchLayout {
    Rect header;
    Rect statusbar;
    Rect left;
    Rect center_top;
    Rect center_bottom;
    Rect right;
    bool bottom_is_full_drawer = false;
    int left_divider_x   = -1;
    int right_divider_x  = -1;
    int bottom_divider_y = -1;

    // v2 sub-rects for Spaces/Panes tree, tabbed sidebar, split panes & docked Cockpit
    Rect left_spaces;
    Rect left_subtab_hdr;
    Rect left_subtab_body;
    Rect left_cockpit;

    Rect center_primary;
    Rect center_secondary;
    int  split_divider_x = -1;

    // Filled by render_workbench() (needs the wrapped text), not by compute_layout()
    ChatScrollbar primary_scrollbar;
    ChatScrollbar secondary_scrollbar;

    Rect bottom_cockpit;
    CockpitDock effective_cockpit_dock = CockpitDock::LeftBottom;

    // v2.3 interactive rects & internal draggable dividers
    Rect left_collapse_btn;        // [◂] button in left sidebar header
    Rect left_new_project_btn;     // [+ Novo] button in PROJETOS sidebar header
    Rect quick_pane_bar;           // 1-row quick-pane bar below project tree
    Rect quick_pane_btns[4];       // +Term, +Claude, +Codex, +Gemini
    Rect left_btn_model;           // +Modelo button in PROJETOS quick-pane bar
    Rect left_toggle_rect;         // 2-col ▸ rail when left sidebar is collapsed
    Rect right_toggle_rect;        // 2-col ◂/▸ rail on far right edge (always visible)
    Rect right_agentcenter;        // on-demand AgentCenter Mini drawer
    Rect agentcenter_close_btn;    // [▸] button in AgentCenter Mini header
    Rect ac_handoff_rect;          // clickable [h] Handoff action in AgentCenter Mini
    Rect ac_refresh_rect;          // clickable [r] Refresh action in AgentCenter Mini
    Rect ac_close_footer_rect;     // clickable [▸] Fechar action in AgentCenter Mini

    Rect top_memory_badge;         // clickable [Mem] Sovereign Memory badge in header
    Rect header_model_rect;        // clickable [Modelo: ...] pill in header -> opens Model Picker
    Rect header_agenfk_rect;       // clickable [📋 FK] badge in header
    Rect header_mcp_rect;          // clickable [MCP:N] connectors badge in header
    Rect header_profile_rect;      // clickable [Perfil: ...] badge in header
    Rect header_setup_rect;        // clickable [⚙ Setup] button in header
    Rect header_help_rect;         // clickable [?] button in header

    Rect left_subtab_rects[4];     // clickable FILES | STEPS | CKPT | MCP tabs

    // Welcome / Quick-Start interactive card when active pane has no messages/diffs
    Rect welcome_card_rect;
    Rect welcome_btn_rects[7];     // 0:Term, 1:Claude, 2:Codex, 3:Gemini, 4:OpenProj, 5:Contas, 6:AgenFK

    int left_spaces_divider_y  = -1; // draggable Spaces vs Files divider
    int left_cockpit_divider_y = -1; // draggable Bottom-Left Cockpit divider

    // R1 Drag-and-drop & Ctrl+V removable attachment chip bar
    Rect              attachment_bar_rect;
    std::vector<Rect> attachment_chip_rects;

    // M2 Responsive Mobile/Termux viewport state & Pilar 3 Narrow/Herdr Compact Mode
    bool mobile_mode                = false;
    bool effective_compact          = false; // true whenever width < 80 || layout.compact_mode
    bool linear_compact             = false; // true for pure 100%-width single-column compact mode (--compact or 72..79 cols)
    bool mobile_sidebar_overlay     = false;
    bool mobile_agentcenter_overlay = false;

    // W6 Interactive Mode Pill & Permission / Approval Modal hit rects
    Rect hdr_btn_mode;
    Rect prompt_mode_rect;
    Rect approval_modal_rect;
    Rect approval_btn_rects[3];

    // P1 Multiline Composer interior rect (1..6 visible lines)
    Rect composer_rect;
};

struct WorkbenchState {
    std::string repo_name   = "warp-harness";
    std::string branch      = "main";
    std::string model_label = "local-slm";
    std::string smol_label;

    // Customizable layout configuration (Cockpit in bottom-left sidebar by default)
    LayoutConfig layout;

    // Synced mirrors kept for clean backward compatibility
    bool show_left_sidebar   = true;
    bool show_right_cockpit  = false;
    bool show_bottom_drawer  = true;
    bool mobile_sidebar_open = false;

    int left_width    = 34;
    int right_width   = 30;
    int bottom_height = 5;
    float split_ratio = 0.5f;

    // 0 = Sidebar (Spaces/Explorer), 1 = Chat/Diff, 2 = Cockpit/AgentCenter, 3 = Terminal/Input
    int focused_pane = 1;
    // Inside sidebar (focused_pane == 0): 0 = Spaces tree, 1 = Subtab list (Files/Steps/Ckpt/MCP)
    int sidebar_focus_section = 0;

    // Herdr-style multi-project Spaces & Panes
    std::vector<SpaceView> spaces;
    std::string active_pane_id;
    std::string secondary_pane_id;
    int         selected_space_row = 0;
    int         space_tree_scroll  = 0;
    int         sidebar_subtab     = 0; // 0 = Files, 1 = Steps, 2 = Checkpoints, 3 = MCP

    std::vector<ExplorerEntry> files;
    std::set<std::string>      collapsed_dirs;
    int selected_file_idx = 0;
    int explorer_scroll   = 0;

    std::vector<PlanStep>   steps;
    int                     selected_step_idx       = 0;
    int                     steps_scroll            = 0;
    std::vector<Checkpoint> checkpoints;
    int                     selected_ckpt_idx       = 0; // 0 = [+ Novo Checkpoint], 1..N = checkpoints newest-first
    int                     ckpt_scroll             = 0;
    uint32_t                pending_restore_ckpt_id = 0; // armed for 2nd-click/Enter restore confirmation

    // v2.3 Multi-Account Profiles, Integrations & On-Demand Insights
    std::vector<AccountProfile>   available_profiles;
    std::string                   default_profile_id;
    std::vector<IntegrationEntry> integrations;
    std::vector<InsightFinding>   insights;
    int                           mcp_scroll = 0;

    std::vector<Message> messages;
    int chat_scroll = 0; // lines scrolled up from bottom (0 = latest)

    // Secondary split pane content (PaneSplitMode::SplitVertical)
    std::vector<Message> secondary_messages;
    std::string          secondary_pane_title;
    int                  secondary_chat_scroll = 0;

    std::vector<FileDiff> pending_diffs;
    int active_diff_idx = 0;
    int active_hunk_idx = 0;

    std::vector<std::string> terminal_logs;
    int terminal_scroll = 0;

    std::string   input_buffer;
    size_t        input_cursor = 0;
    ComposerState composer;

    // R1 Pending attachments (drag-and-drop files/images/dirs/snippets/URLs & Ctrl+V)
    std::vector<Attachment> pending_attachments;
    std::string             workspace_dir = ".";
    std::string             harness_dir   = ".harness";
    std::string             git_remote_label;

    // W6 Live Activity, Pac-Man Animation, Execution Mode, Gamification & Approval Modal
    LiveActivityState  live;
    float              last_tok_s       = 0.0f;
    uint64_t           last_turn_tokens = 0;
    int                execution_mode   = 1; // 0 = PLAN, 1 = MANUAL, 2 = AUTO
    ApprovalModalState approval;
    std::string        gamification_badge;
    std::string        supervisor_alert;

    CockpitSnapshot cockpit;
    Theme           theme = get_theme("dark+");

    // Modal overlays
    bool        quick_open_visible = false;
    std::string quick_open_query;
    int         quick_open_sel = 0;

    bool        palette_visible = false;
    std::string palette_query;
    int         palette_sel = 0;

    bool        setup_modal_visible = false;
    int         setup_modal_sel     = 0;
    bool        help_modal_visible  = false;

    // A2 Open / New Project modal & AgenFK Board modal state
    using ProjectCandidate = wh::tui::ProjectCandidate;
    using AgenFkCardView   = wh::tui::AgenFkCardView;

    std::vector<ProjectCandidate> project_candidates;
    bool                          project_modal_visible = false;
    int                           project_modal_sel     = 0;
    std::string                   project_path_input;

    std::string                 agenfk_project_name;
    std::string                 agenfk_project_id;
    std::vector<AgenFkCardView> agenfk_cards;
    bool                        agenfk_modal_visible = false;
    int                         agenfk_modal_sel     = 0;

    // v2.8-v3.0 Model Picker Modal, Sovereign Memory Modal & Inline Setup Input
    using ModelPickerItem = wh::tui::ModelPickerItem;
    using MemoryItemView  = wh::tui::MemoryItemView;

    bool                         model_picker_visible = false;
    std::string                  model_picker_query;
    int                          model_picker_sel = 0;
    std::vector<ModelPickerItem> model_picker_items;

    bool                         memory_modal_visible = false;
    std::string                  memory_modal_query;
    int                          memory_modal_sel = 0;
    std::vector<MemoryItemView>  memory_items;
    size_t                       memory_global_count  = 0;
    size_t                       memory_project_count = 0;

    // Interactive MCP Manager Modal (/mcp or F7)
    bool                         mcp_modal_visible = false;
    std::string                  mcp_modal_query;
    int                          mcp_modal_sel = 0;

    // Inline Setup Input (for F4 [k] API Key and [a] + DGX Spark URL):
    // 0 = none, 1 = api_key, 2 = add_server_url
    int         setup_input_mode = 0;
    std::string setup_input_buffer;
    std::string setup_input_target_profile;

    // Transient status notification & drag state
    std::string status_flash;
    int64_t     last_ctrl_c_ms = 0; // double-Ctrl+C quit timestamp (steady_clock ms)
    float       auto_handoff_pct = 75.0f;
    bool        dragging_left_divider    = false;
    bool        dragging_right_divider   = false;
    bool        dragging_bottom_divider  = false;
    bool        dragging_spaces_divider  = false;
    bool        dragging_cockpit_divider = false;
    bool        dragging_split_divider   = false;

    enum class ScrollbarDrag { None, Primary, Secondary };
    ScrollbarDrag dragging_scrollbar = ScrollbarDrag::None;
    int           scrollbar_grab_dy  = 0; // row inside the thumb where the mouse grabbed it
    int           scrollbar_last_y   = 0;

    // Herdr-style auto-copy text selection, clipboard toast, and pane zoom
    struct TextSelection {
        bool    active        = false;
        bool    dragging      = false;
        bool    has_moved     = false;
        int     anchor_x      = 0;
        int     anchor_y      = 0;
        int     end_x         = 0;
        int     end_y         = 0;
        Rect    bounds        = {};
        int64_t last_click_ms = 0;
        int     last_click_x  = -1;
        int     last_click_y  = -1;
        int     click_streak  = 0;
    };
    TextSelection selection;
    bool          copy_on_select        = true;  // Herdr default: release mouse -> auto-copy!
    bool          pane_zoomed           = false; // Herdr Alt+Z / /zoom pane fullscreen focus
    bool          pre_zoom_sidebar      = true;
    bool          pre_zoom_agentcenter  = false;
    std::string   toast_text;
    int64_t       toast_expires_ms      = 0;
    std::string   pending_osc52_payload;         // emitted via OSC 52 in run_interactive()
    std::string   last_copied_text;

    void sync_from_layout();
};

// ---------------------------------------------------------------------------
// Widget Helpers, Layout & Render Declarations
// ---------------------------------------------------------------------------

std::string normalize_dir_path(const std::string& p);
bool is_dir_collapsed(const WorkbenchState& st, const std::string& dir_path);
int count_hidden_descendants(const WorkbenchState& st, const std::string& dir_path);
std::vector<int> visible_file_indices(const WorkbenchState& st);
std::vector<SpaceTreeItem> flatten_space_tree(const std::vector<SpaceView>& spaces);
int fuzzy_score(const std::string& query, const std::string& candidate);
std::vector<PaletteCommand> default_palette_commands();
std::vector<int> filter_project_candidates(const WorkbenchState& st);
std::vector<int> filter_model_picker_items(const WorkbenchState& st);
bool has_exact_model_picker_match(const WorkbenchState& st);
std::vector<int> filter_memory_items(const WorkbenchState& st);
std::vector<int> filter_quick_open(const WorkbenchState& st);
std::vector<PaletteCommand> filter_palette_commands(const std::string& query);
std::string format_tokens_compact(uint64_t tok);
std::string format_tokens_tight(uint64_t tok);
std::string format_pacman_track(uint32_t frame, int track_len = 10);
std::string format_mode_pill(int mode, int max_w);
std::string shorten_workspace_dir(const std::string& dir);
std::string render_progress_bar(float pct, int bar_width);

// Full-width bar of `w` cells with the label written inside it. Filled cells use fill_bg/fill_fg.
void draw_labeled_bar(Screen& scr, int x, int y, int w, float pct, const std::string& label_inside,
                      Rgb fill_bg, Rgb fill_fg, Rgb track_bg, Rgb track_fg);
// TOT bar: session tokens (prompt incl. cache + output), compute share, and a log-scale fill.
std::string format_session_total_label(const CockpitSnapshot& c, int max_w);
float session_total_fill_pct(uint64_t total_tokens);
std::string render_sparkline(const std::vector<float>& vals, int max_width);
Rgb zone_color(Zone z, const Theme& t);
Rgb verdict_color(CockpitVerdict v, const Theme& t);
std::string format_verdict_badge(const CockpitSnapshot& c);
std::string format_machine_health(const MachineHealth& m, Rgb& psi_fg, const Theme& t);
std::vector<std::string> wrap_text(const std::string& text, int max_w);
int count_composer_lines(const std::string& text);
int compute_composer_visible_lines(const std::string& text, int max_lines = ComposerState::kMaxVisibleLines);
ComposerCursorPos compute_composer_cursor_pos(const std::string& text, size_t cursor);
size_t utf8_prev_char_pos(const std::string& text, size_t pos);
size_t utf8_next_char_pos(const std::string& text, size_t pos);
void quick_pane_button_labels(int bar_w, std::string out[5], int& gap);
void welcome_button_labels(int inner_w, std::string row1[4], int& gap1,
                                  std::string row2[3], int& gap2);
WorkbenchLayout compute_layout(int w, int h, const WorkbenchState& st);
void render_header(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L);
void render_left_rail(Screen& scr, const WorkbenchState& st, const Rect& r);
void render_right_rail(Screen& scr, const WorkbenchState& st, const Rect& r);
void render_left_bottom_cockpit(Screen& scr, const WorkbenchState& st, const Rect& r);
void render_left_sidebar(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L);
ChatScrollbar compute_chat_scrollbar(int total_lines, int chat_scroll, const Rect& track);
ChatScrollbar render_message_stream(Screen& scr, const Theme& t, const std::vector<Message>& messages,
                                  int chat_scroll, int ix, int iy, int iw, int ih,
                                  bool scrollbar_active = false);
void render_welcome_card(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L);
ChatScrollbar render_center_chat_diff(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L);
ChatScrollbar render_secondary_pane(Screen& scr, const WorkbenchState& st, const Rect& r);
void render_right_cockpit(Screen& scr, const WorkbenchState& st, const Rect& r);
void render_bottom_cockpit_strip(Screen& scr, const WorkbenchState& st, const Rect& r);
void render_bottom_drawer(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L);
void render_statusbar(Screen& scr, const WorkbenchState& st, const Rect& r,
                      bool mobile_mode = false, bool linear_compact = false);
void render_quick_open_modal(Screen& scr, const WorkbenchState& st);
void render_palette_modal(Screen& scr, const WorkbenchState& st);
void render_agentcenter_mini(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L);
Rect compute_setup_modal_rect(int W, int H);
Rect compute_help_modal_rect(int W, int H);
Rect compute_project_modal_rect(int W, int H);
Rect compute_agenfk_modal_rect(int W, int H);
Rect compute_model_picker_modal_rect(int W, int H);
Rect compute_memory_modal_rect(int W, int H);
Rect compute_approval_modal_rect(int W, int H);
void compute_approval_button_rects(const Rect& mr, Rect out_btns[3]);
void render_setup_modal(Screen& scr, const WorkbenchState& st);
void render_help_modal(Screen& scr, const WorkbenchState& st);
void render_project_modal(Screen& scr, const WorkbenchState& st);
void render_agenfk_modal(Screen& scr, const WorkbenchState& st);
std::string format_ctx_short(uint32_t ctx);
void render_model_picker_modal(Screen& scr, const WorkbenchState& st);
void render_memory_modal(Screen& scr, const WorkbenchState& st);
std::vector<int> filter_mcp_integrations(const WorkbenchState& st);
Rect compute_mcp_modal_rect(int W, int H);
void render_mcp_modal(Screen& scr, const WorkbenchState& st);
void render_approval_modal(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L);
WorkbenchLayout render_workbench(Screen& scr, const WorkbenchState& st);

} // namespace wh::tui

namespace wh {
using tui::ExplorerEntry;
using tui::PaneView;
using tui::PaneSummaryView;
using tui::SpaceView;
using tui::SpaceTreeItem;
using tui::PaletteCommand;
using tui::ProjectCandidate;
using tui::AgenFkCardView;
using tui::ModelPickerItem;
using tui::MemoryItemView;
using tui::LiveActivityState;
using tui::ApprovalModalState;
using tui::ComposerCursorPos;
using tui::ComposerState;
using tui::execution_mode_label;
using tui::count_composer_lines;
using tui::compute_composer_visible_lines;
using tui::compute_composer_cursor_pos;
using tui::Rect;
using tui::WorkbenchLayout;
using tui::WorkbenchState;
using tui::normalize_dir_path;
using tui::is_dir_collapsed;
using tui::count_hidden_descendants;
using tui::visible_file_indices;
using tui::flatten_space_tree;
using tui::fuzzy_score;
using tui::default_palette_commands;
using tui::filter_quick_open;
using tui::filter_palette_commands;
using tui::filter_project_candidates;
using tui::filter_model_picker_items;
using tui::has_exact_model_picker_match;
using tui::filter_memory_items;
using tui::filter_mcp_integrations;
using tui::compute_mcp_modal_rect;
using tui::format_tokens_compact;
using tui::format_pacman_track;
using tui::shorten_workspace_dir;
using tui::render_progress_bar;
using tui::render_sparkline;
using tui::zone_color;
using tui::verdict_color;
using tui::is_mobile_viewport;
using tui::is_compact_viewport;
using tui::is_effective_compact;
using tui::compute_setup_modal_rect;
using tui::compute_help_modal_rect;
using tui::compute_project_modal_rect;
using tui::compute_agenfk_modal_rect;
using tui::compute_model_picker_modal_rect;
using tui::compute_memory_modal_rect;
using tui::compute_approval_modal_rect;
using tui::compute_approval_button_rects;
using tui::compute_layout;
using tui::render_workbench;
} // namespace wh
