#include "tui/widgets.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace wh::tui {

int fuzzy_score(const std::string& query, const std::string& candidate) {
    if (query.empty()) return 1;
    if (candidate.empty()) return -1;

    auto lower = [](unsigned char c) -> char {
        return static_cast<char>(std::tolower(c));
    };

    if (query.size() == candidate.size()) {
        bool eq = true;
        for (size_t i = 0; i < query.size(); ++i) {
            if (lower(static_cast<unsigned char>(query[i])) !=
                lower(static_cast<unsigned char>(candidate[i]))) {
                eq = false;
                break;
            }
        }
        if (eq) return 1000;
    }

    size_t last_slash = candidate.find_last_of('/');
    size_t qi = 0;
    int score = 0;
    int consecutive = 0;
    int prev_match = -2;

    for (size_t ci = 0; ci < candidate.size() && qi < query.size(); ++ci) {
        char qc = lower(static_cast<unsigned char>(query[qi]));
        char cc = lower(static_cast<unsigned char>(candidate[ci]));
        if (qc == cc) {
            score += 10;
            if (query[qi] == candidate[ci]) score += 3;
            if (ci == 0) score += 35;

            if (ci > 0) {
                char prev = candidate[ci - 1];
                if (prev == '/' || prev == '_' || prev == '-' || prev == '.' || prev == ' ') {
                    score += 22;
                } else if (std::islower(static_cast<unsigned char>(prev)) &&
                           std::isupper(static_cast<unsigned char>(candidate[ci]))) {
                    score += 18;
                }
            }

            if (last_slash != std::string::npos && ci > last_slash) {
                score += 12;
                if (ci == last_slash + 1 && qi == 0) score += 25;
            }

            if (static_cast<int>(ci) == prev_match + 1) {
                ++consecutive;
                score += 14 + consecutive * 3;
            } else {
                if (prev_match >= 0) {
                    int gap = static_cast<int>(ci) - prev_match - 1;
                    score -= std::min(gap, 12);
                }
                consecutive = 0;
            }

            prev_match = static_cast<int>(ci);
            ++qi;
        }
    }

    if (qi < query.size()) return -1;

    score -= static_cast<int>(candidate.size() - query.size()) / 2;
    return std::max(1, score);
}

std::vector<PaletteCommand> default_palette_commands() {
    return {
        {"open_project",             "Abrir / Novo Projeto",                            "Ctrl+E",       "Projetos"},
        {"open_agenfk",              "AgenFK Board (Cards do Projeto)",                 "Ctrl+F",       "AgenFK"},
        {"open_model_picker",        "Escolher Modelo (Gemini/DeepInfra/OpenRouter/Local)", "F6 / Alt+M", "Modelos"},
        {"open_memory_modal",        "Memoria Soberana (Global & Projeto)",             "Ctrl+Y",       "Memoria"},
        {"add_dgx_spark_server",     "Adicionar Servidor Local/LAN (IP:Porta / WarpGrid / DGX Spark)", "/server", "Profiles"},
        {"new_pane_terminal",        "Nova Pane: Terminal ($)",                         "",             "Projetos"},
        {"open_setup",               "Setup & Connections (Accounts / Models)",         "F4",           "Profiles"},
        {"toggle_agentcenter",       "Toggle AgentCenter Mini (On-Demand, 0% CPU)",     "F5",           "Insights"},
        {"open_help",                "Quick Help & Shortcuts Guide",                    "?",            "App"},
        {"cycle_execution_mode",     "Alternar Modo de Execucao (PLAN / MANUAL / AUTO)", "Shift+Tab",   "Modo"},
        {"dock_cockpit_left_bottom", "Dock Cockpit: Left-Bottom",                       "Ctrl+G",       "Layout"},
        {"dock_cockpit_right",       "Dock Cockpit: Right",                             "",             "Layout"},
        {"dock_cockpit_bottom",      "Dock Cockpit: Bottom",                            "",             "Layout"},
        {"dock_cockpit_hidden",      "Dock Cockpit: Hide",                              "",             "Layout"},
        {"toggle_split_pane",        "Toggle Split Pane (Single/Vertical)",             "Ctrl+\\",      "Layout"},
        {"toggle_zoom",              "Toggle Pane Zoom (Herdr Fullscreen)",             "Alt+Z",        "Layout"},
        {"toggle_copy_on_select",    "Toggle Auto-Copy on Select (Herdr)",              "/copy-mode",   "Clipboard"},
        {"copy_last_reply",          "Copy Last Assistant Reply",                       "/copy",        "Clipboard"},
        {"cycle_sidebar_subtab",     "Cycle Sidebar Sub-Tab (Files/Steps/Ckpt/MCP)",    "Tab",          "Layout"},
        {"new_pane",                 "New Pane in Space",                               "Ctrl+N",       "Spaces"},
        {"close_pane",               "Close Active Pane",                               "Ctrl+W",       "Spaces"},
        {"cycle_profile",            "Switch Account / Subscription Profile",           "Ctrl+U",       "Profiles"},
        {"run_insights",             "Run Diagnostics & Guarded Briefing",              "",             "Insights"},
        {"save_layout",              "Save Layout to Config",                           "Ctrl+S",       "Layout"},
        {"toggle_explorer",          "Toggle Explorer",                                 "Ctrl+B",       "View"},
        {"toggle_cockpit",           "Toggle Cockpit",                                  "Ctrl+Shift+C", "View"},
        {"toggle_terminal",          "Toggle Terminal",                                 "Ctrl+J",       "View"},
        {"theme_dark_plus",          "Switch Theme: Dark+",                             "",             "Theme"},
        {"theme_monokai",            "Switch Theme: Monokai",                           "",             "Theme"},
        {"theme_solarized",          "Switch Theme: Solarized",                         "",             "Theme"},
        {"theme_high_contrast",      "Switch Theme: High Contrast",                     "",             "Theme"},
        {"create_checkpoint",        "Create Checkpoint",                               "",             "Workspace"},
        {"restore_checkpoint",       "Restore Latest Checkpoint",                       "z",            "Workspace"},
        {"manual_handoff",           "Trigger Manual Handoff",                          "",             "Compaction"},
        {"show_demo_diff",           "Show Demo Diff",                                  "",             "Diff"},
        {"quit",                     "Quit warp-harness",                               "Ctrl+Q",       "App"}
    };
}

std::vector<int> filter_project_candidates(const WorkbenchState& st) {
    struct Scored { int idx; int score; };
    std::vector<Scored> matches;
    matches.reserve(st.project_candidates.size());
    for (int i = 0; i < static_cast<int>(st.project_candidates.size()); ++i) {
        const auto& c = st.project_candidates[static_cast<size_t>(i)];
        if (st.project_path_input.empty()) {
            matches.push_back({i, 1});
            continue;
        }
        int s1 = fuzzy_score(st.project_path_input, c.name);
        int s2 = fuzzy_score(st.project_path_input, c.path);
        int best = std::max(s1, s2);
        if (best >= 0) matches.push_back({i, best});
    }
    if (!st.project_path_input.empty()) {
        std::stable_sort(matches.begin(), matches.end(), [](const Scored& a, const Scored& b) {
            return a.score > b.score;
        });
    }
    std::vector<int> out;
    out.reserve(matches.size());
    for (const auto& m : matches) out.push_back(m.idx);
    return out;
}

