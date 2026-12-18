#include "tui/app.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>

namespace wh::tui {

void TuiApp::set_theme(const std::string& name) {
    state_.theme = get_theme(name);
    state_.status_flash = "Theme: " + state_.theme.name;
}

void TuiApp::set_cockpit_dock(CockpitDock dock) {
    if (dock != CockpitDock::Hidden) {
        last_visible_dock_ = dock;
    }
    state_.layout.cockpit_dock = dock;
    state_.show_right_cockpit  = (dock == CockpitDock::Right);
    state_.status_flash        = std::string("Cockpit: ") + cockpit_dock_name(dock);
}

void TuiApp::cycle_cockpit_dock() {
    CockpitDock next = CockpitDock::LeftBottom;
    switch (state_.layout.cockpit_dock) {
        case CockpitDock::LeftBottom: next = CockpitDock::Right;      break;
        case CockpitDock::Right:      next = CockpitDock::Bottom;     break;
        case CockpitDock::Bottom:     next = CockpitDock::Hidden;     break;
        case CockpitDock::Hidden:     next = CockpitDock::LeftBottom; break;
    }
    set_cockpit_dock(next);
}

void TuiApp::set_mobile_sidebar_open(bool open) {
    if (open && state_.layout.agentcenter_open) {
        set_agentcenter_open(false);
    }
    state_.mobile_sidebar_open = open;
    state_.status_flash = open ? "Sidebar aberto" : "Sidebar fechado";
}

void TuiApp::toggle_mobile_sidebar() {
    set_mobile_sidebar_open(!state_.mobile_sidebar_open);
}

void TuiApp::set_compact_mode(bool enabled) {
    state_.layout.compact_mode = enabled;
    if (enabled) {
        state_.mobile_sidebar_open = false;
        if (state_.layout.agentcenter_open) {
            set_agentcenter_open(false);
        }
    }
    state_.status_flash = enabled ? "Modo compacto ativado" : "Modo compacto desativado";
}

void TuiApp::toggle_compact_mode() {
    set_compact_mode(!state_.layout.compact_mode);
}

bool TuiApp::is_compact_active() const {
    return is_effective_compact(screen_.width(), state_.layout);
}

void TuiApp::toggle_explorer() {
    if (state_.layout.compact_mode) {
        state_.status_flash = "Modo compacto ativo";
        return;
    }
    if (is_mobile_viewport(screen_.width(), screen_.height())) {
        toggle_mobile_sidebar();
        return;
    }
    state_.layout.show_left_sidebar = !state_.layout.show_left_sidebar;
    state_.show_left_sidebar = state_.layout.show_left_sidebar;
    state_.status_flash = state_.show_left_sidebar ? "Explorer shown" : "Explorer hidden";
}

void TuiApp::toggle_cockpit() {
    if (state_.layout.cockpit_dock == CockpitDock::Hidden) {
        set_cockpit_dock(last_visible_dock_);
    } else {
        set_cockpit_dock(CockpitDock::Hidden);
    }
}

void TuiApp::toggle_terminal() {
    state_.layout.show_terminal = !state_.layout.show_terminal;
    state_.show_bottom_drawer = state_.layout.show_terminal;
    state_.status_flash = state_.show_bottom_drawer ? "Terminal shown" : "Terminal hidden";
}

void TuiApp::toggle_split_pane() {
    if (state_.layout.pane_split == PaneSplitMode::Single) {
        state_.layout.pane_split = PaneSplitMode::SplitVertical;
        state_.status_flash = "Split: Vertical";
    } else {
        state_.layout.pane_split = PaneSplitMode::Single;
        state_.status_flash = "Split: Single";
    }
}

void TuiApp::show_toast(const std::string& msg, int duration_ms) {
    using namespace std::chrono;
    const int64_t now_ms = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    state_.toast_text       = msg;
    state_.toast_expires_ms = now_ms + std::max(400, duration_ms);
    state_.status_flash     = msg;
}

void TuiApp::clear_selection() {
    state_.selection.active    = false;
    state_.selection.dragging  = false;
    state_.selection.has_moved = false;
}

void TuiApp::toggle_zoom() {
    if (!state_.pane_zoomed) {
        state_.pre_zoom_sidebar     = state_.layout.show_left_sidebar;
        state_.pre_zoom_agentcenter = state_.layout.agentcenter_open;
        state_.layout.show_left_sidebar = false;
        state_.layout.agentcenter_open  = false;
        state_.sync_from_layout();
        state_.pane_zoomed = true;
        state_.focused_pane = 1;
        show_toast("⤢ Zoom ativado (Alt+Z ou /zoom para voltar)", 2000);
    } else {
        state_.layout.show_left_sidebar = state_.pre_zoom_sidebar;
        state_.layout.agentcenter_open  = state_.pre_zoom_agentcenter;
        state_.sync_from_layout();
        state_.pane_zoomed = false;
        show_toast("⤡ Zoom desativado", 1600);
    }
}

void TuiApp::toggle_copy_on_select() {
    state_.copy_on_select = !state_.copy_on_select;
    show_toast(state_.copy_on_select
                   ? "Auto-copia ao selecionar: ATIVA (Herdr)"
                   : "Auto-copia ao selecionar: MANUAL (use Ctrl+C)",
               2000);
}

void TuiApp::copy_text_to_clipboard(const std::string& text, const std::string& toast_prefix) {
    if (text.empty()) return;
    state_.last_copied_text      = text;
    state_.pending_osc52_payload = text;

    bool os_ok = false;
    std::string backend;
    if (on_copy_to_clipboard) {
        os_ok = on_copy_to_clipboard(text);
    } else {
        os_ok = write_system_clipboard(text, &backend);
    }

    size_t lines = 1;
    for (char c : text) {
        if (c == '\n') ++lines;
    }
    std::string msg = "✓ " + toast_prefix + " (";
    if (lines > 1) {
        msg += std::to_string(lines) + " linhas, ";
    }
    msg += std::to_string(text.size()) + " chars";
    if (os_ok && !backend.empty()) {
        msg += " · " + backend;
    }
    msg += ")";
    show_toast(msg, 1800);
}

void TuiApp::copy_last_assistant_reply(bool code_only) {
    std::string target;
    for (auto it = state_.messages.rbegin(); it != state_.messages.rend(); ++it) {
        if (it->role == Role::Assistant && !it->content.empty()) {
            target = it->content;
            break;
        }
    }
    if (target.empty()) {
        show_toast("Nenhuma resposta para copiar", 1500);
        return;
    }
    if (code_only) {
        size_t close_pos = target.rfind("```");
        if (close_pos != std::string::npos && close_pos > 3) {
            size_t open_pos = target.rfind("```", close_pos - 1);
            if (open_pos != std::string::npos) {
                size_t nl = target.find('\n', open_pos + 3);
                if (nl != std::string::npos && nl < close_pos) {
                    std::string code = target.substr(nl + 1, close_pos - (nl + 1));
                    while (!code.empty() && (code.back() == '\n' || code.back() == '\r')) code.pop_back();
                    if (!code.empty()) {
                        copy_text_to_clipboard(code, "Bloco de codigo copiado");
                        return;
                    }
                }
            }
        }
    }
    copy_text_to_clipboard(target, "Resposta copiada");
}

void TuiApp::cycle_sidebar_subtab() {
    state_.sidebar_subtab = (state_.sidebar_subtab + 1) % 4;
    static const char* const kTabs[4] = {"Files", "Steps", "Checkpoints", "MCP"};
    state_.status_flash = std::string("Sidebar: ") + kTabs[state_.sidebar_subtab];
}

void TuiApp::set_agentcenter_open(bool open) {
    if (open && is_mobile_viewport(screen_.width(), screen_.height())) {
        state_.mobile_sidebar_open = false;
    }
    if (state_.layout.agentcenter_open == open) return;
    state_.layout.agentcenter_open = open;
    state_.status_flash = open ? "AgentCenter Mini aberto" : "AgentCenter fechado (0% CPU)";
    if (on_toggle_agentcenter) on_toggle_agentcenter(open);
}

void TuiApp::toggle_agentcenter() {
    set_agentcenter_open(!state_.layout.agentcenter_open);
}

void TuiApp::close_all_modals() {
    state_.quick_open_visible    = false;
    state_.palette_visible       = false;
    state_.setup_modal_visible   = false;
    state_.help_modal_visible    = false;
    state_.project_modal_visible = false;
    state_.agenfk_modal_visible  = false;
    state_.model_picker_visible  = false;
    state_.memory_modal_visible  = false;
    state_.mcp_modal_visible     = false;
    state_.approval.visible      = false;
    state_.setup_input_mode      = 0;
    state_.setup_input_buffer.clear();
    state_.setup_input_target_profile.clear();
}

void TuiApp::open_setup_modal() {
    close_all_modals();
    state_.mobile_sidebar_open = false;
    state_.setup_modal_visible = true;
    int target_sel = 0;
    const std::string& active_id = !state_.cockpit.active_profile_id.empty()
                                       ? state_.cockpit.active_profile_id
                                       : state_.default_profile_id;
    if (!active_id.empty()) {
        for (size_t i = 0; i < state_.available_profiles.size(); ++i) {
            if (state_.available_profiles[i].id == active_id) {
                target_sel = static_cast<int>(i);
                break;
            }
        }
    }
    state_.setup_modal_sel = target_sel;
}

void TuiApp::open_add_server_modal() {
    open_setup_modal();
    state_.setup_input_mode = 2;
    state_.setup_input_buffer.clear();
    state_.setup_input_target_profile.clear();
    state_.status_flash = "URL Servidor / DGX Spark (ex: http://dgx-spark:8000)";
}

void TuiApp::open_model_picker_modal() {
    close_all_modals();
    state_.mobile_sidebar_open  = false;
    state_.model_picker_visible = true;
    state_.model_picker_query.clear();
    state_.model_picker_sel     = 0;
}

void TuiApp::open_memory_modal() {
    close_all_modals();
    state_.mobile_sidebar_open  = false;
    state_.memory_modal_visible = true;
    state_.memory_modal_query.clear();
    state_.memory_modal_sel     = 0;
}

void TuiApp::open_mcp_modal() {
    close_all_modals();
    state_.mobile_sidebar_open = false;
    state_.mcp_modal_visible   = true;
    state_.mcp_modal_query.clear();
    state_.mcp_modal_sel       = 0;
}

void TuiApp::open_help_modal() {
    close_all_modals();
    state_.help_modal_visible = true;
}

void TuiApp::open_project_modal() {
    close_all_modals();
    state_.mobile_sidebar_open   = false;
    state_.project_modal_visible = true;
    state_.project_modal_sel     = 0;
    state_.project_path_input.clear();
}

void TuiApp::open_agenfk_modal() {
    close_all_modals();
    state_.mobile_sidebar_open  = false;
    state_.agenfk_modal_visible = true;
    if (state_.agenfk_modal_sel >= static_cast<int>(state_.agenfk_cards.size())) {
        state_.agenfk_modal_sel = 0;
    }
}

void TuiApp::set_execution_mode(int mode) {
    if (mode < 0 || mode > 2) mode = 1;
    state_.execution_mode = mode;
    state_.status_flash   = std::string("Modo: ") + execution_mode_label(mode);
    if (on_change_execution_mode) on_change_execution_mode(mode);
}

void TuiApp::cycle_execution_mode() {
    set_execution_mode((state_.execution_mode + 1) % 3);
}

void TuiApp::open_approval_modal(const std::string& tool, const std::string& target,
                                 const std::string& reason, const std::string& mode_label) {
    close_all_modals();
    state_.mobile_sidebar_open = false;
    state_.approval.visible    = true;
    state_.approval.tool_name  = tool;
    state_.approval.target     = target;
    state_.approval.reason     = reason;
    state_.approval.mode_label = mode_label.empty()
                                     ? std::string(execution_mode_label(state_.execution_mode))
                                     : mode_label;
    state_.approval.selected   = 0;
}

void TuiApp::close_approval_modal() {
    state_.approval.visible = false;
}

void TuiApp::resolve_approval_decision(int decision) {
    std::string tool = state_.approval.tool_name;
    state_.approval.visible = false;
    if (decision == 1) {
        state_.status_flash = "Permitido (1x): " + tool;
    } else if (decision == 2) {
        state_.status_flash = "Permitido (sessao): " + tool;
    } else {
        decision = 0;
        state_.status_flash = "Negado: " + tool;
    }
    if (on_resolve_approval) on_resolve_approval(decision);
}

bool TuiApp::set_dir_expanded(const std::string& dir_path, bool expand) {
    std::string norm = normalize_dir_path(dir_path);
    if (norm.empty()) return false;
    if (expand) {
        state_.collapsed_dirs.erase(norm);
        state_.collapsed_dirs.erase(dir_path);
        // Windows Explorer accordion: collapse sibling/other top-level branches while keeping
        // `norm`, its ancestors, and any explicitly managed children intact.
        for (auto& e : state_.files) {
            if (!e.is_dir || e.path == "..") continue;
            std::string en = normalize_dir_path(e.path);
            if (en == norm) {
                e.expanded = true;
            } else if (norm.rfind(en, 0) == 0) {
                // Ancestor of norm: keep open so norm stays visible
                state_.collapsed_dirs.erase(en);
                e.expanded = true;
            } else if (en.rfind(norm, 0) == 0) {
                // Descendant of norm: preserve its current collapsed/expanded state
                e.expanded = (state_.collapsed_dirs.count(en) == 0);
            } else {
                // Sibling / unrelated branch: collapse automatically!
                state_.collapsed_dirs.insert(en);
                e.expanded = false;
            }
        }
    } else {
        state_.collapsed_dirs.insert(norm);
        for (auto& e : state_.files) {
            if (e.is_dir && normalize_dir_path(e.path) == norm) {
                e.expanded = false;
            }
        }
    }
    auto vis = visible_file_indices(state_);
    if (!vis.empty()) {
        state_.explorer_scroll = std::clamp(state_.explorer_scroll, 0, static_cast<int>(vis.size()) - 1);
    } else {
        state_.explorer_scroll = 0;
    }
    state_.status_flash = (expand ? "Aberto " : "Recolhido ") + norm;
    return true;
}

bool TuiApp::toggle_dir(const std::string& dir_path) {
    return set_dir_expanded(dir_path, is_dir_collapsed(state_, dir_path));
}

void TuiApp::resize_sidebar(int delta) {
    int next = std::clamp(state_.layout.left_width + delta, 18, 60);
    state_.layout.left_width = next;
    state_.left_width        = next;
    state_.status_flash      = "Sidebar width: " + std::to_string(next);
}

void TuiApp::toggle_space(const std::string& space_id) {
    for (auto& sp : state_.spaces) {
        if (sp.id == space_id) {
            sp.expanded = !sp.expanded;
            auto items = flatten_space_tree(state_.spaces);
            if (!items.empty()) {
                state_.selected_space_row =
                    std::clamp(state_.selected_space_row, 0, static_cast<int>(items.size()) - 1);
            }
            state_.status_flash = (sp.expanded ? "Expanded " : "Collapsed ") + sp.name;
            if (on_toggle_space) on_toggle_space(space_id);
            return;
        }
    }
}

void TuiApp::select_pane(const std::string& pane_id) {
    state_.active_pane_id = pane_id;
    for (const auto& sp : state_.spaces) {
        for (const auto& p : sp.panes) {
            if (p.id == pane_id) {
                if (!sp.name.empty())      state_.repo_name   = sp.name;
                if (!p.branch.empty())     state_.branch      = p.branch;
                if (!p.model_name.empty()) state_.model_label = p.model_name;
                state_.status_flash = "Pane: " + sp.name + "/" + p.name;
                break;
            }
        }
    }
    if (on_select_pane) on_select_pane(pane_id);
}

void TuiApp::new_pane(const std::string& space_id) {
    std::string target = resolve_target_space_id(space_id);
    if (on_new_pane) on_new_pane(target);
    state_.status_flash = target.empty() ? "New pane" : ("New pane in " + target);
}

void TuiApp::new_pane_with_kind(const std::string& pane_preset, const std::string& space_id) {
    std::string target = resolve_target_space_id(space_id);
    if (on_new_pane_with_kind) {
        on_new_pane_with_kind(target, pane_preset);
    } else if (on_new_pane) {
        on_new_pane(target);
    }
    state_.status_flash = "Nova pane (" + pane_preset + ")" + (target.empty() ? "" : (" em " + target));
}

void TuiApp::close_active_pane() {
    std::string target = state_.active_pane_id;
    if (target.empty() && !state_.spaces.empty()) {
        auto items = flatten_space_tree(state_.spaces);
        if (!items.empty()) {
            int sel = std::clamp(state_.selected_space_row, 0, static_cast<int>(items.size()) - 1);
            if (!items[static_cast<size_t>(sel)].is_space) {
                target = items[static_cast<size_t>(sel)].pane_id;
            }
        }
    }
    if (on_close_pane) on_close_pane(target);
    state_.status_flash = target.empty() ? "Close pane" : ("Closed pane " + target);
}

void TuiApp::save_layout() {
    state_.layout.left_width    = state_.left_width;
    state_.layout.right_width   = state_.right_width;
    state_.layout.bottom_height = state_.bottom_height;
    if (on_save_layout) on_save_layout(state_.theme.name, state_.layout);
    state_.status_flash = "Layout saved";
}

void TuiApp::cycle_theme() {
    set_theme(next_theme_name(state_.theme.name));
}

bool TuiApp::remove_attachment(size_t index) {
    if (index >= state_.pending_attachments.size()) return false;
    std::string name = state_.pending_attachments[index].display_name;
    state_.pending_attachments.erase(
        state_.pending_attachments.begin() + static_cast<std::ptrdiff_t>(index));
    state_.status_flash = "Anexo removido: " + name;
    return true;
}

PasteParseResult TuiApp::apply_paste_payload(const std::string& raw) {
    PasteParseResult parsed = classify_drop_or_paste(raw, state_.workspace_dir, state_.harness_dir);
    for (const auto& att : parsed.attachments) {
        state_.pending_attachments.push_back(att);
    }
    if (!parsed.inline_text.empty()) {
        std::string norm;
        norm.reserve(parsed.inline_text.size());
        for (size_t i = 0; i < parsed.inline_text.size(); ++i) {
            if (parsed.inline_text[i] == '\r') {
                if (i + 1 < parsed.inline_text.size() && parsed.inline_text[i + 1] == '\n') ++i;
                norm.push_back('\n');
            } else {
                norm.push_back(parsed.inline_text[i]);
            }
        }
        composer_insert_text(norm);
    }
    if (!parsed.attachments.empty() || !parsed.inline_text.empty()) {
        state_.focused_pane = 3;
    }
    if (parsed.attachments.size() == 1) {
        state_.status_flash = "Anexado: " + parsed.attachments.front().display_name;
    } else if (parsed.attachments.size() > 1) {
        state_.status_flash = "Anexados " + std::to_string(parsed.attachments.size()) + " itens";
    } else if (!parsed.inline_text.empty()) {
        state_.status_flash = "Colado (" + std::to_string(parsed.inline_text.size()) + "B)";
    }
    if (on_paste_or_drop) on_paste_or_drop(parsed);
    return parsed;
}

bool TuiApp::apply_ctrl_v() {
    std::string hdir = state_.harness_dir.empty() ? ".harness" : state_.harness_dir;
    std::string save_dir = platform_detail::join_path(hdir, "attachments");
    ClipboardData clip = on_ctrl_v ? on_ctrl_v(save_dir) : read_system_clipboard(save_dir);
    if (!clip.ok) {
        state_.status_flash = clip.error.empty() ? "Clipboard indisponivel" : ("Clipboard: " + clip.error);
        return false;
    }
    if (clip.is_image && !clip.image_path.empty()) {
        namespace fs = std::filesystem;
        Attachment att;
        att.id         = clipboard_detail::next_attachment_id("clip");
        att.kind       = AttachmentKind::Image;
        att.path       = clip.image_path;
        att.mime_type  = clip.mime_type.empty() ? "image/png" : clip.mime_type;
        fs::path p(clip.image_path);
        att.display_name = p.filename().string();
        if (att.display_name.empty()) att.display_name = clip.image_path;
        std::error_code ec;
        uint64_t fsz = fs::file_size(p, ec);
        att.size_bytes = ec ? 0ULL : fsz;
        att.est_tokens = 256u;

        state_.pending_attachments.push_back(att);
        state_.focused_pane = 3;
        state_.status_flash = "Imagem colada: " + att.display_name;

        if (on_paste_or_drop) {
            PasteParseResult pr;
            pr.attachments.push_back(att);
            on_paste_or_drop(pr);
        }
        return true;
    }
    if (!clip.text.empty()) {
        apply_paste_payload(clip.text);
        return true;
    }
    state_.status_flash = "Clipboard vazio";
    return false;
}

bool TuiApp::accept_active_hunk() {
    if (state_.pending_diffs.empty()) return false;
    int di = std::clamp(state_.active_diff_idx, 0, static_cast<int>(state_.pending_diffs.size()) - 1);
    auto& diff = state_.pending_diffs[static_cast<size_t>(di)];
    const std::string path = diff.path;
    if (diff.hunks.empty()) {
        if (diff.before_content == diff.after_content) return false;
        state_.status_flash = "✓ Diff aceito: " + path;
        if (on_accept_hunk) on_accept_hunk(path, -1);
        if (di < static_cast<int>(state_.pending_diffs.size()) &&
            state_.pending_diffs[static_cast<size_t>(di)].path == path) {
            state_.pending_diffs.erase(state_.pending_diffs.begin() + di);
        }
        state_.active_diff_idx = state_.pending_diffs.empty()
                                     ? 0
                                     : std::clamp(state_.active_diff_idx, 0, static_cast<int>(state_.pending_diffs.size()) - 1);
        state_.active_hunk_idx = 0;
        return true;
    }
    int hi = std::clamp(state_.active_hunk_idx, 0, static_cast<int>(diff.hunks.size()) - 1);
    const bool already_applied = diff.applied &&
        std::all_of(diff.hunks.begin(), diff.hunks.end(), [](const DiffHunk& h) {
            return h.decision != HunkDecision::Pending;
        });
    diff.hunks[static_cast<size_t>(hi)].decision = HunkDecision::Accepted;
    state_.status_flash = already_applied ? ("✓ Diff fechado: " + path) : ("✓ Hunk #" + std::to_string(hi + 1) + " aceito");
    if (on_accept_hunk) on_accept_hunk(path, already_applied ? -1 : hi);
    if (di < static_cast<int>(state_.pending_diffs.size()) &&
        state_.pending_diffs[static_cast<size_t>(di)].path == path) {
        if (already_applied) {
            state_.pending_diffs.erase(state_.pending_diffs.begin() + di);
            state_.active_diff_idx = state_.pending_diffs.empty()
                                         ? 0
                                         : std::clamp(state_.active_diff_idx, 0, static_cast<int>(state_.pending_diffs.size()) - 1);
            state_.active_hunk_idx = 0;
        } else {
            advance_next_pending_hunk(state_.pending_diffs[static_cast<size_t>(di)]);
        }
    } else if (state_.pending_diffs.empty()) {
        state_.active_diff_idx = 0;
        state_.active_hunk_idx = 0;
    } else {
        state_.active_diff_idx = std::clamp(state_.active_diff_idx, 0, static_cast<int>(state_.pending_diffs.size()) - 1);
        state_.active_hunk_idx = 0;
    }
    return true;
}

bool TuiApp::reject_active_hunk() {
    if (state_.pending_diffs.empty()) return false;
    int di = std::clamp(state_.active_diff_idx, 0, static_cast<int>(state_.pending_diffs.size()) - 1);
    auto& diff = state_.pending_diffs[static_cast<size_t>(di)];
    const std::string path = diff.path;
    if (diff.hunks.empty()) {
        state_.status_flash = "Rejected diff " + path;
        if (on_reject_hunk) on_reject_hunk(path, -1);
        return true;
    }
    int hi = std::clamp(state_.active_hunk_idx, 0, static_cast<int>(diff.hunks.size()) - 1);
    diff.hunks[static_cast<size_t>(hi)].decision = HunkDecision::Rejected;
    state_.status_flash = "Rejected hunk #" + std::to_string(hi + 1);
    if (on_reject_hunk) on_reject_hunk(path, hi);
    if (di < static_cast<int>(state_.pending_diffs.size()) &&
        state_.pending_diffs[static_cast<size_t>(di)].path == path) {
        advance_next_pending_hunk(state_.pending_diffs[static_cast<size_t>(di)]);
    } else if (state_.pending_diffs.empty()) {
        state_.active_diff_idx = 0;
        state_.active_hunk_idx = 0;
    } else {
        state_.active_diff_idx = std::clamp(state_.active_diff_idx, 0, static_cast<int>(state_.pending_diffs.size()) - 1);
        state_.active_hunk_idx = 0;
    }
    return true;
}

bool TuiApp::accept_all_hunks() {
    if (state_.pending_diffs.empty()) return false;
    int di = std::clamp(state_.active_diff_idx, 0, static_cast<int>(state_.pending_diffs.size()) - 1);
    auto& diff = state_.pending_diffs[static_cast<size_t>(di)];
    const std::string path = diff.path;
    if (diff.hunks.empty()) {
        if (diff.before_content == diff.after_content) {
            state_.pending_diffs.erase(state_.pending_diffs.begin() + di);
            state_.active_diff_idx = 0;
            state_.active_hunk_idx = 0;
            state_.status_flash = "✓ Diff fechado: " + path;
            return true;
        }
        state_.status_flash = "✓ Todos os hunks aceitos: " + path;
        if (on_accept_hunk) on_accept_hunk(path, -1);
        if (di < static_cast<int>(state_.pending_diffs.size()) &&
            state_.pending_diffs[static_cast<size_t>(di)].path == path) {
            state_.pending_diffs.erase(state_.pending_diffs.begin() + di);
        }
        state_.active_diff_idx = state_.pending_diffs.empty()
                                     ? 0
                                     : std::clamp(state_.active_diff_idx, 0, static_cast<int>(state_.pending_diffs.size()) - 1);
        state_.active_hunk_idx = 0;
        return true;
    }
    std::vector<int> accepted_indices;
    accepted_indices.reserve(diff.hunks.size());
    for (int hi = 0; hi < static_cast<int>(diff.hunks.size()); ++hi) {
        if (diff.hunks[static_cast<size_t>(hi)].decision == HunkDecision::Pending) {
            diff.hunks[static_cast<size_t>(hi)].decision = HunkDecision::Accepted;
            accepted_indices.push_back(hi);
        }
    }
    state_.status_flash = "✓ Todos os hunks aceitos: " + path;
    if (on_accept_hunk) {
        if (accepted_indices.empty()) {
            // Diff was already applied/accepted (e.g. FULL AUTO) -> dismiss it cleanly!
            on_accept_hunk(path, -1);
        } else {
            for (int hi : accepted_indices) {
                on_accept_hunk(path, hi);
            }
        }
    }
    // Always dismiss diffs whose hunks are all resolved so the overlay never stays stuck on screen.
    if (di < static_cast<int>(state_.pending_diffs.size()) &&
        state_.pending_diffs[static_cast<size_t>(di)].path == path) {
        const auto& cur = state_.pending_diffs[static_cast<size_t>(di)];
        const bool all_resolved = std::all_of(cur.hunks.begin(), cur.hunks.end(), [](const DiffHunk& h) {
            return h.decision != HunkDecision::Pending;
        });
        if (all_resolved) {
            state_.pending_diffs.erase(state_.pending_diffs.begin() + di);
        }
    }
    if (state_.pending_diffs.empty()) {
        state_.active_diff_idx = 0;
        state_.active_hunk_idx = 0;
    } else {
        state_.active_diff_idx = std::clamp(state_.active_diff_idx, 0, static_cast<int>(state_.pending_diffs.size()) - 1);
        state_.active_hunk_idx = 0;
    }
    return true;
}

bool TuiApp::execute_palette_command(const std::string& id) {
    if (id == "open_project")             { open_project_modal();                      return true; }
    if (id == "open_agenfk")              { open_agenfk_modal();                       return true; }
    if (id == "open_model_picker")        { open_model_picker_modal();                 return true; }
    if (id == "open_memory_modal")        { open_memory_modal();                       return true; }
    if (id == "add_dgx_spark_server")     { open_add_server_modal();                   return true; }
    if (id == "new_pane_terminal")        { new_pane_with_kind("terminal");            return true; }
    if (id == "open_setup")               { open_setup_modal();                        return true; }
    if (id == "open_help")                { open_help_modal();                         return true; }
    if (id == "cycle_execution_mode")     { cycle_execution_mode();                    return true; }
    if (id == "toggle_agentcenter")       { toggle_agentcenter();                      return true; }
    if (id == "dock_cockpit_left_bottom") { set_cockpit_dock(CockpitDock::LeftBottom); return true; }
    if (id == "dock_cockpit_right")       { set_cockpit_dock(CockpitDock::Right);      return true; }
    if (id == "dock_cockpit_bottom")      { set_cockpit_dock(CockpitDock::Bottom);     return true; }
    if (id == "dock_cockpit_hidden")      { set_cockpit_dock(CockpitDock::Hidden);     return true; }
    if (id == "toggle_split_pane")        { toggle_split_pane();                       return true; }
    if (id == "toggle_zoom")              { toggle_zoom();                             return true; }
    if (id == "toggle_copy_on_select")    { toggle_copy_on_select();                   return true; }
    if (id == "copy_last_reply")          { copy_last_assistant_reply(false);          return true; }
    if (id == "cycle_sidebar_subtab")     { cycle_sidebar_subtab();                    return true; }
    if (id == "new_pane")                 { new_pane();                                return true; }
    if (id == "close_pane")               { close_active_pane();                       return true; }
    if (id == "cycle_profile") {
        if (on_cycle_profile) on_cycle_profile();
        state_.status_flash = "Switched profile";
        return true;
    }
    if (id == "run_insights") {
        if (on_run_insights) on_run_insights();
        state_.status_flash = "Diagnostics updated";
        return true;
    }
    if (id == "save_layout")              { save_layout();                             return true; }
    if (id == "toggle_explorer")          { toggle_explorer();                         return true; }
    if (id == "toggle_compact_mode")      { toggle_compact_mode();                     return true; }
    if (id == "toggle_cockpit")           { toggle_cockpit();                          return true; }
    if (id == "toggle_terminal")          { toggle_terminal();                         return true; }
    if (id == "theme_dark_plus")          { set_theme("dark+");                        return true; }
    if (id == "theme_monokai")            { set_theme("monokai");                      return true; }
    if (id == "theme_solarized")          { set_theme("solarized");                    return true; }
    if (id == "theme_high_contrast")      { set_theme("high-contrast");                return true; }
    if (id == "create_checkpoint") {
        uint32_t next_id = 1;
        for (const auto& c : state_.checkpoints) {
            if (c.id >= next_id) next_id = c.id + 1;
        }
        std::string label = "manual-" + std::to_string(next_id);
        if (on_create_checkpoint) {
            on_create_checkpoint(label);
        } else {
            state_.checkpoints.push_back(Checkpoint{next_id, label, "", "", 0});
            state_.status_flash = "Created ckpt #" + std::to_string(next_id);
        }
        return true;
    }
    if (id == "restore_checkpoint") {
        if (!state_.checkpoints.empty()) {
            uint32_t cid = state_.checkpoints.back().id;
            if (on_restore_checkpoint) {
                on_restore_checkpoint(cid);
            } else {
                state_.status_flash = "Restored ckpt #" + std::to_string(cid);
            }
        }
        return true;
    }
    if (id == "manual_handoff") {
        ++state_.cockpit.handoff_count;
        if (on_manual_handoff) on_manual_handoff();
        state_.status_flash = "Handoff #" + std::to_string(state_.cockpit.handoff_count) + " triggered";
        return true;
    }
    if (id == "show_demo_diff") {
        state_.pending_diffs.clear();
        state_.pending_diffs.push_back(make_demo_diff());
        state_.active_diff_idx = 0;
        state_.active_hunk_idx = 0;
        state_.status_flash = "Loaded demo diff";
        return true;
    }
    if (id == "quit") {
        running_ = false;
        return false;
    }
    return true;
}

std::string TuiApp::resolve_target_space_id(const std::string& explicit_space_id) const {
    if (!explicit_space_id.empty()) return explicit_space_id;
    if (!state_.spaces.empty()) {
        auto items = flatten_space_tree(state_.spaces);
        if (!items.empty()) {
            int sel = std::clamp(state_.selected_space_row, 0, static_cast<int>(items.size()) - 1);
            return items[static_cast<size_t>(sel)].space_id;
        }
        return state_.spaces.front().id;
    }
    return {};
}

void TuiApp::pop_utf8_char(std::string& s) {
    if (s.empty()) return;
    size_t i = s.size() - 1;
    while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0u) == 0x80u) {
        --i;
    }
    s.erase(i);
}

