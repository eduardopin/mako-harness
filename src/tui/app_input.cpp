#include "tui/app.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>

namespace wh::tui {

namespace {

int64_t tui_steady_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

Rect inner_pane_rect(const Rect& r) {
    if (r.w > 2 && r.h > 2) return Rect{r.x + 1, r.y + 1, r.w - 2, r.h - 2};
    return r;
}

Rect selection_bounds_at(const WorkbenchLayout& L, int x, int y, int W, int H) {
    // Leave the scrollbar column out, or its glyphs end up in the copied text
    auto chat_rect = [](const Rect& pane, const ChatScrollbar& bar) {
        Rect r = inner_pane_rect(pane);
        if (!bar.empty()) r.w = std::max(1, r.w - 1);
        return r;
    };
    if (!L.center_primary.empty() && L.center_primary.contains(x, y))     return chat_rect(L.center_primary, L.primary_scrollbar);
    if (!L.center_secondary.empty() && L.center_secondary.contains(x, y)) return chat_rect(L.center_secondary, L.secondary_scrollbar);
    if (!L.center_bottom.empty() && L.center_bottom.contains(x, y))       return inner_pane_rect(L.center_bottom);
    if (!L.left_subtab_body.empty() && L.left_subtab_body.contains(x, y)) return L.left_subtab_body;
    if (!L.left_cockpit.empty() && L.left_cockpit.contains(x, y))         return L.left_cockpit;
    if (!L.right_agentcenter.empty() && L.right_agentcenter.contains(x, y)) return inner_pane_rect(L.right_agentcenter);
    if (!L.right.empty() && L.right.contains(x, y))                       return inner_pane_rect(L.right);
    return Rect{0, 0, W, H};
}

bool is_word_cell(const std::string& ch) {
    if (ch.empty() || ch == " " || ch == "\t") return false;
    if (ch.size() == 1) {
        const char c = ch[0];
        if (c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}' ||
            c == '"' || c == '\'' || c == '`' || c == ',' || c == ';' || c == '<' || c == '>') {
            return false;
        }
        return !std::isspace(static_cast<unsigned char>(c));
    }
    // Exclude box-drawing characters (U+2500..U+257F: UTF-8 0xE2 0x94..0x95 ..)
    if (ch.size() == 3 && static_cast<unsigned char>(ch[0]) == 0xE2u &&
        (static_cast<unsigned char>(ch[1]) == 0x94u || static_cast<unsigned char>(ch[1]) == 0x95u)) {
        return false;
    }
    return true;
}

} // namespace