std::vector<int> filter_model_picker_items(const WorkbenchState& st) {
    struct Scored { int idx; int score; };
    std::vector<Scored> matches;
    matches.reserve(st.model_picker_items.size());
    for (int i = 0; i < static_cast<int>(st.model_picker_items.size()); ++i) {
        const auto& it = st.model_picker_items[static_cast<size_t>(i)];
        if (st.model_picker_query.empty()) {
            matches.push_back({i, 1});
            continue;
        }
        int s1 = fuzzy_score(st.model_picker_query, it.model_id);
        int s2 = fuzzy_score(st.model_picker_query, it.provider_label);
        int s3 = fuzzy_score(st.model_picker_query, it.profile_id);
        int s4 = fuzzy_score(st.model_picker_query, it.badge);
        int best = std::max({s1, s2, s3, s4});
        if (best >= 0) matches.push_back({i, best});
    }
    if (!st.model_picker_query.empty()) {
        std::stable_sort(matches.begin(), matches.end(), [](const Scored& a, const Scored& b) {
            return a.score > b.score;
        });
    }
    std::vector<int> out;
    out.reserve(matches.size());
    for (const auto& m : matches) out.push_back(m.idx);
    return out;
}

bool has_exact_model_picker_match(const WorkbenchState& st) {
    if (st.model_picker_query.empty()) return true;
    auto eq_ci = [](const std::string& a, const std::string& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) !=
                std::tolower(static_cast<unsigned char>(b[i]))) {
                return false;
            }
        }
        return true;
    };
    for (const auto& it : st.model_picker_items) {
        if (eq_ci(st.model_picker_query, it.model_id)) return true;
    }
    return false;
}

std::vector<int> filter_memory_items(const WorkbenchState& st) {
    struct Scored { int idx; int score; };
    std::vector<Scored> matches;
    matches.reserve(st.memory_items.size());
    for (int i = 0; i < static_cast<int>(st.memory_items.size()); ++i) {
        const auto& m = st.memory_items[static_cast<size_t>(i)];
        if (st.memory_modal_query.empty()) {
            matches.push_back({i, 1});
            continue;
        }
        int s1 = fuzzy_score(st.memory_modal_query, m.title);
        int s2 = fuzzy_score(st.memory_modal_query, m.content);
        int s3 = fuzzy_score(st.memory_modal_query, m.category);
        int s4 = fuzzy_score(st.memory_modal_query, m.scope);
        int s5 = fuzzy_score(st.memory_modal_query, m.source_model);
        int best = std::max({s1, s2, s3, s4, s5});
        if (best >= 0) matches.push_back({i, best});
    }
    if (!st.memory_modal_query.empty()) {
        std::stable_sort(matches.begin(), matches.end(), [](const Scored& a, const Scored& b) {
            return a.score > b.score;
        });
    }
    std::vector<int> out;
    out.reserve(matches.size());
    for (const auto& m : matches) out.push_back(m.idx);
    return out;
}

std::vector<int> filter_quick_open(const WorkbenchState& st) {
    struct Scored { int idx; int score; };
    std::vector<Scored> matches;
    for (int i = 0; i < static_cast<int>(st.files.size()); ++i) {
        if (st.files[static_cast<size_t>(i)].is_dir) continue;
        int sc = fuzzy_score(st.quick_open_query, st.files[static_cast<size_t>(i)].path);
        if (sc >= 0) matches.push_back({i, sc});
    }
    std::stable_sort(matches.begin(), matches.end(), [](const Scored& a, const Scored& b) {
        return a.score > b.score;
    });
    std::vector<int> out;
    out.reserve(matches.size());
    for (const auto& m : matches) out.push_back(m.idx);
    return out;
}

std::vector<PaletteCommand> filter_palette_commands(const std::string& query) {
    auto all = default_palette_commands();
    if (query.empty()) return all;

    struct Scored { PaletteCommand cmd; int score; };
    std::vector<Scored> matches;
    for (auto& c : all) {
        std::string hay = c.category + ": " + c.label;
        int s1 = fuzzy_score(query, c.label);
        int s2 = fuzzy_score(query, hay);
        int s3 = fuzzy_score(query, c.id);
        int best = std::max({s1, s2, s3});
        if (best >= 0) matches.push_back({std::move(c), best});
    }
    std::stable_sort(matches.begin(), matches.end(), [](const Scored& a, const Scored& b) {
        return a.score > b.score;
    });
    std::vector<PaletteCommand> out;
    out.reserve(matches.size());
    for (auto& m : matches) out.push_back(std::move(m.cmd));
    return out;
}

void render_quick_open_modal(Screen& scr, const WorkbenchState& st) {
    if (!st.quick_open_visible) return;
    const Theme& t = st.theme;
    int W = scr.width();
    int H = scr.height();
    int mw = is_mobile_viewport(W, H)
                 ? std::min(W, std::max(std::min(W, 24), std::min(W - 2, 68)))
                 : std::clamp(W - 12, 24, 68);
    int mh = is_mobile_viewport(W, H)
                 ? std::min(H, std::max(std::min(H, 6), std::min(H - 2, 14)))
                 : std::clamp(H - 8, 6, 14);
    int mx = std::max(0, (W - mw) / 2);
    int my = std::max(1, (H - mh) / 4);

    scr.draw_box(mx, my, mw, mh, "QUICK OPEN (Ctrl+P)", t.accent, t.fg_bright, t.bg_sidebar, true);
    int ix = mx + 1;
    int iw = mw - 2;
    scr.fill_rect(ix, my + 1, iw, 1, t.bg_input, t.fg_bright);
    scr.draw_text(ix, my + 1, iw, "> " + st.quick_open_query + "█", t.fg_bright, t.bg_input, true);

    auto matches = filter_quick_open(st);
    int list_h = mh - 3;
    int sel = matches.empty() ? 0 : std::clamp(st.quick_open_sel, 0, static_cast<int>(matches.size()) - 1);
    int start = std::max(0, sel - list_h + 1);

    for (int row = 0; row < list_h; ++row) {
        int ry = my + 2 + row;
        int mi = start + row;
        if (mi >= static_cast<int>(matches.size())) break;
        const auto& f = st.files[static_cast<size_t>(matches[static_cast<size_t>(mi)])];
        bool is_sel = (mi == sel);
        Rgb bg = is_sel ? t.bg_selection : t.bg_sidebar;
        scr.fill_rect(ix, ry, iw, 1, bg, t.fg);
        std::string badge = (f.git_badge != ' ' && f.git_badge != '\0')
                                ? (std::string(1, f.git_badge) + " ")
                                : "  ";
        int cx = ix + 1;
        cx += scr.draw_text(cx, ry, iw - 2, badge, t.yellow, bg, true);
        scr.draw_text(cx, ry, ix + iw - cx, f.path, is_sel ? t.fg_bright : t.fg, bg, is_sel);
    }
}

void render_palette_modal(Screen& scr, const WorkbenchState& st) {
    if (!st.palette_visible) return;
    const Theme& t = st.theme;
    int W = scr.width();
    int H = scr.height();
    int mw = is_mobile_viewport(W, H)
                 ? std::min(W, std::max(std::min(W, 28), std::min(W - 2, 76)))
                 : std::clamp(W - 12, 28, 76);
    int mh = is_mobile_viewport(W, H)
                 ? std::min(H, std::max(std::min(H, 6), std::min(H - 2, 16)))
                 : std::clamp(H - 8, 6, 16);
    int mx = std::max(0, (W - mw) / 2);
    int my = std::max(1, (H - mh) / 4);

    scr.draw_box(mx, my, mw, mh, "COMMAND PALETTE (F1 / Ctrl+Shift+P)", t.accent, t.fg_bright, t.bg_sidebar, true);
    int ix = mx + 1;
    int iw = mw - 2;
    scr.fill_rect(ix, my + 1, iw, 1, t.bg_input, t.fg_bright);
    scr.draw_text(ix, my + 1, iw, "> " + st.palette_query + "█", t.fg_bright, t.bg_input, true);

    auto cmds = filter_palette_commands(st.palette_query);
    int list_h = mh - 3;
    int sel = cmds.empty() ? 0 : std::clamp(st.palette_sel, 0, static_cast<int>(cmds.size()) - 1);
    int start = std::max(0, sel - list_h + 1);

    for (int row = 0; row < list_h; ++row) {
        int ry = my + 2 + row;
        int ci = start + row;
        if (ci >= static_cast<int>(cmds.size())) break;
        const auto& cmd = cmds[static_cast<size_t>(ci)];
        bool is_sel = (ci == sel);
        Rgb bg = is_sel ? t.bg_selection : t.bg_sidebar;
        scr.fill_rect(ix, ry, iw, 1, bg, t.fg);

        std::string label = "[" + cmd.category + "] " + cmd.label;
        int sw = utf8_display_width(cmd.shortcut);
        scr.draw_text(ix + 1, ry, std::max(0, iw - sw - 3), label,
                      is_sel ? t.fg_bright : t.fg, bg, is_sel);
        if (!cmd.shortcut.empty() && sw + 2 < iw) {
            scr.draw_text(ix + iw - sw - 1, ry, sw, cmd.shortcut, t.cyan, bg, false);
        }
    }
}