void TuiApp::composer_clamp_cursor() {
    if (state_.input_cursor > state_.input_buffer.size()) {
        state_.input_cursor = state_.input_buffer.size();
    }
}

void TuiApp::composer_sync_scroll() {
    composer_clamp_cursor();
    const ComposerCursorPos cp = compute_composer_cursor_pos(state_.input_buffer, state_.input_cursor);
    const int vis = std::min(cp.total_lines, ComposerState::kMaxVisibleLines);
    int sc = state_.composer.scroll_line;
    if (cp.line < sc) sc = cp.line;
    if (cp.line >= sc + vis) sc = cp.line - vis + 1;
    int max_sc = std::max(0, cp.total_lines - vis);
    state_.composer.scroll_line = std::clamp(sc, 0, max_sc);
}

void TuiApp::composer_insert_text(const std::string& utf8) {
    if (utf8.empty()) return;
    composer_clamp_cursor();
    state_.focused_pane = 3;
    state_.input_buffer.insert(state_.input_cursor, utf8);
    state_.input_cursor += utf8.size();
    state_.composer.history_idx = -1;
    state_.composer.draft_stash.clear();
    composer_sync_scroll();
}

void TuiApp::composer_insert_newline() {
    composer_insert_text("\n");
}

void TuiApp::composer_backspace() {
    composer_clamp_cursor();
    if (state_.input_buffer.empty() && !state_.pending_attachments.empty()) {
        remove_attachment(state_.pending_attachments.size() - 1);
        return;
    }
    if (state_.input_cursor == 0) return;
    size_t prev = utf8_prev_char_pos(state_.input_buffer, state_.input_cursor);
    state_.input_buffer.erase(prev, state_.input_cursor - prev);
    state_.input_cursor = prev;
    state_.composer.history_idx = -1;
    composer_sync_scroll();
}