bool TuiApp::handle_event(const InputEvent& ev) {
    if (ev.key == Key::None) return true;

    if (ev.key == Key::CtrlQ) {
        running_ = false;
        return false;
    }

    if (ev.key == Key::CtrlC) {
        // Herdr-style Ctrl+C when a manual text selection is active -> copy & clear without interrupting
        if (state_.selection.active && !state_.selection.bounds.empty()) {
            const auto& sel = state_.selection;
            std::string extracted = screen_.extract_selection_text(
                sel.anchor_x, sel.anchor_y, sel.end_x, sel.end_y,
                sel.bounds.x, sel.bounds.y, sel.bounds.w, sel.bounds.h);
            clear_selection();
            if (!extracted.empty()) {
                copy_text_to_clipboard(extracted, "Copiado");
            }
            return true;
        }
        // Smart Ctrl+C: cancel modal -> cancel live turn -> clear draft -> double-tap to quit
        if (state_.approval.visible) {
            resolve_approval_decision(0);
            return true;
        }
        if (state_.quick_open_visible || state_.palette_visible || state_.setup_modal_visible ||
            state_.help_modal_visible || state_.project_modal_visible || state_.agenfk_modal_visible ||
            state_.model_picker_visible || state_.memory_modal_visible || state_.mcp_modal_visible) {
            close_all_modals();
            state_.status_flash = "Modal fechado";
            return true;
        }
        if (state_.live.active) {
            state_.status_flash = "Cancelando turno...";
            if (on_cancel_turn) on_cancel_turn();
            return true;
        }
        if (!state_.input_buffer.empty()) {
            state_.input_buffer.clear();
            state_.input_cursor = 0;
            state_.composer.history_idx = -1;
            state_.composer.draft_stash.clear();
            state_.composer.scroll_line = 0;
            state_.status_flash = "Entrada limpa (Ctrl+C novamente ou Ctrl+Q para sair)";
            state_.last_ctrl_c_ms = tui_steady_ms();
            return true;
        }
        const int64_t now = tui_steady_ms();
        if (state_.last_ctrl_c_ms > 0 && (now - state_.last_ctrl_c_ms) <= 2000) {
            running_ = false;
            return false;
        }
        state_.last_ctrl_c_ms = now;
        state_.status_flash = "Pressione Ctrl+C novamente (ou Ctrl+Q) para sair";
        return true;
    }

    if (ev.key == Key::Resize) {
        screen_.resize(ev.width, ev.height);
        if (!is_mobile_viewport(ev.width, ev.height)) {
            state_.mobile_sidebar_open = false;
        }
        return true;
    }

    if (state_.approval.visible)      return handle_approval_modal_event(ev);
    if (state_.quick_open_visible)    return handle_quick_open_event(ev);
    if (state_.palette_visible)       return handle_palette_event(ev);
    if (state_.setup_modal_visible)   return handle_setup_modal_event(ev);
    if (state_.help_modal_visible)    return handle_help_modal_event(ev);
    if (state_.project_modal_visible) return handle_project_modal_event(ev);
    if (state_.agenfk_modal_visible)  return handle_agenfk_modal_event(ev);
    if (state_.model_picker_visible)  return handle_model_picker_event(ev);
    if (state_.memory_modal_visible)  return handle_memory_modal_event(ev);
    if (state_.mcp_modal_visible)     return handle_mcp_modal_event(ev);

    // Legacy Alt+Enter (ESC followed immediately <=150ms by \r or \n) -> insert literal newline in composer
    const int64_t now_ms = tui_steady_ms();
    const bool had_esc_meta =
        state_.composer.esc_meta_armed &&
        (state_.composer.esc_meta_ts_ms == 0 || (now_ms - state_.composer.esc_meta_ts_ms) <= 150);
    state_.composer.esc_meta_armed = false;
    state_.composer.esc_meta_ts_ms = 0;
    if (had_esc_meta && (ev.key == Key::Enter || ev.key == Key::CtrlJ)) {
        composer_insert_newline();
        return true;
    }

    // Alt+key shortcuts (e.g. Alt+M = Model Picker, Alt+1..4 = Sidebar tabs, Alt+Backspace = delete word)
    if ((ev.modifiers & MOD_ALT) != 0u) {
        if (ev.key == Key::Enter) {
            composer_insert_newline();
            return true;
        }
        if (ev.key == Key::Backspace) {
            composer_clamp_cursor();
            while (state_.input_cursor > 0 &&
                   std::isspace(static_cast<unsigned char>(state_.input_buffer[state_.input_cursor - 1]))) {
                composer_backspace();
            }
            while (state_.input_cursor > 0 &&
                   !std::isspace(static_cast<unsigned char>(state_.input_buffer[state_.input_cursor - 1]))) {
                composer_backspace();
            }
            return true;
        }
        if (ev.key == Key::Alt1) { state_.sidebar_subtab = 0; state_.status_flash = "Sidebar: Files"; return true; }
        if (ev.key == Key::Alt2) { state_.sidebar_subtab = 1; state_.status_flash = "Sidebar: Steps"; return true; }
        if (ev.key == Key::Alt3) { state_.sidebar_subtab = 2; state_.status_flash = "Sidebar: Checkpoints"; return true; }
        if (ev.key == Key::Alt4) { state_.sidebar_subtab = 3; state_.status_flash = "Sidebar: MCP"; return true; }
        if (ev.key == Key::Char && ev.text.size() == 1) {
            char c = static_cast<char>(std::tolower(static_cast<unsigned char>(ev.text[0])));
            if (c == 'm') { open_model_picker_modal(); return true; }
            if (c == 'z') { toggle_zoom(); return true; }
            if (c == 'b') {
                composer_clamp_cursor();
                while (state_.input_cursor > 0 &&
                       std::isspace(static_cast<unsigned char>(state_.input_buffer[state_.input_cursor - 1]))) {
                    composer_move_left();
                }
                while (state_.input_cursor > 0 &&
                       !std::isspace(static_cast<unsigned char>(state_.input_buffer[state_.input_cursor - 1]))) {
                    composer_move_left();
                }
                return true;
            }
            if (c == 'f') {
                composer_clamp_cursor();
                while (state_.input_cursor < state_.input_buffer.size() &&
                       !std::isspace(static_cast<unsigned char>(state_.input_buffer[state_.input_cursor]))) {
                    composer_move_right();
                }
                while (state_.input_cursor < state_.input_buffer.size() &&
                       std::isspace(static_cast<unsigned char>(state_.input_buffer[state_.input_cursor]))) {
                    composer_move_right();
                }
                return true;
            }
            // Swallow unknown Alt+letter cleanly instead of typing garbage
            return true;
        }
    }

    // Ctrl+G (0x07), Ctrl+O (0x0f), Ctrl+\ (0x1c), and Ctrl+Y (0x19) when delivered via raw Char events
    if (ev.key == Key::Char && ev.text.size() == 1) {
        unsigned char b = static_cast<unsigned char>(ev.text[0]);
        if (b == 0x07u) { cycle_cockpit_dock();    return true; }
        if (b == 0x0Fu) { composer_insert_newline(); return true; }
        if (b == 0x1Cu) { toggle_split_pane();     return true; }
        if (b == 0x19u) { open_memory_modal();     return true; }
    }

    // Quick Help overlay via '?' only when NOT actively typing in Composer (pane 3)
    if (ev.key == Key::Char && ev.text == "?" && state_.input_buffer.empty() && state_.focused_pane != 3) {
        open_help_modal();
        return true;
    }

    // Global shortcuts
    switch (ev.key) {
        case Key::CtrlB:
            toggle_explorer();
            return true;
        case Key::CtrlJ:
            if (!state_.input_buffer.empty()) {
                composer_insert_newline();
                return true;
            }
            toggle_terminal();
            return true;
        case Key::CtrlShiftC:
            if (state_.selection.active && !state_.selection.bounds.empty()) {
                const auto& sel = state_.selection;
                std::string extracted = screen_.extract_selection_text(
                    sel.anchor_x, sel.anchor_y, sel.end_x, sel.end_y,
                    sel.bounds.x, sel.bounds.y, sel.bounds.w, sel.bounds.h);
                clear_selection();
                if (!extracted.empty()) {
                    copy_text_to_clipboard(extracted, "Copiado");
                }
                return true;
            }
            toggle_cockpit();
            return true;
        case Key::CtrlL:
        case Key::F2:
            cycle_cockpit_dock();
            return true;
        case Key::F3:
            toggle_split_pane();
            return true;
        case Key::CtrlE:
            open_project_modal();
            return true;
        case Key::CtrlF:
            open_agenfk_modal();
            return true;
        case Key::F4:
            open_setup_modal();
            return true;
        case Key::F5:
            toggle_agentcenter();
            return true;
        case Key::F6:
            open_model_picker_modal();
            return true;
        case Key::F7:
            open_mcp_modal();
            return true;
        case Key::CtrlN:
            new_pane();
            return true;
        case Key::CtrlW:
            close_active_pane();
            return true;
        case Key::CtrlS:
            save_layout();
            return true;
        case Key::ShiftEnter:
        case Key::CtrlEnter:
            composer_insert_newline();
            return true;
        case Key::CtrlA:
            if (state_.focused_pane == 3 || !state_.input_buffer.empty()) {
                composer_move_home();
                return true;
            }
            break;
        case Key::CtrlU:
            if (state_.input_buffer.empty()) {
                if (on_cycle_profile) on_cycle_profile();
                return true;
            }
            composer_clamp_cursor();
            {
                const ComposerCursorPos cp = compute_composer_cursor_pos(state_.input_buffer, state_.input_cursor);
                if (state_.input_cursor > cp.line_start) {
                    state_.input_buffer.erase(cp.line_start, state_.input_cursor - cp.line_start);
                    state_.input_cursor = cp.line_start;
                    state_.composer.history_idx = -1;
                    composer_sync_scroll();
                }
            }
            return true;
        case Key::CtrlV:
            apply_ctrl_v();
            return true;
        case Key::Paste:
            apply_paste_payload(ev.text);
            return true;
        case Key::CtrlT:
            cycle_theme();
            return true;
        case Key::CtrlP:
            state_.quick_open_visible = true;
            state_.quick_open_query.clear();
            state_.quick_open_sel = 0;
            return true;
        case Key::F1:
        case Key::CtrlShiftP:
        case Key::CtrlK:
            state_.palette_visible = true;
            state_.palette_query.clear();
            state_.palette_sel = 0;
            return true;
        case Key::Tab: {
            // Cycle cleanly ONLY across visible focusable panes — never trap in sidebar or ghost pane!
            std::vector<int> panes;
            panes.push_back(3); // Composer (always primary)
            panes.push_back(1); // Chat
            const bool compact = is_effective_compact(std::max(1, screen_.width()), state_.layout);
            const bool sidebar_vis = !compact && state_.layout.show_left_sidebar && state_.show_left_sidebar;
            if (sidebar_vis) panes.push_back(0);
            const bool right_vis = state_.layout.agentcenter_open ||
                                   (state_.layout.cockpit_dock == CockpitDock::Right);
            if (right_vis) panes.push_back(2);

            auto it = std::find(panes.begin(), panes.end(), state_.focused_pane);
            if (it == panes.end()) {
                state_.focused_pane = 3;
            } else {
                size_t idx = static_cast<size_t>(it - panes.begin());
                state_.focused_pane = panes[(idx + 1) % panes.size()];
            }
            static const char* const kPaneNames[4] = {"Projetos/Arquivos", "Chat", "Cockpit", "Mensagem"};
            state_.status_flash = std::string("Foco: ") + kPaneNames[std::clamp(state_.focused_pane, 0, 3)];
            return true;
        }
        case Key::BackTab:
            cycle_execution_mode();
            return true;
        case Key::Escape:
            if (state_.selection.active) {
                clear_selection();
                state_.status_flash = "Selecao limpa";
                return true;
            }
            // The sidebar overlay covers the diff, so it closes first
            if (state_.mobile_sidebar_open) {
                set_mobile_sidebar_open(false);
                return true;
            }
            if (!state_.pending_diffs.empty()) {
                // Close/dismiss already-applied diffs (or active diff preview) cleanly with Esc
                state_.pending_diffs.erase(
                    std::remove_if(state_.pending_diffs.begin(), state_.pending_diffs.end(),
                                   [](const FileDiff& d) {
                                       if (d.applied) return true;
                                       return std::all_of(d.hunks.begin(), d.hunks.end(), [](const DiffHunk& h) {
                                           return h.decision != HunkDecision::Pending;
                                       });
                                   }),
                    state_.pending_diffs.end());
                if (!state_.pending_diffs.empty()) {
                    state_.pending_diffs.clear();
                }
                state_.active_diff_idx = 0;
                state_.active_hunk_idx = 0;
                state_.status_flash = "Painel de diff fechado";
                return true;
            }
            if (state_.layout.agentcenter_open) {
                set_agentcenter_open(false);
                return true;
            }
            if (state_.live.active) {
                state_.status_flash = "Cancelando turno...";
                if (on_cancel_turn) on_cancel_turn();
                return true;
            }
            if (state_.focused_pane != 3) {
                state_.focused_pane = 3;
                state_.status_flash = "Foco: Mensagem";
            }
            state_.composer.esc_meta_armed = true;
            state_.composer.esc_meta_ts_ms = now_ms;
            return true;
        case Key::MouseClick:
        case Key::MouseDrag:
        case Key::MouseRelease:
        case Key::MouseWheelUp:
        case Key::MouseWheelDown:
            return handle_mouse_event(ev);
        default:
            break;
    }

    // Non-prompt single-character workspace shortcuts
    if (ev.key == Key::Char && state_.input_buffer.empty() && state_.focused_pane != 3) {
        if (ev.text == ":") {
            state_.palette_visible = true;
            state_.palette_query.clear();
            state_.palette_sel = 0;
            return true;
        }
        if (ev.text == "[") { resize_sidebar(-2); return true; }
        if (ev.text == "]") { resize_sidebar(+2); return true; }

        if (state_.focused_pane == 0 && ev.text == " ") {
            if ((state_.spaces.empty() || state_.sidebar_focus_section == 1) && state_.sidebar_subtab == 0) {
                if (!state_.files.empty()) {
                    int idx = std::clamp(state_.selected_file_idx, 0, static_cast<int>(state_.files.size()) - 1);
                    const auto& e = state_.files[static_cast<size_t>(idx)];
                    if (e.is_dir && e.path != ".." && e.path != "../") {
                        toggle_dir(e.path);
                        return true;
                    }
                }
                return activate_selected_file_row();
            }
            if (!state_.spaces.empty()) {
                return activate_selected_space_row();
            }
        }

        if (state_.focused_pane == 0 && ev.text == "g" &&
            (state_.spaces.empty() || state_.sidebar_focus_section == 1) && state_.sidebar_subtab == 0) {
            if (!state_.files.empty()) {
                int idx = std::clamp(state_.selected_file_idx, 0, static_cast<int>(state_.files.size()) - 1);
                const auto& e = state_.files[static_cast<size_t>(idx)];
                if (e.is_dir) {
                    std::string target = (e.path == "../") ? ".." : e.path;
                    state_.status_flash = "cd " + target;
                    if (on_change_directory) on_change_directory(target);
                }
            }
            return true;
        }

        if (state_.focused_pane == 2 && state_.layout.agentcenter_open) {
            if (ev.text == "h") { execute_palette_command("manual_handoff"); return true; }
            if (ev.text == "r") { execute_palette_command("run_insights");   return true; }
        }

        if (state_.focused_pane == 1 && state_.pending_diffs.empty()) {
            if (ev.text == "y") { copy_last_assistant_reply(false); return true; }
            if (ev.text == "G") { state_.chat_scroll = 0; state_.status_flash = "Fim do chat"; return true; }
        }
        if ((state_.focused_pane == 1 || (state_.focused_pane == 3 && state_.input_buffer.empty())) &&
            !state_.pending_diffs.empty()) {
            if (ev.text == "a") { accept_active_hunk(); return true; }
            if (ev.text == "r") { reject_active_hunk(); return true; }
            if (ev.text == "A") { accept_all_hunks();   return true; }
            if (ev.text == "z") {
                if (!state_.checkpoints.empty()) {
                    uint32_t cid = state_.checkpoints.back().id; // oldest -> newest
                    if (on_restore_checkpoint) on_restore_checkpoint(cid);
                    state_.status_flash = "Restored ckpt #" + std::to_string(cid);
                }
                return true;
            }
        }
    }

    // Pane navigation
    if (state_.focused_pane == 0) {
        const bool in_subtab_section = (state_.spaces.empty() || state_.sidebar_focus_section == 1);
        if (in_subtab_section && state_.sidebar_subtab == 1) {
            // Interactive STEPS navigation
            if (ev.key == Key::Escape) {
                state_.pending_restore_ckpt_id = 0;
                return true;
            }
            if (ev.key == Key::Up) {
                if (state_.selected_step_idx > 0) {
                    --state_.selected_step_idx;
                    if (state_.selected_step_idx < state_.steps_scroll) {
                        state_.steps_scroll = state_.selected_step_idx;
                    }
                } else if (!state_.spaces.empty()) {
                    auto sitems = flatten_space_tree(state_.spaces);
                    state_.sidebar_focus_section = 0;
                    if (!sitems.empty()) state_.selected_space_row = static_cast<int>(sitems.size()) - 1;
                }
                return true;
            }
            if (ev.key == Key::Down && state_.selected_step_idx + 1 < static_cast<int>(state_.steps.size())) {
                ++state_.selected_step_idx;
                return true;
            }
            if (ev.key == Key::Left)  { state_.sidebar_subtab = 0; return true; }
            if (ev.key == Key::Right) { state_.sidebar_subtab = 2; return true; }
            if ((ev.key == Key::Enter || (ev.key == Key::Char && ev.text == " ")) &&
                state_.input_buffer.empty() && !state_.steps.empty()) {
                int idx = std::clamp(state_.selected_step_idx, 0, static_cast<int>(state_.steps.size()) - 1);
                if (on_toggle_step) {
                    on_toggle_step(idx);
                } else {
                    auto& s = state_.steps[static_cast<size_t>(idx)];
                    if (s.status == StepStatus::Pending) s.status = StepStatus::InProgress;
                    else if (s.status == StepStatus::InProgress) s.status = StepStatus::Done;
                    else s.status = StepStatus::Pending;
                }
                return true;
            }
        } else if (in_subtab_section && state_.sidebar_subtab == 2) {
            // Interactive CKPT navigation (row 0 = [+ Novo Checkpoint], 1..N = checkpoints newest-first)
            const int max_row = static_cast<int>(state_.checkpoints.size());
            if (ev.key == Key::Escape && state_.pending_restore_ckpt_id != 0) {
                state_.pending_restore_ckpt_id = 0;
                state_.status_flash = "Restauracao cancelada";
                return true;
            }
            if (ev.key == Key::Up) {
                state_.pending_restore_ckpt_id = 0;
                if (state_.selected_ckpt_idx > 0) {
                    --state_.selected_ckpt_idx;
                    if (state_.selected_ckpt_idx > 0 && (state_.selected_ckpt_idx - 1) < state_.ckpt_scroll) {
                        state_.ckpt_scroll = state_.selected_ckpt_idx - 1;
                    }
                } else if (!state_.spaces.empty()) {
                    auto sitems = flatten_space_tree(state_.spaces);
                    state_.sidebar_focus_section = 0;
                    if (!sitems.empty()) state_.selected_space_row = static_cast<int>(sitems.size()) - 1;
                }
                return true;
            }
            if (ev.key == Key::Down && state_.selected_ckpt_idx < max_row) {
                state_.pending_restore_ckpt_id = 0;
                ++state_.selected_ckpt_idx;
                return true;
            }
            if (ev.key == Key::Left)  { state_.pending_restore_ckpt_id = 0; state_.sidebar_subtab = 1; return true; }
            if (ev.key == Key::Right) { state_.pending_restore_ckpt_id = 0; state_.sidebar_subtab = 3; return true; }
            if ((ev.key == Key::Enter || (ev.key == Key::Char && ev.text == " ")) &&
                state_.input_buffer.empty()) {
                if (state_.selected_ckpt_idx <= 0 || state_.checkpoints.empty()) {
                    state_.pending_restore_ckpt_id = 0;
                    if (on_create_checkpoint) on_create_checkpoint("manual");
                    else state_.status_flash = "Checkpoint indisponivel";
                } else {
                    const int total = static_cast<int>(state_.checkpoints.size());
                    const int rev_idx = std::clamp(state_.selected_ckpt_idx - 1, 0, total - 1);
                    const auto& c = state_.checkpoints[static_cast<size_t>(total - 1 - rev_idx)];
                    if (state_.pending_restore_ckpt_id == c.id) {
                        state_.pending_restore_ckpt_id = 0;
                        if (on_restore_checkpoint) on_restore_checkpoint(c.id);
                    } else {
                        state_.pending_restore_ckpt_id = c.id;
                        state_.status_flash = "Pressione Enter novamente para restaurar #" +
                                              std::to_string(c.id) + " (" + c.label + ") · Esc cancela";
                    }
                }
                return true;
            }
        }
        bool in_files_section = in_subtab_section && (state_.sidebar_subtab == 0);
        if (in_files_section) {
            auto vis = visible_file_indices(state_);
            if (!vis.empty()) {
                int cur_pos = 0;
                for (int vi = 0; vi < static_cast<int>(vis.size()); ++vi) {
                    if (vis[static_cast<size_t>(vi)] == state_.selected_file_idx) {
                        cur_pos = vi;
                        break;
                    }
                }
                if (ev.key == Key::Up) {
                    if (cur_pos > 0) {
                        --cur_pos;
                        state_.selected_file_idx = vis[static_cast<size_t>(cur_pos)];
                        if (cur_pos < state_.explorer_scroll) state_.explorer_scroll = cur_pos;
                    } else if (!state_.spaces.empty()) {
                        // Seamlessly transition up from Files into Projects tree
                        auto sitems = flatten_space_tree(state_.spaces);
                        state_.sidebar_focus_section = 0;
                        if (!sitems.empty()) {
                            state_.selected_space_row = static_cast<int>(sitems.size()) - 1;
                        }
                    }
                    return true;
                }
                if (ev.key == Key::Down && cur_pos + 1 < static_cast<int>(vis.size())) {
                    ++cur_pos;
                    state_.selected_file_idx = vis[static_cast<size_t>(cur_pos)];
                    return true;
                }
                if (ev.key == Key::Enter && state_.input_buffer.empty() && state_.pending_attachments.empty()) {
                    return activate_selected_file_row();
                }
                if (ev.key == Key::Left) {
                    int orig = vis[static_cast<size_t>(cur_pos)];
                    const auto& e = state_.files[static_cast<size_t>(orig)];
                    if (e.is_dir && !is_dir_collapsed(state_, e.path)) {
                        set_dir_expanded(e.path, false);
                    }
                    return true;
                }
                if (ev.key == Key::Right) {
                    int orig = vis[static_cast<size_t>(cur_pos)];
                    const auto& e = state_.files[static_cast<size_t>(orig)];
                    if (e.is_dir && is_dir_collapsed(state_, e.path)) {
                        set_dir_expanded(e.path, true);
                    }
                    return true;
                }
            }
        } else if (!state_.spaces.empty()) {
            auto items = flatten_space_tree(state_.spaces);
            if (ev.key == Key::Up && state_.selected_space_row > 0) {
                --state_.selected_space_row;
                if (state_.selected_space_row < state_.space_tree_scroll) {
                    state_.space_tree_scroll = state_.selected_space_row;
                }
                return true;
            }
            if (ev.key == Key::Down) {
                if (state_.selected_space_row + 1 < static_cast<int>(items.size())) {
                    ++state_.selected_space_row;
                } else if (!state_.files.empty()) {
                    // Seamlessly transition down from Projects tree into Files list
                    state_.sidebar_focus_section = 1;
                    state_.sidebar_subtab = 0;
                    auto vis = visible_file_indices(state_);
                    if (!vis.empty()) state_.selected_file_idx = vis.front();
                }
                return true;
            }
            if (ev.key == Key::Enter && state_.input_buffer.empty() && state_.pending_attachments.empty()) {
                return activate_selected_space_row();
            }
        }
    } else if (state_.focused_pane == 1) {
        if (ev.key == Key::PageUp)   { state_.chat_scroll += 5; return true; }
        if (ev.key == Key::PageDown) { state_.chat_scroll = std::max(0, state_.chat_scroll - 5); return true; }
        if (state_.input_buffer.empty() && state_.composer.history_idx < 0) {
            if (ev.key == Key::Up && state_.messages.empty() && !state_.composer.history.empty()) {
                composer_history_prev();
                return true;
            }
            if (ev.key == Key::Up)   { state_.chat_scroll += 1; return true; }
            if (ev.key == Key::Down) { state_.chat_scroll = std::max(0, state_.chat_scroll - 1); return true; }
        }
    } else if (state_.focused_pane == 3) {
        if (ev.key == Key::PageUp)   { state_.chat_scroll += 5; return true; }
        if (ev.key == Key::PageDown) { state_.chat_scroll = std::max(0, state_.chat_scroll - 5); return true; }
    }

    // Multiline composer cursor navigation & history recall
    if (state_.focused_pane == 3 || !state_.input_buffer.empty() || state_.composer.history_idx >= 0) {
        if (ev.key == Key::Left)   { composer_move_left();  return true; }
        if (ev.key == Key::Right)  { composer_move_right(); return true; }
        if (ev.key == Key::Home)   { composer_move_home();  return true; }
        if (ev.key == Key::End)    { composer_move_end();   return true; }
        if (ev.key == Key::Up) {
            if (!composer_move_up()) composer_history_prev();
            return true;
        }
        if (ev.key == Key::Down) {
            if (!composer_move_down()) composer_history_next();
            return true;
        }
        if (ev.key == Key::Delete) { composer_delete();     return true; }
    }

    // Prompt editing & submission
    if (ev.key == Key::Enter) {
        if ((ev.modifiers & (MOD_ALT | MOD_SHIFT | MOD_CTRL)) != 0u) {
            composer_insert_newline();
            return true;
        }
        composer_clamp_cursor();
        if (state_.input_cursor > 0 && state_.input_buffer[state_.input_cursor - 1] == '\\') {
            state_.input_buffer.erase(state_.input_cursor - 1, 1);
            --state_.input_cursor;
            composer_insert_newline();
            return true;
        }
        composer_submit();
        return true;
    }
    if (ev.key == Key::Backspace) {
        composer_backspace();
        return true;
    }
    if (ev.key == Key::Char && !ev.text.empty()) {
        composer_insert_text(ev.text);
        return true;
    }

    return true;
}