void render_setup_modal(Screen& scr, const WorkbenchState& st) {
    if (!st.setup_modal_visible) return;
    const Theme& t = st.theme;
    Rect mr = compute_setup_modal_rect(scr.width(), scr.height());
    int mx = mr.x;
    int my = mr.y;
    int mw = mr.w;
    int mh = mr.h;

    scr.draw_box(mx, my, mw, mh, "SETUP & CONEXOES (F4) — Contas & Modelos", t.accent, t.fg_bright, t.bg_sidebar, true);
    int ix = mx + 1;
    int iw = mw - 2;
    int y  = my + 1;

    // Subtitle explaining single-account automatic Default
    std::string def_name = st.default_profile_id.empty() ? "(auto)" : st.default_profile_id;
    scr.draw_text(ix + 1, y++, iw - 2,
                  "Default atual: " + def_name + "  (usado automaticamente em todos os projetos)",
                  t.cyan, t.bg_sidebar, true);
    scr.draw_hline(ix, y++, iw, "─", t.border, t.bg_sidebar);

    int footer_h = 3; // 1 detail hint line + 2 keybinding lines
    int list_h   = std::max(1, (my + mh - 1 - footer_h) - y);
    int n_prof   = static_cast<int>(st.available_profiles.size());
    int sel      = n_prof == 0 ? 0 : std::clamp(st.setup_modal_sel, 0, n_prof - 1);
    int start    = std::max(0, sel - list_h + 1);

    if (n_prof == 0) {
        scr.draw_text(ix + 1, y, iw - 2, "(Nenhum perfil encontrado — pressione [d] para auto-detectar)",
                      t.fg_dim, t.bg_sidebar, false, true);
    } else {
        for (int row = 0; row < list_h; ++row) {
            int pi = start + row;
            if (pi >= n_prof) break;
            const auto& p = st.available_profiles[static_cast<size_t>(pi)];
            int ry = y + row;
            bool is_sel = (pi == sel);
            bool is_def = (!st.default_profile_id.empty() && p.id == st.default_profile_id);
            Rgb bg = is_sel ? t.bg_selection : t.bg_sidebar;
            scr.fill_rect(ix, ry, iw, 1, bg, t.fg);

            int cx = ix + 1;
            const bool show_check = is_def || p.detected_ready;
            cx += scr.draw_text(cx, ry, iw - (cx - ix), show_check ? "✓ " : "○ ",
                                show_check ? t.green : t.fg_dim, bg, true);

            std::string cat_badge = is_def ? "[Default]" : ("[" + (p.category.empty() ? "Perfil" : p.category) + "]");
            Rgb cat_fg = is_def ? t.green : (p.category == "Local" ? t.cyan : (p.category == "Nuvem" ? t.purple : t.yellow));
            cx += scr.draw_text(cx, ry, iw - (cx - ix), cat_badge + " ", cat_fg, bg, true);

            std::string main_txt = p.label.empty() ? p.id : p.label;
            if (!p.model.empty()) main_txt += " · " + p.model;

            std::string hint = p.status_hint;
            int hint_max = std::min(30, std::max(0, iw / 3));
            int hw = std::min(hint_max, utf8_display_width(hint));
            int main_w = std::max(0, (ix + iw - 1 - hw - 1) - cx);
            scr.draw_text(cx, ry, main_w, main_txt, is_sel ? t.fg_bright : t.fg, bg, is_sel);

            if (!hint.empty() && hw > 4) {
                scr.draw_text(ix + iw - 1 - hw, ry, hw, hint,
                              p.detected_ready ? t.green : t.fg_dim, bg);
            }
        }
    }

    // Selected profile status_hint detail bar (or inline input bar) + footer instructions
    int fy = my + mh - 1 - footer_h;
    if (fy > y) {
        if (st.setup_input_mode == 1) {
            scr.fill_rect(ix, fy, iw, 1, t.bg_selection, t.fg_bright);
            std::string masked(st.setup_input_buffer.size(), '*');
            std::string target = st.setup_input_target_profile.empty() ? "perfil" : st.setup_input_target_profile;
            std::string line = " API Key (" + target + "): " + masked + "_   [Enter] Salvar (0600)  [Esc] Cancelar";
            if (utf8_display_width(line) > iw && iw >= 24) {
                std::string suffix = "_ [Enter]Salvar [Esc]Canc";
                int max_m = std::max(0, iw - utf8_display_width(" API Key (" + target + "): ") - utf8_display_width(suffix));
                if (static_cast<int>(masked.size()) > max_m) {
                    masked = masked.substr(masked.size() - static_cast<size_t>(max_m));
                }
                line = " API Key (" + target + "): " + masked + suffix;
            }
            scr.draw_text(ix, fy, iw, line, t.yellow, t.bg_selection, true);
        } else if (st.setup_input_mode == 2) {
            scr.fill_rect(ix, fy, iw, 1, t.bg_selection, t.fg_bright);
            std::string prefix = (iw >= 86)
                                     ? " URL Servidor / DGX Spark (IP:Porta, ex: 192.168.0.17:38471): "
                                     : ((iw >= 60) ? " URL Servidor / DGX Spark (IP:Porta): " : " IP:Porta: ");
            std::string suffix = (iw >= 78)
                                     ? "_   [Enter] Conectar  [Esc] Cancelar"
                                     : "_ [Enter]Ok [Esc]Canc";
            std::string shown = st.setup_input_buffer;
            int avail_u = std::max(4, iw - utf8_display_width(prefix) - utf8_display_width(suffix));
            if (utf8_display_width(shown) > avail_u) {
                size_t cut = shown.size() > static_cast<size_t>(avail_u)
                                 ? shown.size() - static_cast<size_t>(avail_u)
                                 : 0;
                shown = shown.substr(cut);
            }
            scr.draw_text(ix, fy, iw, prefix + shown + suffix, t.cyan, t.bg_selection, true);
        } else {
            scr.fill_rect(ix, fy, iw, 1, t.bg_panel, t.fg_bright);
            if (n_prof > 0) {
                const auto& sp = st.available_profiles[static_cast<size_t>(sel)];
                std::string detail = " Status (" + (sp.label.empty() ? sp.id : sp.label) + "): " +
                                     (sp.status_hint.empty() ? (sp.detected_ready ? "Pronto" : "Configure credenciais") : sp.status_hint);
                scr.draw_text(ix, fy, iw, detail, sp.detected_ready ? t.green : t.yellow, t.bg_panel, true);
            }
        }
        scr.fill_rect(ix, fy + 1, iw, 2, t.bg_input, t.fg);
        if (iw >= 89) {
            scr.draw_text(ix + 1, fy + 1, iw - 2,
                          "[Enter]Default [p]Pane [s]Space  [k]API Key  [a]+DGX Spark/URL  [m]Modelos  [d]Detectar",
                          t.cyan, t.bg_input, true);
            scr.draw_text(ix + 1, fy + 2, iw - 2,
                          "[Enter] Definir Default e Fechar  ·  [a] +Servidor Local/LAN (IP:Porta)  ·  [Esc] Fechar",
                          t.fg_bright, t.bg_input, false);
        } else if (iw >= 56) {
            scr.draw_text(ix + 1, fy + 1, iw - 2,
                          "[Enter]Default [p]Pane [s]Space  [k]API Key  [a]+DGX Spark/URL",
                          t.cyan, t.bg_input, true);
            scr.draw_text(ix + 1, fy + 2, iw - 2,
                          "[m]Modelos  [d]Detectar  [Esc] Fechar",
                          t.fg_bright, t.bg_input, false);
        } else {
            scr.draw_text(ix + 1, fy + 1, iw - 2,
                          "[Enter]Def [p]Pane [k]Key [a]+URL [m]Mod",
                          t.cyan, t.bg_input, true);
            scr.draw_text(ix + 1, fy + 2, iw - 2,
                          "[s]Space [d]Detectar [Esc]Fechar",
                          t.fg_bright, t.bg_input, false);
        }
    }
}