void TuiApp::composer_delete() {
    composer_clamp_cursor();
    if (state_.input_cursor >= state_.input_buffer.size()) return;
    size_t next = utf8_next_char_pos(state_.input_buffer, state_.input_cursor);
    state_.input_buffer.erase(state_.input_cursor, next - state_.input_cursor);
    state_.composer.history_idx = -1;
    composer_sync_scroll();
}

void TuiApp::composer_move_left() {
    composer_clamp_cursor();
    if (state_.input_cursor > 0) {
        state_.input_cursor = utf8_prev_char_pos(state_.input_buffer, state_.input_cursor);
        composer_sync_scroll();
    }
}

void TuiApp::composer_move_right() {
    composer_clamp_cursor();
    if (state_.input_cursor < state_.input_buffer.size()) {
        state_.input_cursor = utf8_next_char_pos(state_.input_buffer, state_.input_cursor);
        composer_sync_scroll();
    }
}

void TuiApp::composer_move_home() {
    composer_clamp_cursor();
    const ComposerCursorPos cp = compute_composer_cursor_pos(state_.input_buffer, state_.input_cursor);
    state_.input_cursor = cp.line_start;
    composer_sync_scroll();
}

void TuiApp::composer_move_end() {
    composer_clamp_cursor();
    const ComposerCursorPos cp = compute_composer_cursor_pos(state_.input_buffer, state_.input_cursor);
    state_.input_cursor = cp.line_end;
    composer_sync_scroll();
}