bool TuiApp::handle_quick_open_event(const InputEvent& ev) {
    if (ev.key == Key::Escape) {
        state_.quick_open_visible = false;
        return true;
    }
    auto matches = filter_quick_open(state_);
    int n = static_cast<int>(matches.size());
    if (ev.key == Key::Up || ev.key == Key::MouseWheelUp) {
        if (state_.quick_open_sel > 0) --state_.quick_open_sel;
        return true;
    }
    if (ev.key == Key::Down || ev.key == Key::MouseWheelDown) {
        if (state_.quick_open_sel + 1 < n) ++state_.quick_open_sel;
        return true;
    }
    if (ev.key == Key::PageUp)   { state_.quick_open_sel = std::max(0, state_.quick_open_sel - 8); return true; }
    if (ev.key == Key::PageDown) { state_.quick_open_sel = std::min(std::max(0, n - 1), state_.quick_open_sel + 8); return true; }
    if (ev.key == Key::Home)     { state_.quick_open_sel = 0; return true; }
    if (ev.key == Key::End)      { state_.quick_open_sel = std::max(0, n - 1); return true; }
    if (ev.key == Key::Enter) {
        if (!matches.empty()) {
            int sel = std::clamp(state_.quick_open_sel, 0, static_cast<int>(matches.size()) - 1);
            state_.selected_file_idx = matches[static_cast<size_t>(sel)];
            state_.status_flash = "Opened " + state_.files[static_cast<size_t>(state_.selected_file_idx)].path;
        }
        state_.quick_open_visible = false;
        return true;
    }
    if (ev.key == Key::Backspace) {
        pop_utf8_char(state_.quick_open_query);
        state_.quick_open_sel = 0;
        return true;
    }
    if (ev.key == Key::Char && !ev.text.empty()) {
        state_.quick_open_query += ev.text;
        state_.quick_open_sel = 0;
        return true;
    }
    return true;
}

bool TuiApp::handle_palette_event(const InputEvent& ev) {
    if (ev.key == Key::Escape) {
        state_.palette_visible = false;
        return true;
    }
    auto cmds = filter_palette_commands(state_.palette_query);
    int n = static_cast<int>(cmds.size());
    if (ev.key == Key::Up || ev.key == Key::MouseWheelUp) {
        if (state_.palette_sel > 0) --state_.palette_sel;
        return true;
    }
    if (ev.key == Key::Down || ev.key == Key::MouseWheelDown) {
        if (state_.palette_sel + 1 < n) ++state_.palette_sel;
        return true;
    }
    if (ev.key == Key::PageUp)   { state_.palette_sel = std::max(0, state_.palette_sel - 8); return true; }
    if (ev.key == Key::PageDown) { state_.palette_sel = std::min(std::max(0, n - 1), state_.palette_sel + 8); return true; }
    if (ev.key == Key::Home)     { state_.palette_sel = 0; return true; }
    if (ev.key == Key::End)      { state_.palette_sel = std::max(0, n - 1); return true; }
    if (ev.key == Key::Enter) {
        state_.palette_visible = false;
        if (!cmds.empty()) {
            int sel = std::clamp(state_.palette_sel, 0, static_cast<int>(cmds.size()) - 1);
            return execute_palette_command(cmds[static_cast<size_t>(sel)].id);
        }
        return true;
    }
    if (ev.key == Key::Backspace) {
        pop_utf8_char(state_.palette_query);
        state_.palette_sel = 0;
        return true;
    }
    if (ev.key == Key::Char && !ev.text.empty()) {
        state_.palette_query += ev.text;
        state_.palette_sel = 0;
        return true;
    }
    return true;
}