void render_help_modal(Screen& scr, const WorkbenchState& st) {
    if (!st.help_modal_visible) return;
    const Theme& t = st.theme;
    Rect mr = compute_help_modal_rect(scr.width(), scr.height());
    int mx = mr.x;
    int my = mr.y;
    int mw = mr.w;
    int mh = mr.h;

    scr.draw_box(mx, my, mw, mh, "AJUDA RAPIDA (?) — Guia mako", t.yellow, t.fg_bright, t.bg_sidebar, true);
    int pad = (mw < 50) ? 1 : 2;
    int ix = mx + pad;
    int iw = std::max(1, mw - pad * 2);
    int y  = my + 1;
    int y_end = my + mh - 2;

    static const char* const kLines[] = {
        "• [+ Novo]/Ctrl+E : Abrir/criar projeto ou [t] Novo Terminal (sidebar segue o cd!).",
        "• [+Modelo]       : Escolher qualquer modelo (OpenRouter, DeepInfra, DGX Spark, [IMG], [VID]).",
        "• F4 ou [⚙ Setup] : Contas & servidores — [k] API Key (0600), [a] +DGX Spark/URL, [m] Modelos.",
        "• [Mem] / Ctrl+Y  : Memoria Soberana (Global + Projeto, compartilhada entre todos os modelos).",
        "• [📋 FK]/Ctrl+F  : AgenFK Board — listar cards, trabalhar no card ou abrir Dashboard UI.",
        "• Arrastar/Colar  : Arraste arquivos/imagens/videos ou Ctrl+V (chips clicaveis p/ remover).",
        "• Pastas & Spaces : Clique em ▾/▸ (ou Enter/Espaco/←/→) para expandir ou recolher.",
        "• Redimensionar   : Clique e arraste QUALQUER divisoria (paineis, Spaces, Cockpit, Split).",
        "• Barra lateral   : Clique em [◂] ou Ctrl+B para recolher; clique em ▸ para reabrir.",
        "• AgentCenter     : Clique em ◂ na borda direita ou F5 (0% CPU quando fechado!).",
        "• Selecao Herdr   : Arraste p/ copiar auto (2x palavra, 3x linha) · Botao dir/meio cola · /copy.",
        "• Zoom & Painel   : Alt+Z ou /zoom maximiza chat · Ctrl+B recolhe sidebar · Ctrl+\\ split.",
        "• Full Auto Mode  : Shift+Tab, clique em [MANUAL]/[MODO:...] ou /mode auto (PLAN|MANUAL|AUTO).",
        "• Shell direto (!): !ls !cd !rm !git status (0 tok) · /clear · /step · /ckpt · /mcp (F7) · /logs"
    };
    for (const char* line : kLines) {
        if (y >= y_end) break;
        scr.draw_text(ix, y++, iw, line, t.fg_bright, t.bg_sidebar);
    }

    scr.fill_rect(mx + 1, my + mh - 2, mw - 2, 1, t.bg_input, t.yellow);
    const char* footer_txt = (iw < 50)
                                 ? "[Esc]/[?] Fechar | F1:Cmd | ^P:Arq"
                                 : "[Esc] / [?] / Clique fora para fechar   |   F1: Command Palette   |   Ctrl+P: Quick Open";
    scr.draw_text(ix, my + mh - 2, iw, footer_txt, t.yellow, t.bg_input, true);
}

void render_project_modal(Screen& scr, const WorkbenchState& st) {
    if (!st.project_modal_visible) return;
    const Theme& t = st.theme;
    Rect mr = compute_project_modal_rect(scr.width(), scr.height());
    int mx = mr.x;
    int my = mr.y;
    int mw = mr.w;
    int mh = mr.h;

    scr.draw_box(mx, my, mw, mh, "NOVO PROJETO / TERMINAL (Ctrl+E)", t.green, t.fg_bright, t.bg_sidebar, true);
    int ix = mx + 1;
    int iw = mw - 2;
    if (iw <= 0 || mh < 5) return;

    // Input row
    scr.fill_rect(ix, my + 1, iw, 1, t.bg_input, t.fg_bright);
    std::string prefix = (iw >= 48) ? "Caminho (existente ou novo): " : "Caminho: ";
    std::string shown_in = st.project_path_input;
    int avail_in = std::max(1, iw - utf8_display_width(prefix) - 2);
    if (utf8_display_width(shown_in) > avail_in) {
        size_t cut = shown_in.size() > static_cast<size_t>(avail_in)
                         ? shown_in.size() - static_cast<size_t>(avail_in)
                         : 0;
        shown_in = shown_in.substr(cut);
    }
    int cx_in = ix + 1;
    cx_in += scr.draw_text(cx_in, my + 1, iw - 1, prefix, t.cyan, t.bg_input, true);
    scr.draw_text(cx_in, my + 1, std::max(0, ix + iw - cx_in), shown_in + "_", t.fg_bright, t.bg_input, true);

    scr.draw_hline(ix, my + 2, iw, "─", t.border, t.bg_sidebar);

    int list_y = my + 3;
    int footer_y = my + mh - 2;
    int list_h = std::max(1, footer_y - list_y);

    auto matches = filter_project_candidates(st);
    int n_m = static_cast<int>(matches.size());
    int sel = n_m == 0 ? 0 : std::clamp(st.project_modal_sel, 0, n_m - 1);
    int start = std::max(0, sel - list_h + 1);

    if (n_m == 0) {
        if (!st.project_path_input.empty()) {
            scr.fill_rect(ix, list_y, iw, 1, t.bg_selection, t.green);
            scr.draw_text(ix + 1, list_y, iw - 2,
                          "▸ Criar / abrir: " + st.project_path_input,
                          t.green, t.bg_selection, true);
        } else {
            scr.draw_text(ix + 1, list_y, iw - 2,
                          "(Digite um caminho acima, ex: ~/projects/meu-app, e pressione Enter)",
                          t.fg_dim, t.bg_sidebar, false, true);
        }
    } else {
        for (int row = 0; row < list_h; ++row) {
            int mi = start + row;
            if (mi >= n_m) break;
            const auto& cand = st.project_candidates[static_cast<size_t>(matches[static_cast<size_t>(mi)])];
            int ry = list_y + row;
            bool is_sel = (mi == sel);
            Rgb bg = is_sel ? t.bg_selection : t.bg_sidebar;
            scr.fill_rect(ix, ry, iw, 1, bg, t.fg);

            int cx = ix + 1;
            bool is_term = (cand.source == "terminal");
            bool is_fk   = (cand.source == "agenfk");
            std::string badge = is_term ? "[$] " : (is_fk ? "[FK] " : "[dir] ");
            Rgb bfg = is_term ? t.yellow : (is_fk ? t.purple : t.cyan);
            cx += scr.draw_text(cx, ry, iw - (cx - ix), badge, bfg, bg, true);

            std::string name_part = cand.name.empty() ? cand.path : cand.name;
            int max_name = is_term ? std::min(34, std::max(14, iw / 2))
                                   : std::min(22, std::max(8, iw / 3));
            if (utf8_display_width(name_part) > max_name) {
                name_part = utf8_truncate(name_part, std::max(1, max_name - 1)) + "…";
            }
            cx += scr.draw_text(cx, ry, std::max(0, ix + iw - 1 - cx), name_part,
                                is_sel ? t.fg_bright : t.fg, bg, is_sel);

            if (!cand.path.empty() && cx + 2 < ix + iw - 1) {
                cx += scr.draw_text(cx, ry, 2, "  ", t.fg_dim, bg);
                scr.draw_text(cx, ry, std::max(0, ix + iw - 1 - cx), cand.path,
                              is_sel ? t.cyan : t.fg_dim, bg, false);
            }
        }
    }

    // Footer
    scr.fill_rect(ix, footer_y, iw, 1, t.bg_input, t.fg_bright);
    const char* ftxt = (iw >= 66)
                           ? "[Enter] Abrir/Criar  [t] Terminal (~)  [g] +git init  [Esc] Fechar"
                           : "[Enter]Abrir [t]Term [g]+git [Esc]Sair";
    scr.draw_text(ix + 1, footer_y, iw - 2, ftxt, t.green, t.bg_input, true);
}