bool TuiApp::composer_move_up() {
    composer_clamp_cursor();
    const ComposerCursorPos cp = compute_composer_cursor_pos(state_.input_buffer, state_.input_cursor);
    if (cp.line <= 0 || cp.line_start == 0) return false;

    const size_t prev_end = cp.line_start - 1;
    size_t prev_start = prev_end;
    while (prev_start > 0 && state_.input_buffer[prev_start - 1] != '\n') {
        --prev_start;
    }

    size_t p = prev_start;
    int cols = 0;
    while (p < prev_end) {
        uint32_t code = 0;
        size_t adv = utf8_next_codepoint(state_.input_buffer, p, code);
        if (adv == 0) break;
        int cw = std::max(0, utf8_codepoint_width(code));
        if (cols + cw > cp.col_cols) break;
        cols += cw;
        p += adv;
    }
    state_.input_cursor = p;
    composer_sync_scroll();
    return true;
}

bool TuiApp::composer_move_down() {
    composer_clamp_cursor();
    const ComposerCursorPos cp = compute_composer_cursor_pos(state_.input_buffer, state_.input_cursor);
    if (cp.line + 1 >= cp.total_lines || cp.line_end >= state_.input_buffer.size()) return false;

    const size_t next_start = cp.line_end + 1;
    size_t next_end = state_.input_buffer.find('\n', next_start);
    if (next_end == std::string::npos) next_end = state_.input_buffer.size();

    size_t p = next_start;
    int cols = 0;
    while (p < next_end) {
        uint32_t code = 0;
        size_t adv = utf8_next_codepoint(state_.input_buffer, p, code);
        if (adv == 0) break;
        int cw = std::max(0, utf8_codepoint_width(code));
        if (cols + cw > cp.col_cols) break;
        cols += cw;
        p += adv;
    }
    state_.input_cursor = p;
    composer_sync_scroll();
    return true;
}