bool TuiApp::handle_setup_modal_event(const InputEvent& ev) {
    // Inline input mode (1 = API Key masked input, 2 = DGX Spark / Remote Server URL)
    if (state_.setup_input_mode != 0) {
        if (ev.key == Key::Escape) {
            state_.setup_input_mode = 0;
            state_.setup_input_buffer.clear();
            state_.setup_input_target_profile.clear();
            state_.status_flash = "Entrada cancelada";
            return true;
        }
        if (ev.key == Key::F4) {
            state_.setup_input_mode = 0;
            state_.setup_input_buffer.clear();
            state_.setup_input_target_profile.clear();
            state_.setup_modal_visible = false;
            return true;
        }
        if (ev.key == Key::Enter) {
            int mode = state_.setup_input_mode;
            std::string buf = state_.setup_input_buffer;
            std::string target = state_.setup_input_target_profile;
            state_.setup_input_mode = 0;
            state_.setup_input_buffer.clear();
            state_.setup_input_target_profile.clear();
            if (mode == 1) {
                if (!buf.empty()) {
                    state_.status_flash = "API Key salva (0600): " + target;
                    if (on_save_profile_api_key) on_save_profile_api_key(target, buf);
                } else {
                    state_.status_flash = "API Key vazia — cancelado";
                }
            } else if (mode == 2) {
                if (!buf.empty()) {
                    state_.status_flash = "Conectando servidor: " + buf;
                    if (on_add_remote_server) on_add_remote_server(buf);
                } else {
                    state_.status_flash = "URL vazia — cancelado";
                }
            }
            return true;
        }
        if (ev.key == Key::Backspace) {
            pop_utf8_char(state_.setup_input_buffer);
            return true;
        }
        if (ev.key == Key::Paste && !ev.text.empty()) {
            size_t nl = ev.text.find_first_of("\r\n");
            state_.setup_input_buffer += (nl == std::string::npos) ? ev.text : ev.text.substr(0, nl);
            return true;
        }
        if (ev.key == Key::CtrlV && on_ctrl_v) {
            std::string hdir = state_.harness_dir.empty() ? ".harness" : state_.harness_dir;
            ClipboardData clip = on_ctrl_v(platform_detail::join_path(hdir, "attachments"));
            if (clip.ok && !clip.text.empty()) {
                size_t nl = clip.text.find_first_of("\r\n");
                state_.setup_input_buffer += (nl == std::string::npos) ? clip.text : clip.text.substr(0, nl);
            }
            return true;
        }
        if (ev.key == Key::Char && !ev.text.empty()) {
            state_.setup_input_buffer += ev.text;
            return true;
        }
        if (ev.key == Key::MouseClick) {
            int W = std::max(1, screen_.width());
            int H = std::max(1, screen_.height());
            Rect mr = compute_setup_modal_rect(W, H);
            if (!mr.contains(ev.mouse_x, ev.mouse_y)) {
                state_.setup_input_mode = 0;
                state_.setup_input_buffer.clear();
                state_.setup_input_target_profile.clear();
                state_.setup_modal_visible = false;
            }
            return true;
        }
        return true;
    }

    if (ev.key == Key::Escape || ev.key == Key::F4) {
        state_.setup_modal_visible = false;
        return true;
    }
    int n = static_cast<int>(state_.available_profiles.size());
    if (ev.key == Key::Up || ev.key == Key::MouseWheelUp) {
        if (state_.setup_modal_sel > 0) --state_.setup_modal_sel;
        return true;
    }
    if (ev.key == Key::Down || ev.key == Key::MouseWheelDown) {
        if (state_.setup_modal_sel + 1 < n) ++state_.setup_modal_sel;
        return true;
    }
    if (ev.key == Key::PageUp)   { state_.setup_modal_sel = std::max(0, state_.setup_modal_sel - 6); return true; }
    if (ev.key == Key::PageDown) { state_.setup_modal_sel = std::min(std::max(0, n - 1), state_.setup_modal_sel + 6); return true; }
    if (ev.key == Key::Home)     { state_.setup_modal_sel = 0; return true; }
    if (ev.key == Key::End)      { state_.setup_modal_sel = std::max(0, n - 1); return true; }
    if (ev.key == Key::Char && (ev.text == "d" || ev.text == "D")) {
        if (on_rediscover_connections) on_rediscover_connections();
        state_.status_flash = "Auto-deteccao executada";
        return true;
    }
    if (ev.key == Key::Char && (ev.text == "a" || ev.text == "A")) {
        state_.setup_input_mode = 2;
        state_.setup_input_buffer.clear();
        state_.setup_input_target_profile.clear();
        state_.status_flash = "URL Servidor / DGX Spark (ex: http://dgx-spark:8000)";
        return true;
    }
    if (ev.key == Key::Char && (ev.text == "m" || ev.text == "M")) {
        open_model_picker_modal();
        return true;
    }
    if (n > 0) {
        int sel = std::clamp(state_.setup_modal_sel, 0, n - 1);
        const auto& prof = state_.available_profiles[static_cast<size_t>(sel)];
        if (ev.key == Key::Char && (ev.text == "k" || ev.text == "K")) {
            state_.setup_input_mode = 1;
            state_.setup_input_buffer.clear();
            state_.setup_input_target_profile = prof.id;
            state_.status_flash = "Digite API Key para " + prof.id;
            return true;
        }
        if (ev.key == Key::Enter) {
            state_.default_profile_id = prof.id;
            state_.cockpit.active_profile_id = prof.id;
            state_.cockpit.active_profile_label = prof.label.empty() ? prof.id : prof.label;
            if (!prof.model.empty()) state_.model_label = prof.model;
            state_.setup_modal_visible = false;
            state_.status_flash = "✓ Default: " + state_.cockpit.active_profile_label;
            if (on_set_default_profile) on_set_default_profile(prof.id);
            return true;
        }
        if (ev.key == Key::Char && ev.text == "p") {
            state_.cockpit.active_profile_id = prof.id;
            state_.cockpit.active_profile_label = prof.label.empty() ? prof.id : prof.label;
            if (!prof.model.empty()) state_.model_label = prof.model;
            if (on_assign_pane_profile) on_assign_pane_profile(prof.id);
            state_.status_flash = "Pane perfil: " + state_.cockpit.active_profile_label;
            return true;
        }
        if (ev.key == Key::Char && ev.text == "s") {
            if (on_assign_space_profile) on_assign_space_profile(prof.id);
            state_.status_flash = "Space perfil: " + (prof.label.empty() ? prof.id : prof.label);
            return true;
        }
    }
    if (ev.key == Key::MouseClick) {
        int W = std::max(1, screen_.width());
        int H = std::max(1, screen_.height());
        Rect mr = compute_setup_modal_rect(W, H);
        if (!mr.contains(ev.mouse_x, ev.mouse_y)) {
            state_.setup_modal_visible = false;
            return true;
        }
        int list_y = mr.y + 3;
        int list_h = std::max(1, (mr.y + mr.h - 4) - list_y);
        int row = ev.mouse_y - list_y;
        if (row >= 0 && row < list_h && n > 0) {
            int sel = std::clamp(state_.setup_modal_sel, 0, n - 1);
            int start = std::max(0, sel - list_h + 1);
            int pi = start + row;
            if (pi >= 0 && pi < n) {
                if (pi == state_.setup_modal_sel) {
                    const auto& prof = state_.available_profiles[static_cast<size_t>(pi)];
                    state_.default_profile_id = prof.id;
                    state_.cockpit.active_profile_id = prof.id;
                    state_.cockpit.active_profile_label = prof.label.empty() ? prof.id : prof.label;
                    if (!prof.model.empty()) state_.model_label = prof.model;
                    state_.setup_modal_visible = false;
                    state_.status_flash = "✓ Default: " + state_.cockpit.active_profile_label;
                    if (on_set_default_profile) on_set_default_profile(prof.id);
                } else {
                    state_.setup_modal_sel = pi;
                }
            }
        }
        return true;
    }
    return true;
}

bool TuiApp::handle_help_modal_event(const InputEvent& ev) {
    if (ev.key == Key::Escape || ev.key == Key::Enter || ev.key == Key::MouseClick ||
        (ev.key == Key::Char && (ev.text == "?" || ev.text == "q"))) {
        state_.help_modal_visible = false;
    }
    return true;
}

bool TuiApp::handle_project_modal_event(const InputEvent& ev) {
    if (ev.key == Key::Escape || ev.key == Key::CtrlE) {
        state_.project_modal_visible = false;
        return true;
    }
    auto matches = filter_project_candidates(state_);
    int n = static_cast<int>(matches.size());
    if (ev.key == Key::Up || ev.key == Key::MouseWheelUp) {
        if (state_.project_modal_sel > 0) --state_.project_modal_sel;
        return true;
    }
    if (ev.key == Key::Down || ev.key == Key::MouseWheelDown) {
        if (state_.project_modal_sel + 1 < n) ++state_.project_modal_sel;
        return true;
    }
    if (ev.key == Key::PageUp)   { state_.project_modal_sel = std::max(0, state_.project_modal_sel - 6); return true; }
    if (ev.key == Key::PageDown) { state_.project_modal_sel = std::min(std::max(0, n - 1), state_.project_modal_sel + 6); return true; }
    if (ev.key == Key::Home)     { state_.project_modal_sel = 0; return true; }
    if (ev.key == Key::End)      { state_.project_modal_sel = std::max(0, n - 1); return true; }
    if (ev.key == Key::Enter) {
        submit_project_modal(false);
        return true;
    }
    if (ev.key == Key::CtrlT ||
        (ev.key == Key::Char && ev.text.size() == 1 &&
         static_cast<unsigned char>(ev.text[0]) == 0x14u)) { // Ctrl+T
        submit_new_terminal_modal("");
        return true;
    }
    if (ev.key == Key::Char && (ev.text == "t" || ev.text == "T") && state_.project_path_input.empty()) {
        submit_new_terminal_modal("");
        return true;
    }
    if (ev.key == Key::Char && ev.text.size() == 1 &&
        static_cast<unsigned char>(ev.text[0]) == 0x07u) {
        submit_project_modal(true);
        return true;
    }
    if (ev.key == Key::Char && ev.text == "g" && state_.project_path_input.empty()) {
        submit_project_modal(true);
        return true;
    }
    if (ev.key == Key::Backspace) {
        pop_utf8_char(state_.project_path_input);
        state_.project_modal_sel = 0;
        return true;
    }
    if (ev.key == Key::Paste && !ev.text.empty()) {
        size_t nl = ev.text.find_first_of("\r\n");
        state_.project_path_input += (nl == std::string::npos) ? ev.text : ev.text.substr(0, nl);
        state_.project_modal_sel = 0;
        return true;
    }
    if (ev.key == Key::Char && !ev.text.empty()) {
        state_.project_path_input += ev.text;
        state_.project_modal_sel = 0;
        return true;
    }
    if (ev.key == Key::MouseClick) {
        int W = std::max(1, screen_.width());
        int H = std::max(1, screen_.height());
        Rect mr = compute_project_modal_rect(W, H);
        if (!mr.contains(ev.mouse_x, ev.mouse_y)) {
            state_.project_modal_visible = false;
            return true;
        }
        int footer_y = mr.y + mr.h - 2;
        if (ev.mouse_y == footer_y) {
            int rel_x = ev.mouse_x - mr.x;
            if (rel_x < mr.w / 4) {
                submit_project_modal(false);
            } else if (rel_x < (mr.w * 2) / 4) {
                submit_new_terminal_modal("");
            } else if (rel_x < (mr.w * 3) / 4) {
                submit_project_modal(true);
            } else {
                state_.project_modal_visible = false;
            }
            return true;
        }
        int list_y = mr.y + 3;
        int list_h = std::max(1, footer_y - list_y);
        int row = ev.mouse_y - list_y;
        if (row >= 0 && row < list_h && n > 0) {
            int sel = std::clamp(state_.project_modal_sel, 0, n - 1);
            int start = std::max(0, sel - list_h + 1);
            int mi = start + row;
            if (mi >= 0 && mi < n) {
                if (mi == state_.project_modal_sel) {
                    submit_project_modal(false);
                } else {
                    state_.project_modal_sel = mi;
                }
            }
        }
        return true;
    }
    return true;
}