void render_agenfk_modal(Screen& scr, const WorkbenchState& st) {
    if (!st.agenfk_modal_visible) return;
    const Theme& t = st.theme;
    Rect mr = compute_agenfk_modal_rect(scr.width(), scr.height());
    int mx = mr.x;
    int my = mr.y;
    int mw = mr.w;
    int mh = mr.h;

    scr.draw_box(mx, my, mw, mh, "AGENFK BOARD (Ctrl+F)", t.purple, t.fg_bright, t.bg_sidebar, true);
    int ix = mx + 1;
    int iw = mw - 2;
    if (iw <= 0 || mh < 5) return;

    std::string proj = st.agenfk_project_name.empty() ? st.repo_name : st.agenfk_project_name;
    std::string hdr = "Projeto: " + proj + "  (" + std::to_string(st.agenfk_cards.size()) + " cards)";
    scr.draw_text(ix + 1, my + 1, iw - 2, hdr, t.cyan, t.bg_sidebar, true);
    scr.draw_hline(ix, my + 2, iw, "─", t.border, t.bg_sidebar);

    int list_y = my + 3;
    int footer_y = my + mh - 2;
    int list_h = std::max(1, footer_y - list_y);

    int n_c = static_cast<int>(st.agenfk_cards.size());
    int sel = n_c == 0 ? 0 : std::clamp(st.agenfk_modal_sel, 0, n_c - 1);
    int start = std::max(0, sel - list_h + 1);

    if (n_c == 0) {
        scr.draw_text(ix + 1, list_y, iw - 2,
                      "(Nenhum card AgenFK carregado — pressione [r] Atualizar ou [u] Dashboard UI)",
                      t.fg_dim, t.bg_sidebar, false, true);
    } else {
        for (int row = 0; row < list_h; ++row) {
            int ci = start + row;
            if (ci >= n_c) break;
            const auto& card = st.agenfk_cards[static_cast<size_t>(ci)];
            int ry = list_y + row;
            bool is_sel = (ci == sel);
            Rgb bg = is_sel ? t.bg_selection : t.bg_sidebar;
            scr.fill_rect(ix, ry, iw, 1, bg, t.fg);

            std::string type_tag = "[" + (card.type.empty() ? "TASK" : card.type) + "] ";
            Rgb tfg = t.yellow;
            if (card.type == "EPIC")       tfg = t.purple;
            else if (card.type == "STORY") tfg = t.cyan;
            else if (card.type == "BUG")   tfg = t.red;

            std::string status_tag = "[" + (card.status.empty() ? "TODO" : card.status) + "]";
            Rgb sfg = t.fg_dim;
            if (card.status == "IN_PROGRESS")  sfg = t.yellow;
            else if (card.status == "REVIEW")  sfg = t.cyan;
            else if (card.status == "TEST")    sfg = t.purple;
            else if (card.status == "DONE")    sfg = t.green;
            else if (card.status == "BLOCKED") sfg = t.red;

            int stw = utf8_display_width(status_tag);
            int right_lim = std::max(ix + 4, ix + iw - 1 - stw - 1);

            int cx = ix + 1;
            cx += scr.draw_text(cx, ry, std::max(0, right_lim - cx), type_tag, tfg, bg, true);
            if (!card.short_id.empty()) {
                cx += scr.draw_text(cx, ry, std::max(0, right_lim - cx), "#" + card.short_id + "  ",
                                    t.cyan, bg, false);
            }
            scr.draw_text(cx, ry, std::max(0, right_lim - cx), card.title,
                          is_sel ? t.fg_bright : t.fg, bg, is_sel);

            if (stw + 2 < iw) {
                scr.draw_text(ix + iw - 1 - stw, ry, stw, status_tag, sfg, bg, true);
            }
        }
    }

    // Footer
    scr.fill_rect(ix, footer_y, iw, 1, t.bg_input, t.fg_bright);
    const char* ftxt = (iw >= 72)
                           ? "[Enter] Trabalhar no card   [u] Abrir Dashboard UI   [r] Atualizar   [Esc] Fechar"
                           : "[Enter]Trabalhar  [u]UI  [r]Atu  [Esc]Fechar";
    scr.draw_text(ix + 1, footer_y, iw - 2, ftxt, t.purple, t.bg_input, true);
}