void TuiApp::composer_history_prev() {
    if (state_.composer.history.empty()) return;
    if (state_.composer.history_idx < 0) {
        state_.composer.draft_stash = state_.input_buffer;
        state_.composer.history_idx = static_cast<int>(state_.composer.history.size()) - 1;
    } else if (state_.composer.history_idx > 0) {
        --state_.composer.history_idx;
    } else {
        return;
    }
    state_.input_buffer = state_.composer.history[static_cast<size_t>(state_.composer.history_idx)];
    state_.input_cursor = state_.input_buffer.size();
    state_.focused_pane = 3;
    composer_sync_scroll();
}

void TuiApp::composer_history_next() {
    if (state_.composer.history_idx < 0) return;
    if (state_.composer.history_idx + 1 < static_cast<int>(state_.composer.history.size())) {
        ++state_.composer.history_idx;
        state_.input_buffer = state_.composer.history[static_cast<size_t>(state_.composer.history_idx)];
    } else {
        state_.composer.history_idx = -1;
        state_.input_buffer = state_.composer.draft_stash;
        state_.composer.draft_stash.clear();
    }
    state_.input_cursor = state_.input_buffer.size();
    state_.focused_pane = 3;
    composer_sync_scroll();
}

void TuiApp::composer_submit() {
    if (state_.input_buffer.empty() && state_.pending_attachments.empty()) return;
    std::string raw_user = state_.input_buffer;
    if (!raw_user.empty()) {
        state_.composer.push_history(raw_user);
        if (on_history_pushed) on_history_pushed(raw_user);
    }
    std::string prompt = state_.pending_attachments.empty()
                             ? raw_user
                             : format_attachments_for_prompt(state_.pending_attachments, raw_user);
    state_.input_buffer.clear();
    state_.input_cursor = 0;
    state_.composer.history_idx = -1;
    state_.composer.draft_stash.clear();
    state_.composer.scroll_line = 0;
    state_.composer.esc_meta_armed = false;
    state_.pending_attachments.clear();
    Message um;
    um.role = Role::User;
    um.content = prompt;
    state_.messages.push_back(std::move(um));
    state_.chat_scroll = 0;
    if (on_submit_prompt) on_submit_prompt(prompt);
}

