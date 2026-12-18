#include "tui/widgets.hpp"

#include <algorithm>
#include <cstdio>

namespace wh::tui {

std::string normalize_dir_path(const std::string& p) {
    if (p.empty()) return {};
    if (p.back() == '/') return p;
    return p + "/";
}

bool is_dir_collapsed(const WorkbenchState& st, const std::string& dir_path) {
    std::string norm = normalize_dir_path(dir_path);
    if (norm.empty()) return false;
    if (st.collapsed_dirs.count(norm) > 0 || st.collapsed_dirs.count(dir_path) > 0) return true;
    for (const auto& e : st.files) {
        if (e.is_dir && normalize_dir_path(e.path) == norm && !e.expanded) {
            return true;
        }
    }
    return false;
}

int count_hidden_descendants(const WorkbenchState& st, const std::string& dir_path) {
    std::string pref = normalize_dir_path(dir_path);
    if (pref.empty()) return 0;
    int cnt = 0;
    for (const auto& e : st.files) {
        std::string cand = e.is_dir ? normalize_dir_path(e.path) : e.path;
        if (cand.size() > pref.size() && cand.rfind(pref, 0) == 0) {
            ++cnt;
        }
    }
    return cnt;
}

std::vector<int> visible_file_indices(const WorkbenchState& st) {
    std::vector<std::string> collapsed_prefixes;
    collapsed_prefixes.reserve(st.collapsed_dirs.size() + 4);
    for (const auto& d : st.collapsed_dirs) {
        std::string norm = normalize_dir_path(d);
        if (!norm.empty()) collapsed_prefixes.push_back(std::move(norm));
    }
    for (const auto& e : st.files) {
        if (e.is_dir && !e.expanded) {
            std::string norm = normalize_dir_path(e.path);
            if (!norm.empty() &&
                std::find(collapsed_prefixes.begin(), collapsed_prefixes.end(), norm) == collapsed_prefixes.end()) {
                collapsed_prefixes.push_back(std::move(norm));
            }
        }
    }

    std::vector<int> out;
    out.reserve(st.files.size());
    for (int i = 0; i < static_cast<int>(st.files.size()); ++i) {
        const auto& e = st.files[static_cast<size_t>(i)];
        std::string cand = e.is_dir ? normalize_dir_path(e.path) : e.path;
        bool hidden = false;
        for (const auto& pref : collapsed_prefixes) {
            if (cand.size() > pref.size() && cand.rfind(pref, 0) == 0) {
                hidden = true;
                break;
            }
        }
        if (!hidden) out.push_back(i);
    }
    return out;
}

std::vector<SpaceTreeItem> flatten_space_tree(const std::vector<SpaceView>& spaces) {
    std::vector<SpaceTreeItem> items;
    for (int si = 0; si < static_cast<int>(spaces.size()); ++si) {
        const auto& sp = spaces[static_cast<size_t>(si)];
        items.push_back(SpaceTreeItem{true, si, -1, sp.id, ""});
        if (sp.expanded) {
            for (int pi = 0; pi < static_cast<int>(sp.panes.size()); ++pi) {
                items.push_back(SpaceTreeItem{false, si, pi, sp.id, sp.panes[static_cast<size_t>(pi)].id});
            }
        }
    }
    return items;
}

void render_left_sidebar(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L) {
    const Rect& r = L.left;
    if (r.w < 6 || r.h < 5) return;
    const Theme& t = st.theme;
    bool focused = (st.focused_pane == 0);
    Rgb bfg = focused ? t.border_focus : t.border;
    Rgb tfg = focused ? t.fg_bright : t.cyan;

    std::string title = focused ? "● PROJETOS" : "PROJETOS";
    scr.draw_box(r.x, r.y, r.w, r.h, title, bfg, tfg, t.bg_sidebar, true);
    if (!L.left_new_project_btn.empty()) {
        const char* np_lbl = (L.left_new_project_btn.w >= 8) ? "[+ Novo]" : "[+]";
        Rgb nbg = st.project_modal_visible ? t.bg_selection : t.bg_sidebar;
        scr.draw_text(L.left_new_project_btn.x, L.left_new_project_btn.y, L.left_new_project_btn.w,
                      np_lbl, t.green, nbg, true);
    }
    if (!L.left_collapse_btn.empty()) {
        scr.draw_text(L.left_collapse_btn.x, L.left_collapse_btn.y, L.left_collapse_btn.w,
                      "[◂]", t.cyan, t.bg_sidebar, true);
    }

    // 1. SPACES & PANES Drill-Down Tree
    if (!L.left_spaces.empty() && !st.spaces.empty()) {
        const Rect& sr = L.left_spaces;
        auto items = flatten_space_tree(st.spaces);
        int max_scroll = std::max(0, static_cast<int>(items.size()) - sr.h);
        int scroll = std::clamp(st.space_tree_scroll, 0, max_scroll);
        int sel_row = items.empty() ? 0 : std::clamp(st.selected_space_row, 0, static_cast<int>(items.size()) - 1);

        for (int row = 0; row < sr.h; ++row) {
            int idx = scroll + row;
            if (idx >= static_cast<int>(items.size())) break;
            const auto& item = items[static_cast<size_t>(idx)];
            int ry = sr.y + row;
            bool is_sel = (focused && idx == sel_row);

            if (item.is_space) {
                const auto& sp = st.spaces[static_cast<size_t>(item.space_idx)];
                bool has_wait = false;
                bool has_blk  = false;
                for (const auto& p : sp.panes) {
                    if (p.state == PaneState::Waiting) has_wait = true;
                    if (p.state == PaneState::Blocked) has_blk  = true;
                }
                Rgb row_bg = is_sel ? t.bg_selection : t.bg_sidebar;
                if (is_sel) scr.fill_rect(sr.x, ry, sr.w, 1, row_bg, t.fg_bright);

                std::string arrow = sp.expanded ? "▾ " : "▸ ";
                std::string right_badge;
                Rgb rbfg = t.yellow;
                if (!sp.expanded && has_blk)       { right_badge = " [BLK]";  rbfg = t.red; }
                else if (!sp.expanded && has_wait) { right_badge = " [WAIT]"; rbfg = t.yellow; }

                int rbw = utf8_display_width(right_badge);
                int left_w = std::max(0, sr.w - rbw);

                int cx = sr.x;
                cx += scr.draw_text(cx, ry, left_w, arrow, t.cyan, row_bg, true);
                std::string label = sp.name + " (" + std::to_string(sp.panes.size()) + ")";
                scr.draw_text(cx, ry, std::max(0, left_w - (cx - sr.x)), label,
                              t.fg_bright, row_bg, true);
                if (!right_badge.empty() && rbw <= sr.w) {
                    scr.draw_text(sr.x + sr.w - rbw, ry, rbw, right_badge, rbfg, row_bg, true);
                }
            } else {
                const auto& pane = st.spaces[static_cast<size_t>(item.space_idx)]
                                       .panes[static_cast<size_t>(item.pane_idx)];
                bool is_active    = (!st.active_pane_id.empty() && pane.id == st.active_pane_id);
                bool is_secondary = (st.layout.pane_split == PaneSplitMode::SplitVertical &&
                                     !st.secondary_pane_id.empty() && pane.id == st.secondary_pane_id);
                Rgb row_bg = (is_sel || is_active) ? t.bg_selection : t.bg_sidebar;
                if (is_sel || is_active) scr.fill_rect(sr.x, ry, sr.w, 1, row_bg, t.fg_bright);

                std::string dot = "○ ";
                std::string badge = "[idle]";
                Rgb dot_fg = t.fg_dim;
                Rgb bdg_fg = t.fg_dim;
                bool bdg_bold = false;
                switch (pane.state) {
                    case PaneState::Working:
                        dot = "● "; dot_fg = t.green;  badge = "[work]"; bdg_fg = t.cyan;   break;
                    case PaneState::Waiting:
                        dot = "! "; dot_fg = t.yellow; badge = "[WAIT]"; bdg_fg = t.yellow; bdg_bold = true; break;
                    case PaneState::Blocked:
                        dot = "✖ "; dot_fg = t.red;    badge = "[BLK]";  bdg_fg = t.red;    bdg_bold = true; break;
                    case PaneState::Done:
                        dot = "○ "; dot_fg = t.green;  badge = "[done]"; bdg_fg = t.green;  break;
                    case PaneState::Idle:
                    default:
                        dot = "○ "; dot_fg = t.fg_dim; badge = "[idle]"; bdg_fg = t.fg_dim; break;
                }

                int bw = utf8_display_width(badge);
                int name_avail = std::max(0, sr.w - bw - 1);
                int cx = sr.x;
                cx += scr.draw_text(cx, ry, name_avail, is_active ? "▸ " : "  ",
                                    is_active ? t.accent : t.fg_dim, row_bg, is_active);

                if (pane.agent_kind == "terminal") {
                    cx += scr.draw_text(cx, ry, std::max(0, name_avail - (cx - sr.x)), "$ ",
                                        t.yellow, row_bg, true);
                } else {
                    cx += scr.draw_text(cx, ry, std::max(0, name_avail - (cx - sr.x)), dot, dot_fg, row_bg, true);
                    std::string ktag;
                    Rgb kfg = t.fg_dim;
                    if (pane.agent_kind == "claude")        { ktag = "CL "; kfg = t.orange; }
                    else if (pane.agent_kind == "codex")    { ktag = "CX "; kfg = t.green;  }
                    else if (pane.agent_kind == "gemini")   { ktag = "GM "; kfg = t.cyan;   }
                    else if (pane.agent_kind == "warpgrid") { ktag = "WG "; kfg = t.purple; }
                    if (!ktag.empty() && name_avail - (cx - sr.x) >= 6) {
                        cx += scr.draw_text(cx, ry, std::max(0, name_avail - (cx - sr.x)), ktag, kfg, row_bg, true);
                    }
                }

                std::string ptext = pane.name;
                if (!pane.title.empty()) ptext += " " + pane.title;
                Rgb text_fg = is_active ? t.fg_bright : (is_secondary ? t.cyan : t.fg);
                scr.draw_text(cx, ry, std::max(0, name_avail - (cx - sr.x)), ptext,
                              text_fg, row_bg, is_active);
                if (bw <= sr.w) {
                    scr.draw_text(sr.x + sr.w - bw, ry, bw, badge, bdg_fg, row_bg, bdg_bold);
                }
            }
        }
    }

    // 1b. 1-Click Quick-Pane Bar inside PROJETOS: +Term +Agente +Modelo
    if (!L.quick_pane_bar.empty()) {
        const Rect& qb = L.quick_pane_bar;
        scr.fill_rect(qb.x, qb.y, qb.w, 1, t.bg_sidebar, t.fg_dim);
        std::string lbls[5];
        int gap = 1;
        quick_pane_button_labels(qb.w, lbls, gap);
        const Rgb btn_fgs[5] = {t.yellow, t.cyan, t.fg_dim, t.fg_dim, t.purple};
        for (int i = 0; i < 5; ++i) {
            if (lbls[i].empty()) continue;
            const Rect& br = (i < 4) ? L.quick_pane_btns[i] : L.left_btn_model;
            if (br.empty()) continue;
            scr.fill_rect(br.x, br.y, br.w, 1, t.bg_input, btn_fgs[i]);
            scr.draw_text(br.x, br.y, br.w, lbls[i], btn_fgs[i], t.bg_input, true);
        }
    }

    // 2. Compact Tabbed Sub-Section: FILES | STEPS | CKPT | MCP
    if (!L.left_subtab_hdr.empty()) {
        const Rect& hr = L.left_subtab_hdr;
        scr.draw_hline(hr.x, hr.y, hr.w, "─", t.border, t.bg_sidebar);
        int tab = std::clamp(st.sidebar_subtab, 0, 3);
        bool wide = (hr.w >= 28);
        const char* wide_labels[4]  = {" FILES ", " STEPS ", " CKPT ", " MCP "};
        const char* tight_labels[4] = {"FILES", "STEPS", "CKPT", "MCP"};
        for (int ti = 0; ti < 4; ++ti) {
            const Rect& tr = L.left_subtab_rects[ti];
            if (tr.empty()) continue;
            bool active = (ti == tab);
            Rgb fg = active ? t.fg_bright : t.fg_dim;
            Rgb bg = active ? t.bg_selection : t.bg_sidebar;
            scr.draw_text(tr.x, tr.y, tr.w, wide ? wide_labels[ti] : tight_labels[ti], fg, bg, active);
            int sep_x = tr.x + tr.w;
            if (ti < 3 && sep_x < hr.x + hr.w) {
                scr.draw_text(sep_x, hr.y, 1, "│", t.border, t.bg_sidebar);
            }
        }
    }

    if (!L.left_subtab_body.empty()) {
        const Rect& br = L.left_subtab_body;
        int tab = std::clamp(st.sidebar_subtab, 0, 3);
        if (tab == 0) {
            // Collapsible Directory Tree Files Explorer
            auto vis = visible_file_indices(st);
            int max_sc = std::max(0, static_cast<int>(vis.size()) - 1);
            int scroll = std::clamp(st.explorer_scroll, 0, max_sc);
            for (int row = 0; row < br.h; ++row) {
                int vidx = scroll + row;
                if (vidx >= static_cast<int>(vis.size())) break;
                int orig_idx = vis[static_cast<size_t>(vidx)];
                const auto& e = st.files[static_cast<size_t>(orig_idx)];
                bool sel = (orig_idx == st.selected_file_idx);
                Rgb row_bg = sel ? t.bg_selection : t.bg_sidebar;
                if (sel) scr.fill_rect(br.x, br.y + row, br.w, 1, row_bg, t.fg_bright);

                std::string indent(static_cast<size_t>(std::max(0, e.depth)) * 2, ' ');
                int cx = br.x;
                if (!indent.empty()) {
                    cx += scr.draw_text(cx, br.y + row, br.w - (cx - br.x), indent, t.fg_dim, row_bg);
                }
                if (e.is_dir) {
                    bool collapsed = is_dir_collapsed(st, e.path);
                    const char* arrow = collapsed ? "▸ " : "▾ ";
                    cx += scr.draw_text(cx, br.y + row, br.w - (cx - br.x), arrow, t.cyan, row_bg, true);
                    std::string dname = (!e.display.empty() && e.display.back() == '/')
                                            ? e.display
                                            : (e.display + "/");
                    if (collapsed) {
                        int hidden_n = count_hidden_descendants(st, e.path);
                        dname += " (" + std::to_string(hidden_n) + ")";
                    }
                    scr.draw_text(cx, br.y + row, br.w - (cx - br.x), dname, t.fg_bright, row_bg, true);
                } else {
                    if (e.git_badge != ' ' && e.git_badge != '\0') {
                        Rgb badge_fg = t.fg_dim;
                        if (e.git_badge == 'M') badge_fg = t.yellow;
                        else if (e.git_badge == 'A') badge_fg = t.green;
                        else if (e.git_badge == '?') badge_fg = t.cyan;
                        std::string b(1, e.git_badge);
                        b.push_back(' ');
                        cx += scr.draw_text(cx, br.y + row, br.w - (cx - br.x), b, badge_fg, row_bg, true);
                    } else {
                        cx += scr.draw_text(cx, br.y + row, br.w - (cx - br.x), "  ", t.fg_dim, row_bg);
                    }
                    scr.draw_text(cx, br.y + row, br.w - (cx - br.x), e.display,
                                  sel ? t.fg_bright : t.fg, row_bg, sel);
                }
            }
        } else if (tab == 1) {
            // Plan Steps (live checklist + click/Enter toggle + [Limpar])
            if (st.steps.empty()) {
                scr.draw_text(br.x, br.y, br.w, "(nenhum passo ainda)", t.fg_dim, t.bg_sidebar, false, true);
                if (br.h >= 2) {
                    scr.draw_text(br.x, br.y + 1, br.w, "Passos surgem ao rodar", t.fg_dim, t.bg_sidebar);
                }
                if (br.h >= 3) {
                    scr.draw_text(br.x, br.y + 2, br.w, "ou via /step <texto>", t.cyan, t.bg_sidebar);
                }
            } else {
                int done_cnt = 0;
                for (const auto& s : st.steps) {
                    if (s.status == StepStatus::Done) ++done_cnt;
                }
                std::string hdr = std::to_string(done_cnt) + "/" + std::to_string(st.steps.size()) + " ok";
                const std::string clr = "[Limpar]";
                int clr_w = utf8_display_width(clr);
                scr.fill_rect(br.x, br.y, br.w, 1, t.bg_input, t.fg_dim);
                scr.draw_text(br.x, br.y, std::max(0, br.w - clr_w - 1), hdr, t.cyan, t.bg_input, true);
                if (clr_w < br.w) {
                    scr.draw_text(br.x + br.w - clr_w, br.y, clr_w, clr, t.fg_dim, t.bg_input);
                }
                int max_sc = std::max(0, static_cast<int>(st.steps.size()) - 1);
                int scroll = std::clamp(st.steps_scroll, 0, max_sc);
                for (int row = 1; row < br.h; ++row) {
                    int idx = scroll + (row - 1);
                    if (idx >= static_cast<int>(st.steps.size())) break;
                    const auto& s = st.steps[static_cast<size_t>(idx)];
                    bool sel = (idx == st.selected_step_idx && st.focused_pane == 0 && st.sidebar_focus_section == 1);
                    Rgb row_bg = sel ? t.bg_selection : t.bg_sidebar;
                    if (sel) scr.fill_rect(br.x, br.y + row, br.w, 1, row_bg, t.fg_bright);

                    std::string mark = "[ ] ";
                    Rgb mfg = t.fg_dim;
                    if (s.status == StepStatus::Done)            { mark = "[x] "; mfg = t.green; }
                    else if (s.status == StepStatus::InProgress) { mark = "[>] "; mfg = t.yellow; }
                    else if (s.status == StepStatus::Failed)     { mark = "[!] "; mfg = t.red; }
                    else if (s.status == StepStatus::Skipped)    { mark = "[-] "; mfg = t.fg_dim; }
                    int cx = br.x;
                    cx += scr.draw_text(cx, br.y + row, br.w, mark, mfg, row_bg,
                                        s.status == StepStatus::InProgress || sel);
                    scr.draw_text(cx, br.y + row, br.w - (cx - br.x), s.title,
                                  (s.status == StepStatus::InProgress || sel) ? t.fg_bright : t.fg,
                                  row_bg, sel);
                }
            }
        } else if (tab == 2) {
            // Checkpoints: Row 0 = clickable [+ Novo Checkpoint], Rows 1..N = newest-first list
            bool new_sel = (st.selected_ckpt_idx == 0 && st.focused_pane == 0 && st.sidebar_focus_section == 1);
            Rgb new_bg = new_sel ? t.bg_selection : t.bg_input;
            scr.fill_rect(br.x, br.y, br.w, 1, new_bg, t.green);
            scr.draw_text(br.x, br.y, br.w, "[+ Novo Checkpoint]", t.green, new_bg, true);

            if (st.checkpoints.empty()) {
                if (br.h >= 2) {
                    scr.draw_text(br.x, br.y + 1, br.w, "(nenhum checkpoint ainda)", t.fg_dim, t.bg_sidebar, false, true);
                }
                if (br.h >= 3) {
                    scr.draw_text(br.x, br.y + 2, br.w, "Auto-criado em edicoes", t.fg_dim, t.bg_sidebar);
                }
                if (br.h >= 4) {
                    scr.draw_text(br.x, br.y + 3, br.w, "ou clique acima / /ckpt", t.cyan, t.bg_sidebar);
                }
            } else {
                const int total = static_cast<int>(st.checkpoints.size());
                int max_sc = std::max(0, total - 1);
                int scroll = std::clamp(st.ckpt_scroll, 0, max_sc);
                for (int row = 1; row < br.h; ++row) {
                    int rev_idx = scroll + (row - 1);
                    if (rev_idx >= total) break;
                    const auto& c = st.checkpoints[static_cast<size_t>(total - 1 - rev_idx)];
                    const bool armed = (st.pending_restore_ckpt_id != 0 && st.pending_restore_ckpt_id == c.id);
                    const bool sel = (st.selected_ckpt_idx == rev_idx + 1 &&
                                      st.focused_pane == 0 && st.sidebar_focus_section == 1);
                    Rgb row_bg = armed ? t.bg_selection : (sel ? t.bg_selection : t.bg_sidebar);
                    if (sel || armed) scr.fill_rect(br.x, br.y + row, br.w, 1, row_bg, t.fg_bright);

                    std::string tag = armed ? "[Confirmar?]" : (sel ? "[Restaurar]" : "");
                    int tag_w = utf8_display_width(tag);
                    int avail = (tag_w > 0 && tag_w + 6 < br.w) ? (br.w - tag_w - 1) : br.w;

                    std::string id_str = "#" + std::to_string(c.id) + " ";
                    int cx = br.x;
                    cx += scr.draw_text(cx, br.y + row, avail, id_str, armed ? t.yellow : t.purple, row_bg, true);
                    scr.draw_text(cx, br.y + row, std::max(0, avail - (cx - br.x)), c.label,
                                  (sel || armed) ? t.fg_bright : t.fg, row_bg, armed);
                    if (tag_w > 0 && tag_w + 6 < br.w) {
                        scr.draw_text(br.x + br.w - tag_w, br.y + row, tag_w, tag,
                                      armed ? t.yellow : t.cyan, row_bg, armed);
                    }
                }
            }
        } else {
            // MCP & Integrations
            if (st.integrations.empty()) {
                scr.draw_text(br.x, br.y, br.w, "(nenhuma integracao)", t.fg_dim, t.bg_sidebar, false, true);
            } else {
                int max_sc = std::max(0, static_cast<int>(st.integrations.size()) - 1);
                int scroll = std::clamp(st.mcp_scroll, 0, max_sc);
                for (int row = 0; row < br.h; ++row) {
                    int idx = scroll + row;
                    if (idx >= static_cast<int>(st.integrations.size())) break;
                    const auto& ig = st.integrations[static_cast<size_t>(idx)];
                    const char* dot = "○ ";
                    Rgb dfg = t.yellow;
                    if (!ig.enabled) {
                        dot = "✗ ";
                        dfg = t.red;
                    } else if (ig.connected) {
                        dot = "● ";
                        dfg = t.green;
                    }
                    std::string tag = ig.status_text.empty() ? ig.source : ig.status_text;
                    int tw = utf8_display_width(tag);
                    int name_max = std::max(0, br.w - tw - 3);
                    int cx = br.x;
                    cx += scr.draw_text(cx, br.y + row, br.w, dot, dfg, t.bg_sidebar, true);
                    scr.draw_text(cx, br.y + row, name_max, ig.name,
                                  ig.enabled ? t.fg_bright : t.fg_dim, t.bg_sidebar, ig.enabled && ig.connected);
                    if (!tag.empty() && tw + 2 < br.w) {
                        scr.draw_text(br.x + br.w - tw, br.y + row, tw, tag,
                                      ig.enabled ? t.fg_dim : t.red, t.bg_sidebar);
                    }
                }
            }
        }
    }

    // 3. Bottom-Left Corner Live Cockpit (DEFAULT!)
    if (!L.left_cockpit.empty()) {
        render_left_bottom_cockpit(scr, st, L.left_cockpit);
    }
}

} // namespace wh::tui