void render_model_picker_modal(Screen& scr, const WorkbenchState& st) {
    if (!st.model_picker_visible) return;
    const Theme& t = st.theme;
    Rect mr = compute_model_picker_modal_rect(scr.width(), scr.height());
    int mx = mr.x;
    int my = mr.y;
    int mw = mr.w;
    int mh = mr.h;

    scr.draw_box(mx, my, mw, mh,
                 "ESCOLHER MODELO (F6 / Alt+M) — ✓ Pronto para usar",
                 t.purple, t.fg_bright, t.bg_sidebar, true);
    int ix = mx + 1;
    int iw = mw - 2;
    if (iw <= 0 || mh < 5) return;

    // Top search bar
    scr.fill_rect(ix, my + 1, iw, 1, t.bg_input, t.fg_bright);
    std::string prefix = (iw >= 48) ? "Buscar ou digitar model_id: " : "Buscar model_id: ";
    std::string shown_q = st.model_picker_query;
    int avail_q = std::max(1, iw - utf8_display_width(prefix) - 2);
    if (utf8_display_width(shown_q) > avail_q) {
        size_t cut = shown_q.size() > static_cast<size_t>(avail_q)
                         ? shown_q.size() - static_cast<size_t>(avail_q)
                         : 0;
        shown_q = shown_q.substr(cut);
    }
    int cx_q = ix + 1;
    cx_q += scr.draw_text(cx_q, my + 1, iw - 1, prefix, t.cyan, t.bg_input, true);
    scr.draw_text(cx_q, my + 1, std::max(0, ix + iw - cx_q), shown_q + "_", t.fg_bright, t.bg_input, true);

    scr.draw_hline(ix, my + 2, iw, "─", t.border, t.bg_sidebar);

    int list_y   = my + 3;
    int footer_y = my + mh - 2;
    int list_h   = std::max(1, footer_y - list_y);

    auto matches = filter_model_picker_items(st);
    bool has_custom = !st.model_picker_query.empty() && !has_exact_model_picker_match(st);
    int n_matches = static_cast<int>(matches.size());
    int total_rows = n_matches + (has_custom ? 1 : 0);
    int sel = total_rows == 0 ? 0 : std::clamp(st.model_picker_sel, 0, total_rows - 1);
    int start = std::max(0, sel - list_h + 1);

    if (total_rows == 0) {
        scr.draw_text(ix + 1, list_y, iw - 2,
                      "(Nenhum modelo listado — pressione [Ctrl+R] Atualizar /v1/models ou digite um model_id)",
                      t.fg_dim, t.bg_sidebar, false, true);
    } else {
        for (int row = 0; row < list_h; ++row) {
            int ri = start + row;
            if (ri >= total_rows) break;
            int ry = list_y + row;
            bool is_sel = (ri == sel);
            Rgb bg = is_sel ? t.bg_selection : t.bg_sidebar;
            scr.fill_rect(ix, ry, iw, 1, bg, t.fg);

            if (ri == n_matches && has_custom) {
                scr.draw_text(ix + 1, ry, iw - 2,
                              "▸ Usar modelo customizado: " + st.model_picker_query,
                              t.green, bg, true);
                continue;
            }

            const auto& it = st.model_picker_items[static_cast<size_t>(matches[static_cast<size_t>(ri)])];

            std::string btag = "[TXT]";
            Rgb bfg = t.fg_bright;
            if (it.badge == "IMG")                          { btag = "[IMG]"; bfg = t.purple; }
            else if (it.badge == "VID")                     { btag = "[VID]"; bfg = t.red;    }
            else if (it.badge == "VISION" || it.badge == "VIS") { btag = "[VIS]"; bfg = t.cyan; }
            else if (it.badge == "CLI")                     { btag = "[CLI]"; bfg = t.green;  }

            std::string ctx_str = format_ctx_short(it.context_length);
            std::string right_meta;
            if (!it.provider_label.empty()) right_meta += it.provider_label;
            if (!ctx_str.empty()) {
                if (!right_meta.empty()) right_meta += "  ";
                right_meta += ctx_str;
            }
            int max_meta = std::min(30, std::max(0, iw / 3));
            if (utf8_display_width(right_meta) > max_meta && max_meta > 2) {
                right_meta = utf8_truncate(right_meta, max_meta - 1) + "…";
            }
            int rmw = utf8_display_width(right_meta);
            int right_lim = (rmw > 0 && rmw + 16 < iw) ? (ix + iw - 1 - rmw - 1) : (ix + iw - 1);

            const bool is_active =
                !st.model_label.empty() && it.model_id == st.model_label &&
                (st.cockpit.active_profile_id.empty() || it.profile_id == st.cockpit.active_profile_id);
            const bool show_check = is_active || it.ready;
            int cx = ix + 1;
            cx += scr.draw_text(cx, ry, std::max(0, right_lim - cx),
                                show_check ? "✓ " : "○ ",
                                show_check ? t.green : t.fg_dim, bg, true);
            if (is_active) {
                cx += scr.draw_text(cx, ry, std::max(0, right_lim - cx),
                                    "[ATIVO] ", t.green, bg, true);
            }
            cx += scr.draw_text(cx, ry, std::max(0, right_lim - cx),
                                btag + " ", bfg, bg, true);
            scr.draw_text(cx, ry, std::max(0, right_lim - cx),
                          it.model_id, is_sel ? t.fg_bright : t.fg, bg, is_sel);

            if (rmw > 0 && right_lim < ix + iw - 1) {
                int rx = ix + iw - 1 - rmw;
                if (!ctx_str.empty() && rmw >= utf8_display_width(ctx_str)) {
                    int cw_ctx = utf8_display_width(ctx_str);
                    int prov_w = rmw - cw_ctx;
                    if (prov_w > 0) {
                        scr.draw_text(rx, ry, prov_w, utf8_truncate(right_meta, prov_w),
                                      is_sel ? t.yellow : t.fg_dim, bg, false);
                    }
                    scr.draw_text(ix + iw - 1 - cw_ctx, ry, cw_ctx, ctx_str, t.cyan, bg, true);
                } else {
                    scr.draw_text(rx, ry, rmw, right_meta, is_sel ? t.yellow : t.fg_dim, bg, false);
                }
            }
        }
    }

    // Footer
    scr.fill_rect(ix, footer_y, iw, 1, t.bg_input, t.fg_bright);
    const char* ftxt = (iw >= 64)
                           ? "[Enter] Usar Modelo  [Ctrl+R] Atualizar /v1/models  [↑↓/PgUp] Navegar  [Esc] Fechar"
                           : "[Enter]Usar [Ctrl+R]Atu [Esc]Fechar";
    scr.draw_text(ix + 1, footer_y, iw - 2, ftxt, t.purple, t.bg_input, true);
}