bool TuiApp::activate_selected_space_row() {
    auto items = flatten_space_tree(state_.spaces);
    if (items.empty()) return true;
    int sel = std::clamp(state_.selected_space_row, 0, static_cast<int>(items.size()) - 1);
    const auto& item = items[static_cast<size_t>(sel)];
    if (item.is_space) {
        toggle_space(item.space_id);
    } else {
        select_pane(item.pane_id);
    }
    return true;
}

bool TuiApp::activate_selected_file_row() {
    if (state_.files.empty()) return true;
    int idx = std::clamp(state_.selected_file_idx, 0, static_cast<int>(state_.files.size()) - 1);
    const auto& e = state_.files[static_cast<size_t>(idx)];
    if (e.is_dir) {
        if (e.path == ".." || e.path == "../") {
            state_.status_flash = "cd ..";
            if (on_change_directory) on_change_directory("..");
        } else if (on_change_directory) {
            state_.status_flash = "cd " + e.path;
            on_change_directory(e.path);
        } else {
            toggle_dir(e.path);
        }
    } else {
        state_.status_flash = "Selected " + e.path;
    }
    return true;
}

void TuiApp::advance_next_pending_hunk(const FileDiff& diff) {
    for (int i = 0; i < static_cast<int>(diff.hunks.size()); ++i) {
        if (diff.hunks[static_cast<size_t>(i)].decision == HunkDecision::Pending) {
            state_.active_hunk_idx = i;
            return;
        }
    }
}