bool TuiApp::handle_agenfk_modal_event(const InputEvent& ev) {
    if (ev.key == Key::Escape || ev.key == Key::CtrlF) {
        state_.agenfk_modal_visible = false;
        return true;
    }
    int n = static_cast<int>(state_.agenfk_cards.size());
    if (ev.key == Key::Up || ev.key == Key::MouseWheelUp) {
        if (state_.agenfk_modal_sel > 0) --state_.agenfk_modal_sel;
        return true;
    }
    if (ev.key == Key::Down || ev.key == Key::MouseWheelDown) {
        if (state_.agenfk_modal_sel + 1 < n) ++state_.agenfk_modal_sel;
        return true;
    }
    if (ev.key == Key::PageUp)   { state_.agenfk_modal_sel = std::max(0, state_.agenfk_modal_sel - 6); return true; }
    if (ev.key == Key::PageDown) { state_.agenfk_modal_sel = std::min(std::max(0, n - 1), state_.agenfk_modal_sel + 6); return true; }
    if (ev.key == Key::Home)     { state_.agenfk_modal_sel = 0; return true; }
    if (ev.key == Key::End)      { state_.agenfk_modal_sel = std::max(0, n - 1); return true; }
    if (ev.key == Key::Char && (ev.text == "r" || ev.text == "R")) {
        state_.status_flash = "Atualizando AgenFK...";
        if (on_refresh_agenfk) on_refresh_agenfk();
        return true;
    }
    if (ev.key == Key::Char && (ev.text == "u" || ev.text == "U")) {
        std::string item_id;
        if (n > 0) {
            int sel = std::clamp(state_.agenfk_modal_sel, 0, n - 1);
            item_id = state_.agenfk_cards[static_cast<size_t>(sel)].id;
        }
        state_.status_flash = "Abrindo AgenFK Dashboard UI...";
        if (on_open_agenfk_ui) on_open_agenfk_ui(item_id);
        return true;
    }
    if (ev.key == Key::Enter) {
        if (n > 0) {
            int sel = std::clamp(state_.agenfk_modal_sel, 0, n - 1);
            const auto& card = state_.agenfk_cards[static_cast<size_t>(sel)];
            std::string cid = card.id;
            std::string sid = card.short_id.empty() ? card.id : card.short_id;
            state_.agenfk_modal_visible = false;
            state_.status_flash = "Card AgenFK: #" + sid;
            if (on_work_agenfk_card) on_work_agenfk_card(cid);
        } else {
            state_.agenfk_modal_visible = false;
        }
        return true;
    }
    if (ev.key == Key::MouseClick) {
        int W = std::max(1, screen_.width());
        int H = std::max(1, screen_.height());
        Rect mr = compute_agenfk_modal_rect(W, H);
        if (!mr.contains(ev.mouse_x, ev.mouse_y)) {
            state_.agenfk_modal_visible = false;
            return true;
        }
        int footer_y = mr.y + mr.h - 2;
        if (ev.mouse_y == footer_y) {
            int rel_x = ev.mouse_x - mr.x;
            if (rel_x < mr.w / 4) {
                if (n > 0) {
                    int sel = std::clamp(state_.agenfk_modal_sel, 0, n - 1);
                    std::string cid = state_.agenfk_cards[static_cast<size_t>(sel)].id;
                    std::string sid = state_.agenfk_cards[static_cast<size_t>(sel)].short_id;
                    state_.agenfk_modal_visible = false;
                    state_.status_flash = "Card AgenFK: #" + (sid.empty() ? cid : sid);
                    if (on_work_agenfk_card) on_work_agenfk_card(cid);
                } else {
                    state_.agenfk_modal_visible = false;
                }
            } else if (rel_x < (mr.w * 2) / 4) {
                std::string item_id;
                if (n > 0) {
                    int sel = std::clamp(state_.agenfk_modal_sel, 0, n - 1);
                    item_id = state_.agenfk_cards[static_cast<size_t>(sel)].id;
                }
                state_.status_flash = "Abrindo AgenFK Dashboard UI...";
                if (on_open_agenfk_ui) on_open_agenfk_ui(item_id);
            } else if (rel_x < (mr.w * 3) / 4) {
                state_.status_flash = "Atualizando AgenFK...";
                if (on_refresh_agenfk) on_refresh_agenfk();
            } else {
                state_.agenfk_modal_visible = false;
            }
            return true;
        }
        int list_y = mr.y + 3;
        int list_h = std::max(1, footer_y - list_y);
        int row = ev.mouse_y - list_y;
        if (row >= 0 && row < list_h && n > 0) {
            int sel = std::clamp(state_.agenfk_modal_sel, 0, n - 1);
            int start = std::max(0, sel - list_h + 1);
            int ci = start + row;
            if (ci >= 0 && ci < n) state_.agenfk_modal_sel = ci;
        }
        return true;
    }
    return true;
}

bool TuiApp::handle_model_picker_event(const InputEvent& ev) {
    if (ev.key == Key::Escape || ev.key == Key::F6) {
        state_.model_picker_visible = false;
        return true;
    }
    auto matches = filter_model_picker_items(state_);
    bool has_custom = !state_.model_picker_query.empty() && !has_exact_model_picker_match(state_);
    int total_rows = static_cast<int>(matches.size()) + (has_custom ? 1 : 0);

    if (ev.key == Key::Up || ev.key == Key::MouseWheelUp) {
        if (state_.model_picker_sel > 0) --state_.model_picker_sel;
        return true;
    }
    if (ev.key == Key::Down || ev.key == Key::MouseWheelDown) {
        if (state_.model_picker_sel + 1 < total_rows) ++state_.model_picker_sel;
        return true;
    }
    if (ev.key == Key::PageUp)   { state_.model_picker_sel = std::max(0, state_.model_picker_sel - 8); return true; }
    if (ev.key == Key::PageDown) { state_.model_picker_sel = std::min(std::max(0, total_rows - 1), state_.model_picker_sel + 8); return true; }
    if (ev.key == Key::Home)     { state_.model_picker_sel = 0; return true; }
    if (ev.key == Key::End)      { state_.model_picker_sel = std::max(0, total_rows - 1); return true; }
    if (ev.key == Key::Enter) {
        submit_model_picker_selection();
        return true;
    }
    if (ev.key == Key::CtrlR) {
        state_.status_flash = "Atualizando /v1/models...";
        if (on_refresh_remote_models) on_refresh_remote_models();
        return true;
    }
    if (ev.key == Key::Backspace) {
        pop_utf8_char(state_.model_picker_query);
        state_.model_picker_sel = 0;
        return true;
    }
    if (ev.key == Key::Paste && !ev.text.empty()) {
        size_t nl = ev.text.find_first_of("\r\n");
        state_.model_picker_query += (nl == std::string::npos) ? ev.text : ev.text.substr(0, nl);
        state_.model_picker_sel = 0;
        return true;
    }
    if (ev.key == Key::Char && !ev.text.empty()) {
        state_.model_picker_query += ev.text;
        state_.model_picker_sel = 0;
        return true;
    }
    if (ev.key == Key::MouseClick) {
        int W = std::max(1, screen_.width());
        int H = std::max(1, screen_.height());
        Rect mr = compute_model_picker_modal_rect(W, H);
        if (!mr.contains(ev.mouse_x, ev.mouse_y)) {
            state_.model_picker_visible = false;
            return true;
        }
        int footer_y = mr.y + mr.h - 2;
        if (ev.mouse_y == footer_y) {
            int rel_x = ev.mouse_x - mr.x;
            if (rel_x < mr.w / 3) {
                submit_model_picker_selection();
            } else if (rel_x < (mr.w * 2) / 3) {
                state_.status_flash = "Atualizando /v1/models...";
                if (on_refresh_remote_models) on_refresh_remote_models();
            } else {
                state_.model_picker_visible = false;
            }
            return true;
        }
        int list_y = mr.y + 3;
        int list_h = std::max(1, footer_y - list_y);
        int row = ev.mouse_y - list_y;
        if (row >= 0 && row < list_h && total_rows > 0) {
            int sel = std::clamp(state_.model_picker_sel, 0, total_rows - 1);
            int start = std::max(0, sel - list_h + 1);
            int ri = start + row;
            if (ri >= 0 && ri < total_rows) {
                if (ri == state_.model_picker_sel) {
                    submit_model_picker_selection();
                } else {
                    state_.model_picker_sel = ri;
                }
            }
        }
        return true;
    }
    return true;
}

bool TuiApp::handle_memory_modal_event(const InputEvent& ev) {
    if (ev.key == Key::Escape ||
        (ev.key == Key::Char && ev.text.size() == 1 &&
         static_cast<unsigned char>(ev.text[0]) == 0x19u)) {
        state_.memory_modal_visible = false;
        return true;
    }
    auto matches = filter_memory_items(state_);
    int n = static_cast<int>(matches.size());

    if (ev.key == Key::Up || ev.key == Key::MouseWheelUp) {
        if (state_.memory_modal_sel > 0) --state_.memory_modal_sel;
        return true;
    }
    if (ev.key == Key::Down || ev.key == Key::MouseWheelDown) {
        if (state_.memory_modal_sel + 1 < n) ++state_.memory_modal_sel;
        return true;
    }
    if (ev.key == Key::PageUp)   { state_.memory_modal_sel = std::max(0, state_.memory_modal_sel - 6); return true; }
    if (ev.key == Key::PageDown) { state_.memory_modal_sel = std::min(std::max(0, n - 1), state_.memory_modal_sel + 6); return true; }
    if (ev.key == Key::Home)     { state_.memory_modal_sel = 0; return true; }
    if (ev.key == Key::End)      { state_.memory_modal_sel = std::max(0, n - 1); return true; }
    if (ev.key == Key::Char && state_.memory_modal_query.empty()) {
        if (ev.text == "p" || ev.text == "P") {
            toggle_selected_memory_pin();
            return true;
        }
        if (ev.text == "c" || ev.text == "C") {
            state_.status_flash = "Consolidando memorias...";
            if (on_consolidate_memory) on_consolidate_memory();
            return true;
        }
        if (ev.text == "x" || ev.text == "X") {
            forget_selected_memory();
            return true;
        }
        if (ev.text == "r" || ev.text == "R") {
            state_.status_flash = "Atualizando Memoria Soberana...";
            if (on_refresh_memory) on_refresh_memory();
            return true;
        }
    }
    if (ev.key == Key::Backspace) {
        pop_utf8_char(state_.memory_modal_query);
        state_.memory_modal_sel = 0;
        return true;
    }
    if (ev.key == Key::Paste && !ev.text.empty()) {
        size_t nl = ev.text.find_first_of("\r\n");
        state_.memory_modal_query += (nl == std::string::npos) ? ev.text : ev.text.substr(0, nl);
        state_.memory_modal_sel = 0;
        return true;
    }
    if (ev.key == Key::Char && !ev.text.empty()) {
        state_.memory_modal_query += ev.text;
        state_.memory_modal_sel = 0;
        return true;
    }
    if (ev.key == Key::MouseClick) {
        int W = std::max(1, screen_.width());
        int H = std::max(1, screen_.height());
        Rect mr = compute_memory_modal_rect(W, H);
        if (!mr.contains(ev.mouse_x, ev.mouse_y)) {
            state_.memory_modal_visible = false;
            return true;
        }
        int footer_y  = mr.y + mr.h - 2;
        int preview_y = footer_y - 1;
        if (ev.mouse_y == footer_y) {
            int rel_x = ev.mouse_x - mr.x;
            int seg   = std::max(1, mr.w / 5);
            if (rel_x < seg) {
                toggle_selected_memory_pin();
            } else if (rel_x < seg * 2) {
                state_.status_flash = "Consolidando memorias...";
                if (on_consolidate_memory) on_consolidate_memory();
            } else if (rel_x < seg * 3) {
                forget_selected_memory();
            } else if (rel_x < seg * 4) {
                state_.status_flash = "Atualizando Memoria Soberana...";
                if (on_refresh_memory) on_refresh_memory();
            } else {
                state_.memory_modal_visible = false;
            }
            return true;
        }
        int list_y = mr.y + 3;
        int list_h = std::max(1, preview_y - list_y);
        int row = ev.mouse_y - list_y;
        if (row >= 0 && row < list_h && n > 0) {
            int sel = std::clamp(state_.memory_modal_sel, 0, n - 1);
            int start = std::max(0, sel - list_h + 1);
            int mi = start + row;
            if (mi >= 0 && mi < n) state_.memory_modal_sel = mi;
        }
        return true;
    }
    return true;
}