void render_memory_modal(Screen& scr, const WorkbenchState& st) {
    if (!st.memory_modal_visible) return;
    const Theme& t = st.theme;
    Rect mr = compute_memory_modal_rect(scr.width(), scr.height());
    int mx = mr.x;
    int my = mr.y;
    int mw = mr.w;
    int mh = mr.h;

    scr.draw_box(mx, my, mw, mh,
                 "MEMORIA SOBERANA — Global & Projeto (compartilhada entre modelos)",
                 t.cyan, t.fg_bright, t.bg_sidebar, true);
    int ix = mx + 1;
    int iw = mw - 2;
    if (iw <= 0 || mh < 6) return;

    // Stats counts (fallback to counting memory_items if counters were not explicitly populated)
    size_t g_cnt = st.memory_global_count;
    size_t p_cnt = st.memory_project_count;
    if (g_cnt == 0 && p_cnt == 0 && !st.memory_items.empty()) {
        for (const auto& m : st.memory_items) {
            if (m.scope == "GLOBAL") ++g_cnt;
            else ++p_cnt;
        }
    }
    std::string stats = "Global: " + std::to_string(g_cnt) + " | Projeto: " + std::to_string(p_cnt);
    int sw = utf8_display_width(stats);

    // Search bar + stats header on my + 1
    scr.fill_rect(ix, my + 1, iw, 1, t.bg_input, t.fg_bright);
    int search_lim = (sw + 14 < iw) ? (ix + iw - 1 - sw - 2) : (ix + iw - 1);
    std::string prefix = "Buscar: ";
    std::string shown_q = st.memory_modal_query;
    int avail_q = std::max(1, (search_lim - (ix + 1)) - utf8_display_width(prefix) - 1);
    if (utf8_display_width(shown_q) > avail_q) {
        size_t cut = shown_q.size() > static_cast<size_t>(avail_q)
                         ? shown_q.size() - static_cast<size_t>(avail_q)
                         : 0;
        shown_q = shown_q.substr(cut);
    }
    int cx_s = ix + 1;
    cx_s += scr.draw_text(cx_s, my + 1, std::max(0, search_lim - cx_s), prefix, t.cyan, t.bg_input, true);
    scr.draw_text(cx_s, my + 1, std::max(0, search_lim - cx_s), shown_q + "_", t.fg_bright, t.bg_input, true);
    if (sw + 14 < iw) {
        scr.draw_text(ix + iw - 1 - sw, my + 1, sw, stats, t.yellow, t.bg_input, true);
    }

    scr.draw_hline(ix, my + 2, iw, "─", t.border, t.bg_sidebar);

    int list_y    = my + 3;
    int footer_y  = my + mh - 2;
    int preview_y = footer_y - 1;
    int list_h    = std::max(1, preview_y - list_y);

    auto matches = filter_memory_items(st);
    int n_m = static_cast<int>(matches.size());
    int sel = n_m == 0 ? 0 : std::clamp(st.memory_modal_sel, 0, n_m - 1);
    int start = std::max(0, sel - list_h + 1);

    if (n_m == 0) {
        scr.draw_text(ix + 1, list_y, iw - 2,
                      st.memory_modal_query.empty()
                          ? "(Nenhuma memoria salva — pressione [c] Consolidar ou [r] Atualizar)"
                          : "(Nenhuma memoria encontrada para a busca)",
                      t.fg_dim, t.bg_sidebar, false, true);
    } else {
        for (int row = 0; row < list_h; ++row) {
            int mi = start + row;
            if (mi >= n_m) break;
            const auto& mem = st.memory_items[static_cast<size_t>(matches[static_cast<size_t>(mi)])];
            int ry = list_y + row;
            bool is_sel = (mi == sel);
            Rgb bg = is_sel ? t.bg_selection : t.bg_sidebar;
            scr.fill_rect(ix, ry, iw, 1, bg, t.fg);

            std::string src_tag = mem.source_model;
            int max_src = std::min(22, std::max(0, iw / 4));
            if (utf8_display_width(src_tag) > max_src && max_src > 2) {
                src_tag = utf8_truncate(src_tag, max_src - 1) + "…";
            }
            int srcw = utf8_display_width(src_tag);
            int right_lim = (srcw > 0 && srcw + 20 < iw) ? (ix + iw - 1 - srcw - 1) : (ix + iw - 1);

            int cx = ix + 1;
            if (mem.pinned) {
                cx += scr.draw_text(cx, ry, std::max(0, right_lim - cx), "[📌] ", t.yellow, bg, true);
            }
            bool is_global = (mem.scope == "GLOBAL");
            cx += scr.draw_text(cx, ry, std::max(0, right_lim - cx),
                                is_global ? "[GLOBAL] " : "[PROJ] ",
                                is_global ? t.purple : t.cyan, bg, true);
            if (!mem.category.empty()) {
                cx += scr.draw_text(cx, ry, std::max(0, right_lim - cx),
                                    "[" + mem.category + "] ", t.yellow, bg, false);
            }
            scr.draw_text(cx, ry, std::max(0, right_lim - cx),
                          mem.title, is_sel ? t.fg_bright : t.fg, bg, is_sel);

            if (srcw > 0 && right_lim < ix + iw - 1) {
                scr.draw_text(ix + iw - 1 - srcw, ry, srcw, src_tag, t.fg_dim, bg, false, true);
            }
        }
    }

    // Selected item full content preview line
    if (preview_y > list_y) {
        scr.fill_rect(ix, preview_y, iw, 1, t.bg_panel, t.fg_bright);
        if (n_m > 0) {
            const auto& cur = st.memory_items[static_cast<size_t>(matches[static_cast<size_t>(sel)])];
            std::string prev_txt = " " + (cur.content.empty() ? cur.title : cur.content);
            scr.draw_text(ix, preview_y, iw, prev_txt, t.fg_bright, t.bg_panel, false);
        } else {
            scr.draw_text(ix, preview_y, iw, " (Selecione uma memoria para visualizar o conteudo completo)",
                          t.fg_dim, t.bg_panel, false, true);
        }
    }

    // Footer
    scr.fill_rect(ix, footer_y, iw, 1, t.bg_input, t.fg_bright);
    const char* ftxt = (iw >= 68)
                           ? "[p] Fixar/Desfixar  [c] Consolidar  [x] Esquecer  [r] Atualizar  [Esc] Fechar"
                           : "[p]Pin [c]Cons [x]Esq [r]Atu [Esc]Sair";
    scr.draw_text(ix + 1, footer_y, iw - 2, ftxt, t.cyan, t.bg_input, true);
}

void render_approval_modal(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L) {
    if (!st.approval.visible) return;
    const Theme& t = st.theme;
    Rect mr = L.approval_modal_rect.empty()
                  ? compute_approval_modal_rect(scr.width(), scr.height())
                  : L.approval_modal_rect;
    int mx = mr.x;
    int my = mr.y;
    int mw = mr.w;
    int mh = mr.h;
    if (mw < 20 || mh < 6) return;

    scr.draw_box(mx, my, mw, mh, "AUTORIZACAO NECESSARIA", t.orange, t.yellow, t.bg_sidebar, true);

    int pad = (mw >= 44) ? 2 : 1;
    int ix  = mx + pad;
    int iw  = std::max(1, mw - pad * 2);
    int y   = my + 1;
    int btn_y = my + mh - 2;

    std::string mode_lbl = st.approval.mode_label.empty()
                               ? std::string(execution_mode_label(st.execution_mode))
                               : st.approval.mode_label;
    auto draw_kv = [&](const std::string& k, const std::string& v, Rgb vfg, bool vbold) {
        if (y >= btn_y) return;
        int kw = utf8_display_width(k);
        int cx = ix;
        cx += scr.draw_text(cx, y, iw, k, t.fg_dim, t.bg_sidebar, false, true);
        int avail = std::max(0, iw - kw);
        std::string shown = v;
        if (utf8_display_width(shown) > avail && avail > 2) {
            shown = utf8_truncate(shown, avail - 1) + "…";
        }
        scr.draw_text(cx, y, avail, shown, vfg, t.bg_sidebar, vbold, false);
        ++y;
    };

    draw_kv("Modo atual: ", mode_lbl, t.cyan, true);
    draw_kv("Ferramenta: ", st.approval.tool_name.empty() ? "(tool)" : st.approval.tool_name, t.yellow, true);
    draw_kv("Alvo / Cmd: ", st.approval.target.empty() ? "-" : st.approval.target, t.fg_bright, false);
    draw_kv("Motivo:     ", st.approval.reason.empty() ? "Confirmacao solicitada pelo modo atual" : st.approval.reason, t.fg, false);

    if (y < btn_y) {
        scr.draw_hline(mx + 1, y++, mw - 2, "─", t.border, t.bg_sidebar);
    }
    if (y < btn_y) {
        const char* hint = (iw >= 50)
                               ? "Atalhos: [1/a] 1x · [2/s] Sessao · [3/n/Esc] Negar · ←/→ + Enter"
                               : "[1/a]1x [2/s]Ses [3/n/Esc]Negar";
        scr.draw_text(ix, y++, iw, hint, t.fg_dim, t.bg_sidebar, false, true);
    }

    // 3 interactive action buttons
    Rect btns[3];
    if (!L.approval_btn_rects[0].empty()) {
        for (int i = 0; i < 3; ++i) btns[i] = L.approval_btn_rects[i];
    } else {
        compute_approval_button_rects(mr, btns);
    }

    int inner_w = (mw - 4 >= 20) ? (mw - 4) : (mw - 2);
    std::string labels[3];
    if (inner_w >= 64) {
        labels[0] = "[1/a] Permitir uma vez";
        labels[1] = "[2/s] Permitir na sessao";
        labels[2] = "[3/n] Negar";
    } else if (inner_w >= 50) {
        labels[0] = "[1/a] Permitir 1x";
        labels[1] = "[2/s] Permitir sessao";
        labels[2] = "[3/n] Negar";
    } else {
        labels[0] = "[1/a] 1x";
        labels[1] = "[2/s] Sessao";
        labels[2] = "[3/n] Negar";
    }

    scr.fill_rect(mx + 1, btn_y, mw - 2, 1, t.bg_panel, t.fg);
    const Rgb fgs[3] = {t.green, t.cyan, t.red};
    int sel = std::clamp(st.approval.selected, 0, 2);
    for (int i = 0; i < 3; ++i) {
        if (btns[i].empty()) continue;
        bool is_sel = (i == sel);
        Rgb bg = is_sel ? t.bg_selection : t.bg_input;
        Rgb fg = is_sel ? t.fg_bright : fgs[i];
        scr.fill_rect(btns[i].x, btns[i].y, btns[i].w, 1, bg, fg);
        scr.draw_text(btns[i].x, btns[i].y, btns[i].w, labels[i], fg, bg, true);
    }
}