void TuiApp::submit_new_terminal_modal(const std::string& explicit_dir) {
    std::string dir = !explicit_dir.empty() ? explicit_dir : state_.project_path_input;
    state_.project_modal_visible = false;
    state_.status_flash = dir.empty() ? "Novo Terminal (~)" : ("Novo Terminal: " + dir);
    if (on_open_new_terminal) on_open_new_terminal(dir);
}

void TuiApp::submit_project_modal(bool git_init) {
    auto matches = filter_project_candidates(state_);
    std::string path;
    std::string agenfk_id;
    if (!matches.empty()) {
        int sel = std::clamp(state_.project_modal_sel, 0, static_cast<int>(matches.size()) - 1);
        const auto& cand = state_.project_candidates[static_cast<size_t>(matches[static_cast<size_t>(sel)])];
        if (cand.source == "terminal") {
            submit_new_terminal_modal(cand.path);
            return;
        }
        path      = cand.path;
        agenfk_id = cand.agenfk_id;
    } else if (!state_.project_path_input.empty()) {
        path = state_.project_path_input;
    }
    state_.project_modal_visible = false;
    if (!path.empty()) {
        state_.status_flash = (git_init ? "Projeto (+git init): " : "Projeto: ") + path;
        if (on_open_or_create_project) on_open_or_create_project(path, git_init, agenfk_id);
    }
}