bool TuiApp::handle_mcp_modal_event(const InputEvent& ev) {
    if (ev.key == Key::Escape || ev.key == Key::F7) {
        state_.mcp_modal_visible = false;
        return true;
    }
    auto matches = filter_mcp_integrations(state_);
    int n = static_cast<int>(matches.size());

    auto toggle_idx = [&](int mi) {
        if (mi < 0 || mi >= n) return;
        const auto& ig = state_.integrations[static_cast<size_t>(matches[static_cast<size_t>(mi)])];
        state_.status_flash = (ig.connected ? "Desconectando " : "Conectando ") + ig.name + "...";
        if (on_toggle_integration) on_toggle_integration(ig.id);
    };

    if (ev.key == Key::Up || ev.key == Key::MouseWheelUp) {
        if (state_.mcp_modal_sel > 0) --state_.mcp_modal_sel;
        return true;
    }
    if (ev.key == Key::Down || ev.key == Key::MouseWheelDown) {
        if (state_.mcp_modal_sel + 1 < n) ++state_.mcp_modal_sel;
        return true;
    }
    if (ev.key == Key::PageUp)   { state_.mcp_modal_sel = std::max(0, state_.mcp_modal_sel - 6); return true; }
    if (ev.key == Key::PageDown) { state_.mcp_modal_sel = std::min(std::max(0, n - 1), state_.mcp_modal_sel + 6); return true; }
    if (ev.key == Key::Home)     { state_.mcp_modal_sel = 0; return true; }
    if (ev.key == Key::End)      { state_.mcp_modal_sel = std::max(0, n - 1); return true; }
    if (ev.key == Key::Enter || (ev.key == Key::Char && ev.text == " " && state_.mcp_modal_query.empty())) {
        if (n > 0) toggle_idx(std::clamp(state_.mcp_modal_sel, 0, n - 1));
        return true;
    }
    if (ev.key == Key::Char && state_.mcp_modal_query.empty()) {
        if (ev.text == "a" || ev.text == "A") {
            state_.status_flash = "Conectando MCPs locais prontos...";
            if (on_mcp_connect_all) on_mcp_connect_all();
            return true;
        }
        if (ev.text == "h" || ev.text == "H") {
            if (n > 0) {
                int sel = std::clamp(state_.mcp_modal_sel, 0, n - 1);
                std::string sname = state_.integrations[static_cast<size_t>(matches[static_cast<size_t>(sel)])].name;
                state_.mcp_modal_visible = false;
                if (on_mcp_assist_server) on_mcp_assist_server(sname);
            }
            return true;
        }
        if (ev.text == "r" || ev.text == "R") {
            state_.status_flash = "Redescobrindo MCPs & conectores...";
            if (on_rediscover_connections) on_rediscover_connections();
            return true;
        }
    }
    if (ev.key == Key::Backspace) {
        pop_utf8_char(state_.mcp_modal_query);
        state_.mcp_modal_sel = 0;
        return true;
    }
    if (ev.key == Key::Paste && !ev.text.empty()) {
        size_t nl = ev.text.find_first_of("\r\n");
        state_.mcp_modal_query += (nl == std::string::npos) ? ev.text : ev.text.substr(0, nl);
        state_.mcp_modal_sel = 0;
        return true;
    }
    if (ev.key == Key::Char && !ev.text.empty()) {
        state_.mcp_modal_query += ev.text;
        state_.mcp_modal_sel = 0;
        return true;
    }
    if (ev.key == Key::MouseClick) {
        int W = std::max(1, screen_.width());
        int H = std::max(1, screen_.height());
        Rect mr = compute_mcp_modal_rect(W, H);
        if (!mr.contains(ev.mouse_x, ev.mouse_y)) {
            state_.mcp_modal_visible = false;
            return true;
        }
        int footer_y = mr.y + mr.h - 2;
        int detail_y = footer_y - 1;
        if (ev.mouse_y == footer_y) {
            int rel_x = ev.mouse_x - mr.x;
            int seg   = std::max(1, mr.w / 5);
            if (rel_x < seg) {
                if (n > 0) toggle_idx(std::clamp(state_.mcp_modal_sel, 0, n - 1));
            } else if (rel_x < seg * 2) {
                state_.status_flash = "Conectando MCPs locais prontos...";
                if (on_mcp_connect_all) on_mcp_connect_all();
            } else if (rel_x < seg * 3) {
                if (n > 0) {
                    int sel = std::clamp(state_.mcp_modal_sel, 0, n - 1);
                    std::string sname = state_.integrations[static_cast<size_t>(matches[static_cast<size_t>(sel)])].name;
                    state_.mcp_modal_visible = false;
                    if (on_mcp_assist_server) on_mcp_assist_server(sname);
                }
            } else if (rel_x < seg * 4) {
                state_.status_flash = "Redescobrindo MCPs & conectores...";
                if (on_rediscover_connections) on_rediscover_connections();
            } else {
                state_.mcp_modal_visible = false;
            }
            return true;
        }
        int list_y = mr.y + 3;
        int list_h = std::max(1, detail_y - list_y);
        int row = ev.mouse_y - list_y;
        if (row >= 0 && row < list_h && n > 0) {
            int sel   = std::clamp(state_.mcp_modal_sel, 0, n - 1);
            int start = std::max(0, sel - list_h + 1);
            int mi    = start + row;
            if (mi >= 0 && mi < n) {
                state_.mcp_modal_sel = mi;
                toggle_idx(mi); // Single-click connects/disconnects immediately!
            }
        }
        return true;
    }
    return true;
}

bool TuiApp::handle_approval_modal_event(const InputEvent& ev) {
    if (ev.key == Key::Escape) {
        resolve_approval_decision(0);
        return true;
    }
    if (ev.key == Key::Left || ev.key == Key::BackTab) {
        state_.approval.selected = (state_.approval.selected + 2) % 3;
        return true;
    }
    if (ev.key == Key::Right || ev.key == Key::Tab) {
        state_.approval.selected = (state_.approval.selected + 1) % 3;
        return true;
    }
    if (ev.key == Key::Enter) {
        int sel = std::clamp(state_.approval.selected, 0, 2);
        int decision = (sel == 0) ? 1 : ((sel == 1) ? 2 : 0);
        resolve_approval_decision(decision);
        return true;
    }
    if (ev.key == Key::Char && !ev.text.empty()) {
        if (ev.text == "1" || ev.text == "a" || ev.text == "A") {
            resolve_approval_decision(1);
            return true;
        }
        if (ev.text == "2" || ev.text == "s" || ev.text == "S") {
            resolve_approval_decision(2);
            return true;
        }
        if (ev.text == "3" || ev.text == "n" || ev.text == "N") {
            resolve_approval_decision(0);
            return true;
        }
        return true;
    }
    if (ev.key == Key::MouseClick) {
        int W = std::max(1, screen_.width());
        int H = std::max(1, screen_.height());
        Rect mr = compute_approval_modal_rect(W, H);
        Rect btns[3];
        compute_approval_button_rects(mr, btns);
        if (btns[0].contains(ev.mouse_x, ev.mouse_y)) {
            resolve_approval_decision(1);
            return true;
        }
        if (btns[1].contains(ev.mouse_x, ev.mouse_y)) {
            resolve_approval_decision(2);
            return true;
        }
        if (btns[2].contains(ev.mouse_x, ev.mouse_y)) {
            resolve_approval_decision(0);
            return true;
        }
        return true;
    }
    return true;
}

void TuiApp::handle_left_sidebar_click(const WorkbenchLayout& L, const InputEvent& ev) {
    if (L.left_cockpit.contains(ev.mouse_x, ev.mouse_y)) {
        state_.focused_pane = 2;
        return;
    }
    state_.focused_pane = 0;
    if (!L.quick_pane_bar.empty() && L.quick_pane_bar.contains(ev.mouse_x, ev.mouse_y)) {
        if (!L.quick_pane_btns[0].empty() && L.quick_pane_btns[0].contains(ev.mouse_x, ev.mouse_y)) {
            new_pane_with_kind("terminal");
            return;
        }
        if (!L.quick_pane_btns[1].empty() && L.quick_pane_btns[1].contains(ev.mouse_x, ev.mouse_y)) {
            new_pane();
            return;
        }
        if (!L.left_btn_model.empty() && L.left_btn_model.contains(ev.mouse_x, ev.mouse_y)) {
            open_model_picker_modal();
            return;
        }
        return;
    }
    if (L.left_spaces.contains(ev.mouse_x, ev.mouse_y) && !state_.spaces.empty()) {
        state_.sidebar_focus_section = 0;
        auto items = flatten_space_tree(state_.spaces);
        int row = ev.mouse_y - L.left_spaces.y;
        int idx = state_.space_tree_scroll + row;
        if (row >= 0 && idx >= 0 && idx < static_cast<int>(items.size())) {
            state_.selected_space_row = idx;
            const auto& item = items[static_cast<size_t>(idx)];
            if (item.is_space) {
                toggle_space(item.space_id);
            } else {
                select_pane(item.pane_id);
            }
        }
    } else if (L.left_subtab_hdr.contains(ev.mouse_x, ev.mouse_y)) {
        state_.sidebar_focus_section = 1;
        for (int ti = 0; ti < 4; ++ti) {
            if (L.left_subtab_rects[ti].contains(ev.mouse_x, ev.mouse_y)) {
                state_.sidebar_subtab = ti;
                break;
            }
        }
    } else if (L.left_subtab_body.contains(ev.mouse_x, ev.mouse_y)) {
        state_.sidebar_focus_section = 1;
        int row = ev.mouse_y - L.left_subtab_body.y;
        if (state_.sidebar_subtab == 0) {
            auto vis = visible_file_indices(state_);
            int vidx = state_.explorer_scroll + row;
            if (row >= 0 && vidx >= 0 && vidx < static_cast<int>(vis.size())) {
                int orig_idx = vis[static_cast<size_t>(vidx)];
                state_.selected_file_idx = orig_idx;
                const auto& e = state_.files[static_cast<size_t>(orig_idx)];
                if (e.is_dir) {
                    if (e.path == ".." || e.path == "../") {
                        state_.status_flash = "cd ..";
                        if (on_change_directory) on_change_directory("..");
                    } else if (on_change_directory) {
                        int arrow_x = L.left_subtab_body.x + std::max(0, e.depth) * 2;
                        if (ev.mouse_x <= arrow_x + 1) {
                            toggle_dir(e.path);
                        } else {
                            state_.status_flash = "cd " + e.path;
                            on_change_directory(e.path);
                        }
                    } else {
                        toggle_dir(e.path);
                    }
                }
            }
        } else if (state_.sidebar_subtab == 1) {
            // STEPS tab clicks: row 0 right = [Limpar], row >= 1 = toggle step status
            if (!state_.steps.empty()) {
                if (row == 0) {
                    const int clr_w = 8; // "[Limpar]"
                    if (ev.mouse_x >= L.left_subtab_body.x + L.left_subtab_body.w - clr_w) {
                        if (on_clear_steps) {
                            on_clear_steps();
                        } else {
                            state_.steps.clear();
                            state_.selected_step_idx = 0;
                            state_.steps_scroll = 0;
                            state_.status_flash = "Passos limpos";
                        }
                    }
                } else {
                    int idx = state_.steps_scroll + (row - 1);
                    if (idx >= 0 && idx < static_cast<int>(state_.steps.size())) {
                        state_.selected_step_idx = idx;
                        if (on_toggle_step) {
                            on_toggle_step(idx);
                        } else {
                            auto& s = state_.steps[static_cast<size_t>(idx)];
                            if (s.status == StepStatus::Pending) s.status = StepStatus::InProgress;
                            else if (s.status == StepStatus::InProgress) s.status = StepStatus::Done;
                            else s.status = StepStatus::Pending;
                        }
                    }
                }
            }
        } else if (state_.sidebar_subtab == 2) {
            // CKPT tab clicks: row 0 = [+ Novo Checkpoint], row >= 1 = arm/confirm restore
            if (row == 0) {
                state_.selected_ckpt_idx = 0;
                state_.pending_restore_ckpt_id = 0;
                if (on_create_checkpoint) {
                    on_create_checkpoint("manual");
                } else {
                    state_.status_flash = "Checkpoint indisponivel";
                }
            } else if (!state_.checkpoints.empty()) {
                const int total = static_cast<int>(state_.checkpoints.size());
                const int rev_idx = state_.ckpt_scroll + (row - 1);
                if (rev_idx >= 0 && rev_idx < total) {
                    state_.selected_ckpt_idx = rev_idx + 1;
                    const auto& c = state_.checkpoints[static_cast<size_t>(total - 1 - rev_idx)];
                    if (state_.pending_restore_ckpt_id == c.id) {
                        state_.pending_restore_ckpt_id = 0;
                        if (on_restore_checkpoint) on_restore_checkpoint(c.id);
                    } else {
                        state_.pending_restore_ckpt_id = c.id;
                        state_.status_flash = "Clique novamente para restaurar #" +
                                              std::to_string(c.id) + " (" + c.label + ") · Esc cancela";
                    }
                }
            }
        } else if (state_.sidebar_subtab == 3) {
            int idx = state_.mcp_scroll + row;
            if (row >= 0 && idx >= 0 && idx < static_cast<int>(state_.integrations.size())) {
                auto& ig = state_.integrations[static_cast<size_t>(idx)];
                ig.enabled = !ig.enabled;
                ig.status_text = ig.enabled ? (ig.connected ? "ativa" : "pronta") : "desativada";
                state_.status_flash = (ig.connected ? "Desconectando " : "Conectando ") + ig.name + "...";
                if (on_toggle_integration) on_toggle_integration(ig.id);
            }
        }
    }
}