std::vector<int> filter_mcp_integrations(const WorkbenchState& st) {
    struct Scored { int idx; int score; };
    std::vector<Scored> matches;
    matches.reserve(st.integrations.size());
    for (int i = 0; i < static_cast<int>(st.integrations.size()); ++i) {
        const auto& ig = st.integrations[static_cast<size_t>(i)];
        if (ig.kind != "mcp") continue;
        if (st.mcp_modal_query.empty()) {
            matches.push_back({i, ig.connected ? 10 : 1});
            continue;
        }
        int s1 = fuzzy_score(st.mcp_modal_query, ig.name);
        int s2 = fuzzy_score(st.mcp_modal_query, ig.source);
        int s3 = fuzzy_score(st.mcp_modal_query, ig.command_or_target);
        int best = std::max({s1, s2, s3});
        if (best >= 0) matches.push_back({i, best});
    }
    std::stable_sort(matches.begin(), matches.end(), [](const Scored& a, const Scored& b) {
        return a.score > b.score;
    });
    std::vector<int> out;
    out.reserve(matches.size());
    for (const auto& m : matches) out.push_back(m.idx);
    return out;
}

Rect compute_mcp_modal_rect(int W, int H) {
    int mw = is_mobile_viewport(W, H)
                 ? std::min(W, std::max(std::min(W, 30), std::min(W - 2, 92)))
                 : std::clamp(W - 10, 48, 92);
    int mh = is_mobile_viewport(W, H)
                 ? std::min(H, std::max(std::min(H, 10), std::min(H - 2, 22)))
                 : std::clamp(H - 6, 12, 24);
    int mx = std::max(0, (W - mw) / 2);
    int my = std::max(1, (H - mh) / 2);
    return {mx, my, mw, mh};
}

void render_mcp_modal(Screen& scr, const WorkbenchState& st) {
    if (!st.mcp_modal_visible) return;
    const Theme& t = st.theme;
    Rect mr = compute_mcp_modal_rect(scr.width(), scr.height());
    int mx = mr.x;
    int my = mr.y;
    int mw = mr.w;
    int mh = mr.h;

    scr.draw_box(mx, my, mw, mh,
                 "MCPs & CONECTORES (/mcp · F7) — Clique ou Enter para Conectar",
                 t.cyan, t.fg_bright, t.bg_sidebar, true);
    int ix = mx + 1;
    int iw = mw - 2;
    if (iw <= 0 || mh < 6) return;

    auto matches = filter_mcp_integrations(st);
    int n_total = static_cast<int>(matches.size());
    int n_conn  = 0;
    for (int idx : matches) {
        if (st.integrations[static_cast<size_t>(idx)].connected) ++n_conn;
    }
    std::string stats = "Conectados: " + std::to_string(n_conn) + "/" + std::to_string(n_total);
    int sw = utf8_display_width(stats);

    // Search bar + live stats on my + 1
    scr.fill_rect(ix, my + 1, iw, 1, t.bg_input, t.fg_bright);
    int search_lim = (sw + 14 < iw) ? (ix + iw - 1 - sw - 2) : (ix + iw - 1);
    std::string prefix = "Buscar MCP: ";
    std::string shown_q = st.mcp_modal_query;
    int avail_q = std::max(1, (search_lim - (ix + 1)) - utf8_display_width(prefix) - 1);
    if (utf8_display_width(shown_q) > avail_q) {
        size_t cut = shown_q.size() > static_cast<size_t>(avail_q)
                         ? shown_q.size() - static_cast<size_t>(avail_q)
                         : 0;
        shown_q = shown_q.substr(cut);
    }
    int cx_s = ix + 1;
    cx_s += scr.draw_text(cx_s, my + 1, std::max(0, search_lim - cx_s), prefix, t.cyan, t.bg_input, true);
    scr.draw_text(cx_s, my + 1, std::max(0, search_lim - cx_s), shown_q + "_", t.fg_bright, t.bg_input, true);
    if (sw + 14 < iw) {
        scr.draw_text(ix + iw - 1 - sw, my + 1, sw, stats, n_conn > 0 ? t.green : t.yellow, t.bg_input, true);
    }

    scr.draw_hline(ix, my + 2, iw, "─", t.border, t.bg_sidebar);

    int list_y    = my + 3;
    int footer_y  = my + mh - 2;
    int detail_y  = footer_y - 1;
    int list_h    = std::max(1, detail_y - list_y);

    int sel   = n_total == 0 ? 0 : std::clamp(st.mcp_modal_sel, 0, n_total - 1);
    int start = std::max(0, sel - list_h + 1);

    if (n_total == 0) {
        scr.draw_text(ix + 1, list_y, iw - 2,
                      st.mcp_modal_query.empty()
                          ? "(Nenhum servidor MCP encontrado — pressione [r] Redescobrir)"
                          : "(Nenhum MCP corresponde a busca)",
                      t.fg_dim, t.bg_sidebar, false, true);
    } else {
        for (int row = 0; row < list_h; ++row) {
            int mi = start + row;
            if (mi >= n_total) break;
            const auto& ig = st.integrations[static_cast<size_t>(matches[static_cast<size_t>(mi)])];
            int ry = list_y + row;
            bool is_sel = (mi == sel);
            Rgb bg = is_sel ? t.bg_selection : t.bg_sidebar;
            scr.fill_rect(ix, ry, iw, 1, bg, t.fg);

            int cx = ix + 1;
            const char* dot = ig.connected ? "● " : (ig.enabled ? "○ " : "✗ ");
            Rgb dfg = ig.connected ? t.green : (ig.enabled ? t.cyan : t.red);
            cx += scr.draw_text(cx, ry, iw - (cx - ix), dot, dfg, bg, true);

            std::string status = ig.status_text.empty() ? (ig.connected ? "conectado" : "pronto") : ig.status_text;
            int status_max = std::min(28, std::max(8, iw / 3));
            int stw = std::min(status_max, utf8_display_width(status));

            std::string main_txt = ig.name;
            if (!ig.source.empty()) main_txt += "  [" + ig.source + "]";
            int main_w = std::max(0, (ix + iw - 1 - stw - 2) - cx);
            scr.draw_text(cx, ry, main_w, main_txt, is_sel ? t.fg_bright : t.fg, bg, is_sel);

            if (!status.empty() && stw > 0) {
                Rgb sfg = ig.connected ? t.green : (ig.status_text.find("erro") != std::string::npos ? t.red : t.fg_dim);
                scr.draw_text(ix + iw - 1 - stw, ry, stw, status, sfg, bg, ig.connected);
            }
        }
    }

    // Detail line for selected MCP
    scr.fill_rect(ix, detail_y, iw, 1, t.bg_panel, t.fg_dim);
    if (n_total > 0) {
        const auto& ig = st.integrations[static_cast<size_t>(matches[static_cast<size_t>(sel)])];
        std::string det = " " + ig.name + " -> " +
                          (ig.command_or_target.empty() ? "(sem destino)" : ig.command_or_target);
        scr.draw_text(ix, detail_y, iw, det, t.fg_dim, t.bg_panel);
    }

    // Action footer
    scr.fill_rect(ix, footer_y, iw, 1, t.bg_input, t.fg_bright);
    std::string ftxt = (iw >= 78)
                           ? "[Enter/Clique] Conectar/Desc  [a] Conectar Locais  [h] Ajuda IA  [r] Redescobrir  [Esc] Fechar"
                           : "[Enter]Conectar [a]Todos [h]IA [r]Atu [Esc]Sair";
    scr.draw_text(ix + 1, footer_y, iw - 2, ftxt, t.cyan, t.bg_input, true);
}

} // namespace wh::tui