void TuiApp::submit_model_picker_selection() {
    auto matches = filter_model_picker_items(state_);
    bool has_custom = !state_.model_picker_query.empty() && !has_exact_model_picker_match(state_);
    int n_matches = static_cast<int>(matches.size());
    int total_rows = n_matches + (has_custom ? 1 : 0);
    if (total_rows == 0) {
        state_.model_picker_visible = false;
        return;
    }
    int sel = std::clamp(state_.model_picker_sel, 0, total_rows - 1);
    std::string prof_id;
    std::string model_id;
    if (sel < n_matches) {
        const auto& it = state_.model_picker_items[static_cast<size_t>(matches[static_cast<size_t>(sel)])];
        prof_id  = it.profile_id;
        model_id = it.model_id;
    } else {
        model_id = state_.model_picker_query;
    }
    state_.model_picker_visible = false;
    if (!model_id.empty()) {
        state_.model_label = model_id;
        state_.status_flash = "Modelo: " + model_id;
        if (on_open_model_pane) on_open_model_pane(prof_id, model_id);
    }
}

void TuiApp::toggle_selected_memory_pin() {
    auto matches = filter_memory_items(state_);
    if (matches.empty()) return;
    int sel = std::clamp(state_.memory_modal_sel, 0, static_cast<int>(matches.size()) - 1);
    auto& item = state_.memory_items[static_cast<size_t>(matches[static_cast<size_t>(sel)])];
    item.pinned = !item.pinned;
    state_.status_flash = (item.pinned ? "Fixada: " : "Desfixada: ") + item.title;
    if (on_toggle_memory_pin) on_toggle_memory_pin(item.id, item.pinned);
}

void TuiApp::forget_selected_memory() {
    auto matches = filter_memory_items(state_);
    if (matches.empty()) return;
    int sel = std::clamp(state_.memory_modal_sel, 0, static_cast<int>(matches.size()) - 1);
    size_t orig_idx = static_cast<size_t>(matches[static_cast<size_t>(sel)]);
    std::string mid    = state_.memory_items[orig_idx].id;
    std::string mtitle = state_.memory_items[orig_idx].title;
    std::string mscope = state_.memory_items[orig_idx].scope;
    state_.memory_items.erase(state_.memory_items.begin() + static_cast<std::ptrdiff_t>(orig_idx));
    if (mscope == "GLOBAL" && state_.memory_global_count > 0) --state_.memory_global_count;
    else if (mscope != "GLOBAL" && state_.memory_project_count > 0) --state_.memory_project_count;
    int new_n = static_cast<int>(filter_memory_items(state_).size());
    if (new_n == 0) {
        state_.memory_modal_sel = 0;
    } else if (state_.memory_modal_sel >= new_n) {
        state_.memory_modal_sel = new_n - 1;
    }
    state_.status_flash = "Esquecida: " + mtitle;
    if (on_forget_memory) on_forget_memory(mid);
}

} // namespace wh::tui