bool TuiApp::handle_mouse_event(const InputEvent& ev) {
    int W = std::max(1, screen_.width());
    int H = std::max(1, screen_.height());
    WorkbenchLayout L = compute_layout(W, H, state_);
    // The scrollbars depend on the wrapped text, so take them from the frame the user is looking at
    L.primary_scrollbar   = last_layout_.primary_scrollbar;
    L.secondary_scrollbar = last_layout_.secondary_scrollbar;
    using ScrollbarDrag = WorkbenchState::ScrollbarDrag;

    if (ev.key == Key::MouseRelease) {
        state_.dragging_scrollbar       = ScrollbarDrag::None;
        state_.dragging_left_divider    = false;
        state_.dragging_right_divider   = false;
        state_.dragging_bottom_divider  = false;
        state_.dragging_spaces_divider  = false;
        state_.dragging_cockpit_divider = false;
        state_.dragging_split_divider   = false;

        if (state_.selection.dragging) {
            state_.selection.dragging = false;
            if (state_.selection.has_moved && state_.selection.active && !state_.selection.bounds.empty()) {
                const auto& sel = state_.selection;
                std::string extracted = screen_.extract_selection_text(
                    sel.anchor_x, sel.anchor_y, sel.end_x, sel.end_y,
                    sel.bounds.x, sel.bounds.y, sel.bounds.w, sel.bounds.h);
                if (extracted.empty()) {
                    clear_selection();
                } else if (state_.copy_on_select) {
                    copy_text_to_clipboard(extracted, "Copiado");
                    clear_selection();
                } else {
                    show_toast("Selecionado (" + std::to_string(extracted.size()) + " chars) · Ctrl+C copiar", 2000);
                }
            }
        }
        return true;
    }

    if (ev.key == Key::MouseDrag) {
        if (state_.dragging_left_divider) {
            int max_l = std::min(60, std::max(18, (W * 2) / 5));
            int nw = std::clamp(ev.mouse_x + 1, 18, max_l);
            state_.layout.left_width = nw;
            state_.left_width        = nw;
        } else if (state_.dragging_right_divider) {
            int rail_w = L.right_toggle_rect.w;
            int nw = std::clamp((W - rail_w) - ev.mouse_x, 22, 56);
            state_.layout.right_width = nw;
            state_.right_width        = nw;
        } else if (state_.dragging_bottom_divider) {
            int nh = std::clamp((H - 1) - ev.mouse_y, 4, 24);
            state_.layout.bottom_height = nh;
            state_.bottom_height        = nh;
        } else if (state_.dragging_spaces_divider) {
            int base_y = !L.left_spaces.empty() ? L.left_spaces.y : (L.left.y + 1);
            int ns = std::clamp(ev.mouse_y - base_y, 4, 24);
            state_.layout.spaces_height = ns;
        } else if (state_.dragging_cockpit_divider) {
            int bottom_inner_y = L.left.y + L.left.h - 1;
            int nc = std::clamp(bottom_inner_y - ev.mouse_y, 7, 22);
            state_.layout.cockpit_height = nc;
        } else if (state_.dragging_split_divider && L.center_top.w > 0) {
            float ratio = static_cast<float>(ev.mouse_x - L.center_top.x) /
                          static_cast<float>(L.center_top.w);
            state_.split_ratio = std::clamp(ratio, 0.2f, 0.8f);
        } else if (state_.dragging_scrollbar != ScrollbarDrag::None) {
            const bool primary = state_.dragging_scrollbar == ScrollbarDrag::Primary;
            const ChatScrollbar& bar = primary ? L.primary_scrollbar : L.secondary_scrollbar;
            // Sideways motion must not snap the text to the thumb's whole-row position
            if (!bar.empty() && ev.mouse_y != state_.scrollbar_last_y) {
                state_.scrollbar_last_y = ev.mouse_y;
                (primary ? state_.chat_scroll : state_.secondary_chat_scroll) =
                    bar.scroll_for_thumb_y(ev.mouse_y - state_.scrollbar_grab_dy);
            }
        } else if (state_.selection.dragging && !state_.selection.bounds.empty()) {
            const Rect& b = state_.selection.bounds;
            const int cx = std::clamp(ev.mouse_x, b.x, b.x + std::max(0, b.w - 1));
            const int cy = std::clamp(ev.mouse_y, b.y, b.y + std::max(0, b.h - 1));
            if (cx != state_.selection.anchor_x || cy != state_.selection.anchor_y) {
                state_.selection.has_moved = true;
                state_.selection.active    = true;
            }
            state_.selection.end_x = cx;
            state_.selection.end_y = cy;
        }
        return true;
    }

    if (ev.key == Key::MouseClick) {
        state_.dragging_scrollbar = ScrollbarDrag::None; // a modal may have swallowed the last release
        // Right-click (button 2): copy active selection, or paste clipboard (Herdr / terminal ergonomics)
        if (ev.mouse_button == 2) {
            if (state_.selection.active && !state_.selection.bounds.empty()) {
                const auto& sel = state_.selection;
                std::string extracted = screen_.extract_selection_text(
                    sel.anchor_x, sel.anchor_y, sel.end_x, sel.end_y,
                    sel.bounds.x, sel.bounds.y, sel.bounds.w, sel.bounds.h);
                clear_selection();
                if (!extracted.empty()) copy_text_to_clipboard(extracted, "Copiado");
            } else {
                apply_ctrl_v();
            }
            return true;
        }
        // Middle-click (button 1): paste clipboard into composer
        if (ev.mouse_button == 1) {
            apply_ctrl_v();
            return true;
        }

        // 1. Header clickable badges ([Modelo], [MODE], [Mem], [📋 FK], [Perfil: ...], [⚙ Setup], [?])
        if (!L.header_model_rect.empty() && L.header_model_rect.contains(ev.mouse_x, ev.mouse_y)) {
            open_model_picker_modal();
            return true;
        }
        if (!L.hdr_btn_mode.empty() && L.hdr_btn_mode.contains(ev.mouse_x, ev.mouse_y)) {
            cycle_execution_mode();
            return true;
        }
        if (!L.top_memory_badge.empty() && L.top_memory_badge.contains(ev.mouse_x, ev.mouse_y)) {
            open_memory_modal();
            return true;
        }
        if (!L.header_mcp_rect.empty() && L.header_mcp_rect.contains(ev.mouse_x, ev.mouse_y)) {
            open_mcp_modal();
            return true;
        }
        if (!L.header_agenfk_rect.empty() && L.header_agenfk_rect.contains(ev.mouse_x, ev.mouse_y)) {
            open_agenfk_modal();
            return true;
        }
        if (L.header_setup_rect.contains(ev.mouse_x, ev.mouse_y) ||
            L.header_profile_rect.contains(ev.mouse_x, ev.mouse_y)) {
            open_setup_modal();
            return true;
        }
        if (L.header_help_rect.contains(ev.mouse_x, ev.mouse_y)) {
            open_help_modal();
            return true;
        }

        // 2. Sidebar header & Collapse / Expand rail buttons (checked BEFORE dividers so border clicks never steal them)
        if (!L.left_new_project_btn.empty() && L.left_new_project_btn.contains(ev.mouse_x, ev.mouse_y)) {
            open_project_modal();
            return true;
        }
        if (!L.left_collapse_btn.empty() && L.left_collapse_btn.contains(ev.mouse_x, ev.mouse_y)) {
            if (L.mobile_sidebar_overlay) {
                set_mobile_sidebar_open(false);
            } else {
                toggle_explorer();
            }
            return true;
        }
        if (!L.left_toggle_rect.empty() && L.left_toggle_rect.contains(ev.mouse_x, ev.mouse_y)) {
            if (L.mobile_mode) {
                toggle_mobile_sidebar();
            } else if (!state_.layout.show_left_sidebar) {
                toggle_explorer();
            }
            return true;
        }
        if (!L.right_toggle_rect.empty() && L.right_toggle_rect.contains(ev.mouse_x, ev.mouse_y)) {
            toggle_agentcenter();
            return true;
        }
        if (!L.agentcenter_close_btn.empty() && L.agentcenter_close_btn.contains(ev.mouse_x, ev.mouse_y)) {
            set_agentcenter_open(false);
            return true;
        }
        if (!L.prompt_mode_rect.empty() && L.prompt_mode_rect.contains(ev.mouse_x, ev.mouse_y)) {
            cycle_execution_mode();
            return true;
        }

        // 2b. Mobile floating overlay drawers (click inside interacts, click outside closes!)
        if (L.mobile_sidebar_overlay) {
            if (!L.left.contains(ev.mouse_x, ev.mouse_y)) {
                set_mobile_sidebar_open(false);
            } else {
                handle_left_sidebar_click(L, ev);
            }
            return true;
        }
        if (L.mobile_agentcenter_overlay) {
            if (!L.right_agentcenter.contains(ev.mouse_x, ev.mouse_y)) {
                set_agentcenter_open(false);
            } else {
                state_.focused_pane = 2;
                if (L.ac_handoff_rect.contains(ev.mouse_x, ev.mouse_y)) {
                    execute_palette_command("manual_handoff");
                } else if (L.ac_refresh_rect.contains(ev.mouse_x, ev.mouse_y)) {
                    execute_palette_command("run_insights");
                } else if (L.ac_close_footer_rect.contains(ev.mouse_x, ev.mouse_y)) {
                    set_agentcenter_open(false);
                }
            }
            return true;
        }

        // 3. Draggable divider lines (left, right, bottom, split, internal spaces & cockpit)
        if (L.left_divider_x >= 0 &&
            (ev.mouse_x == L.left_divider_x || ev.mouse_x == L.left_divider_x + 1) &&
            ev.mouse_y >= L.left.y && ev.mouse_y < L.left.y + L.left.h) {
            state_.dragging_left_divider = true;
            return true;
        }
        if (L.right_divider_x >= 0) {
            const Rect& rr = !L.right_agentcenter.empty() ? L.right_agentcenter : L.right;
            if (!rr.empty() &&
                (ev.mouse_x == L.right_divider_x || ev.mouse_x == L.right_divider_x - 1) &&
                ev.mouse_y >= rr.y && ev.mouse_y < rr.y + rr.h) {
                state_.dragging_right_divider = true;
                return true;
            }
        }
        if (L.bottom_divider_y >= 0 && ev.mouse_y == L.bottom_divider_y &&
            ev.mouse_x >= L.center_bottom.x && ev.mouse_x < L.center_bottom.x + L.center_bottom.w) {
            state_.dragging_bottom_divider = true;
            return true;
        }
        if (L.split_divider_x >= 0 &&
            (ev.mouse_x == L.split_divider_x || ev.mouse_x == L.split_divider_x - 1) &&
            ev.mouse_y >= L.center_top.y && ev.mouse_y < L.center_top.y + L.center_top.h) {
            state_.dragging_split_divider = true;
            return true;
        }
        if (L.left_cockpit_divider_y >= 0 && ev.mouse_y == L.left_cockpit_divider_y &&
            ev.mouse_x >= L.left.x && ev.mouse_x < L.left.x + L.left.w) {
            state_.dragging_cockpit_divider = true;
            return true;
        }
        if (L.left_spaces_divider_y >= 0 && ev.mouse_y == L.left_spaces_divider_y &&
            ev.mouse_x >= L.left.x && ev.mouse_x < L.left.x + L.left.w) {
            // Switch sub-tab if a tab label was clicked, AND arm drag so dragging resizes Spaces height!
            state_.dragging_spaces_divider = true;
            state_.focused_pane = 0;
            state_.sidebar_focus_section = 1;
            for (int ti = 0; ti < 4; ++ti) {
                if (L.left_subtab_rects[ti].contains(ev.mouse_x, ev.mouse_y)) {
                    state_.sidebar_subtab = ti;
                    break;
                }
            }
            return true;
        }

        // 4. On-Demand AgentCenter Mini drawer quick action clicks & focus
        if (!L.right_agentcenter.empty() && L.right_agentcenter.contains(ev.mouse_x, ev.mouse_y)) {
            state_.focused_pane = 2;
            if (L.ac_handoff_rect.contains(ev.mouse_x, ev.mouse_y)) {
                execute_palette_command("manual_handoff");
            } else if (L.ac_refresh_rect.contains(ev.mouse_x, ev.mouse_y)) {
                execute_palette_command("run_insights");
            } else if (L.ac_close_footer_rect.contains(ev.mouse_x, ev.mouse_y)) {
                set_agentcenter_open(false);
            }
            return true;
        }

        // 4a. Chat scrollbars: grab the thumb, or click the track to jump there and keep dragging.
        // The pane border next to the bar counts too (a 1-column target is hard to hit).
        if (!L.left.contains(ev.mouse_x, ev.mouse_y)) {
            for (const ScrollbarDrag which : {ScrollbarDrag::Primary, ScrollbarDrag::Secondary}) {
                const bool primary = which == ScrollbarDrag::Primary;
                const ChatScrollbar& bar = primary ? L.primary_scrollbar : L.secondary_scrollbar;
                if (bar.empty()) continue;
                const Rect hit{bar.track.x, bar.track.y, 2, bar.track.h};
                if (!hit.contains(ev.mouse_x, ev.mouse_y)) continue;
                clear_selection();
                const bool on_thumb = ev.mouse_y >= bar.thumb_y && ev.mouse_y < bar.thumb_y + bar.thumb_h;
                state_.dragging_scrollbar = which;
                state_.scrollbar_grab_dy  = on_thumb ? ev.mouse_y - bar.thumb_y : bar.thumb_h / 2;
                state_.scrollbar_last_y   = ev.mouse_y;
                if (!on_thumb) {
                    (primary ? state_.chat_scroll : state_.secondary_chat_scroll) =
                        bar.scroll_for_thumb_y(ev.mouse_y - state_.scrollbar_grab_dy);
                }
                return true;
            }
        }

        // 4b. Clickable attachment chips above prompt input -> click removes chip
        if (!L.attachment_chip_rects.empty()) {
            for (size_t i = 0; i < L.attachment_chip_rects.size() && i < state_.pending_attachments.size(); ++i) {
                if (L.attachment_chip_rects[i].contains(ev.mouse_x, ev.mouse_y)) {
                    remove_attachment(i);
                    state_.focused_pane = 3;
                    return true;
                }
            }
        }

        // 4c. Interactive Welcome / Quick-Start Card buttons (when active pane is empty)
        if (state_.messages.empty() && state_.pending_diffs.empty() && !state_.live.active && !L.welcome_card_rect.empty()) {
            if (!L.welcome_btn_rects[0].empty() && L.welcome_btn_rects[0].contains(ev.mouse_x, ev.mouse_y)) {
                new_pane_with_kind("terminal");
                return true;
            }
            if (!L.welcome_btn_rects[1].empty() && L.welcome_btn_rects[1].contains(ev.mouse_x, ev.mouse_y)) {
                new_pane();
                return true;
            }
            if (!L.welcome_btn_rects[2].empty() && L.welcome_btn_rects[2].contains(ev.mouse_x, ev.mouse_y)) {
                open_model_picker_modal();
                return true;
            }
            if (L.welcome_btn_rects[4].contains(ev.mouse_x, ev.mouse_y)) {
                open_project_modal();
                return true;
            }
            if (L.welcome_btn_rects[5].contains(ev.mouse_x, ev.mouse_y)) {
                open_setup_modal();
                return true;
            }
            if (L.welcome_btn_rects[6].contains(ev.mouse_x, ev.mouse_y)) {
                open_agenfk_modal();
                return true;
            }
        }

        // 5. Focus, interact, and arm Herdr-style drag / double-click / triple-click selection
        const bool clicked_sidebar = L.left.contains(ev.mouse_x, ev.mouse_y);
        if (clicked_sidebar) {
            handle_left_sidebar_click(L, ev);
        } else if (L.center_top.contains(ev.mouse_x, ev.mouse_y)) {
            state_.focused_pane = 1;
        } else if (L.right.contains(ev.mouse_x, ev.mouse_y)) {
            state_.focused_pane = 2;
        } else if (L.center_bottom.contains(ev.mouse_x, ev.mouse_y)) {
            state_.focused_pane = 3;
        }

        const Rect bounds = selection_bounds_at(L, ev.mouse_x, ev.mouse_y, W, H);
        const int64_t now_click = tui_steady_ms();
        const bool same_spot =
            (state_.selection.last_click_ms > 0) &&
            ((now_click - state_.selection.last_click_ms) <= 380) &&
            (std::abs(ev.mouse_x - state_.selection.last_click_x) <= 1) &&
            (ev.mouse_y == state_.selection.last_click_y);
        state_.selection.click_streak = same_spot ? (state_.selection.click_streak + 1) : 1;
        state_.selection.last_click_ms = now_click;
        state_.selection.last_click_x  = ev.mouse_x;
        state_.selection.last_click_y  = ev.mouse_y;

        if (!clicked_sidebar && bounds.contains(ev.mouse_x, ev.mouse_y) && state_.selection.click_streak >= 2) {
            const int min_x = bounds.x;
            const int max_x = bounds.x + std::max(0, bounds.w - 1);
            int sx = ev.mouse_x;
            int ex = ev.mouse_x;
            if (state_.selection.click_streak == 2) {
                // Double-click: select whole word / file path / URL
                if (is_word_cell(screen_.cell_utf8(ev.mouse_x, ev.mouse_y))) {
                    while (sx > min_x && is_word_cell(screen_.cell_utf8(sx - 1, ev.mouse_y))) --sx;
                    while (ex < max_x && is_word_cell(screen_.cell_utf8(ex + 1, ev.mouse_y))) ++ex;
                }
            } else {
                // Triple-click: select full trimmed line inside pane bounds
                sx = min_x;
                ex = max_x;
                state_.selection.click_streak = 0; // reset after triple-click
            }
            state_.selection.bounds    = bounds;
            state_.selection.anchor_x  = sx;
            state_.selection.anchor_y  = ev.mouse_y;
            state_.selection.end_x     = ex;
            state_.selection.end_y     = ev.mouse_y;
            state_.selection.dragging  = false;
            state_.selection.has_moved = true;
            state_.selection.active    = true;

            std::string extracted = screen_.extract_selection_text(
                sx, ev.mouse_y, ex, ev.mouse_y, bounds.x, bounds.y, bounds.w, bounds.h);
            if (extracted.empty()) {
                clear_selection();
            } else if (state_.copy_on_select) {
                copy_text_to_clipboard(extracted, (sx == min_x && ex == max_x) ? "Linha copiada" : "Copiado");
                clear_selection();
            } else {
                show_toast("Selecionado (" + std::to_string(extracted.size()) + " chars) · Ctrl+C copiar", 2000);
            }
        } else if (bounds.contains(ev.mouse_x, ev.mouse_y)) {
            clear_selection();
            state_.selection.bounds   = bounds;
            state_.selection.anchor_x = ev.mouse_x;
            state_.selection.anchor_y = ev.mouse_y;
            state_.selection.end_x    = ev.mouse_x;
            state_.selection.end_y    = ev.mouse_y;
            state_.selection.dragging = true;
        } else {
            clear_selection();
        }
        return true;
    }

    if (ev.key == Key::MouseWheelUp || ev.key == Key::MouseWheelDown) {
        int delta = (ev.key == Key::MouseWheelUp) ? 1 : -1;
        if (L.left_spaces.contains(ev.mouse_x, ev.mouse_y) && !state_.spaces.empty()) {
            auto items = flatten_space_tree(state_.spaces);
            int max_sc = std::max(0, static_cast<int>(items.size()) - 1);
            state_.space_tree_scroll = std::clamp(state_.space_tree_scroll - delta, 0, max_sc);
        } else if (L.left.contains(ev.mouse_x, ev.mouse_y)) {
            if (state_.sidebar_subtab == 1) {
                int max_sc = std::max(0, static_cast<int>(state_.steps.size()) - 1);
                state_.steps_scroll = std::clamp(state_.steps_scroll - delta, 0, max_sc);
            } else if (state_.sidebar_subtab == 2) {
                int max_sc = std::max(0, static_cast<int>(state_.checkpoints.size()) - 1);
                state_.ckpt_scroll = std::clamp(state_.ckpt_scroll - delta, 0, max_sc);
            } else if (state_.sidebar_subtab == 3) {
                int max_sc = std::max(0, static_cast<int>(state_.integrations.size()) - 1);
                state_.mcp_scroll = std::clamp(state_.mcp_scroll - delta, 0, max_sc);
            } else {
                auto vis = visible_file_indices(state_);
                int max_sc = std::max(0, static_cast<int>(vis.size()) - 1);
                state_.explorer_scroll = std::clamp(state_.explorer_scroll - delta, 0, max_sc);
            }
        } else if (L.center_secondary.contains(ev.mouse_x, ev.mouse_y)) {
            state_.secondary_chat_scroll = std::max(0, state_.secondary_chat_scroll + delta * 3);
        } else if (L.center_bottom.contains(ev.mouse_x, ev.mouse_y)) {
            state_.terminal_scroll = std::max(0, state_.terminal_scroll + delta);
        } else {
            state_.chat_scroll = std::max(0, state_.chat_scroll + delta * 3);
        }
        return true;
    }

    return true;
}

} // namespace wh::tui
