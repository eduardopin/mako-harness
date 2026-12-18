#include "cli_internal.hpp"
#include "cli_tui_internal.hpp"

#include "harness/agent_loop.hpp"
#include "harness/cli_providers.hpp"
#include "harness/machine_monitor.hpp"
#include "harness/platform.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <set>

namespace wh::cli {

std::vector<wh::tui::ExplorerEntry> scan_workspace_explorer(const std::string& workspace,
                                                            const wh::GitState& gs,
                                                            size_t max_entries) {
    namespace fs = std::filesystem;
    std::set<std::string> mod(gs.modified_files.begin(), gs.modified_files.end());
    std::set<std::string> add(gs.added_files.begin(), gs.added_files.end());
    std::set<std::string> unt(gs.untracked_files.begin(), gs.untracked_files.end());

    std::vector<wh::tui::ExplorerEntry> entries;
    std::error_code ec;
    fs::path root = fs::path(workspace);
    std::string canon_root = fs::weakly_canonical(root, ec).string();
    if (ec || canon_root.empty()) canon_root = root.string();
    const std::string home_dir = wh::home_directory();
    const int max_depth = (canon_root == home_dir || canon_root == "/" || canon_root == "/tmp") ? 0 : 3;

    // Prepend synthetic parent navigation entry whenever not at filesystem root "/"
    fs::path canon_path(canon_root);
    if (canon_root != "/" && canon_path.has_parent_path() && canon_path.parent_path() != canon_path) {
        entries.push_back(wh::tui::ExplorerEntry{"..", "↩ .. (subir)", true, 0, ' ', true});
    }

    std::vector<fs::path> rels;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        auto rel = it->path().lexically_relative(root);
        if (rel.empty()) continue;
        std::string s = rel.generic_string();
        std::string fname = rel.filename().string();
        bool is_hidden_skip = (!fname.empty() && fname[0] == '.' &&
                               fname != ".github" && fname != ".agents" && fname != ".gitignore");
        bool is_venv_skip   = (fname.rfind(".venv", 0) == 0 || fname.rfind("venv", 0) == 0);
        if (s.empty() || s == "." || is_hidden_skip || is_venv_skip ||
            fname == "node_modules" || fname == "build" || fname == "target" ||
            fname == "dist" || fname == "__pycache__" ||
            fname == ".cuda-toolchain" || fname == ".cache" ||
            fname == ".mypy_cache" || fname == ".pytest_cache") {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }
        if (it->is_directory(ec) && it.depth() >= max_depth) {
            it.disable_recursion_pending();
        }
        rels.push_back(rel);
        if (rels.size() >= max_entries * 2) break;
    }
    std::sort(rels.begin(), rels.end(), [](const fs::path& a, const fs::path& b) {
        return a.generic_string() < b.generic_string();
    });

    for (const auto& rel : rels) {
        if (entries.size() >= max_entries) break;
        std::string s = rel.generic_string();
        bool is_dir = fs::is_directory(root / rel, ec);
        int depth = 0;
        for (char c : s) if (c == '/') ++depth;
        char badge = ' ';
        if (!is_dir) {
            if (mod.count(s)) badge = 'M';
            else if (add.count(s)) badge = 'A';
            else if (unt.count(s)) badge = '?';
        }
        std::string disp = rel.filename().string();
        if (is_dir) {
            if (s.back() != '/') s.push_back('/');
            disp.push_back('/');
        }
        // Start all subdirectories collapsed by default (Windows Explorer behavior)
        entries.push_back({s, disp, is_dir, depth, badge, !is_dir});
    }
    return entries;
}

std::vector<wh::tui::SpaceView> build_space_views(const wh::SpaceManager& mgr) {
    std::vector<wh::tui::SpaceView> out;
    auto spaces = mgr.snapshot_spaces();
    out.reserve(spaces.size());
    for (const auto& sp : spaces) {
        wh::tui::SpaceView sv;
        sv.id        = sp.id;
        sv.name      = sp.name;
        sv.repo_path = sp.repo_path;
        sv.branch    = sp.branch;
        sv.expanded  = sp.expanded;
        sv.modified  = sp.modified_count;
        sv.added     = sp.added_count;
        for (const auto& p : sp.panes) {
            wh::tui::PaneView pv;
            pv.id          = p.id;
            pv.space_id    = p.space_id;
            pv.name        = p.name;
            pv.title       = p.title;
            pv.agent_kind  = p.agent_kind;
            pv.model_name  = p.model_name;
            pv.branch      = p.branch;
            pv.state       = p.state;
            pv.unread      = p.unread_count;
            pv.spend_30m   = p.cockpit.spend_30m_weighted;
            pv.eff_ctx_pct = p.cockpit.effective_ctx_pct;
            sv.panes.push_back(std::move(pv));
        }
        out.push_back(std::move(sv));
    }
    return out;
}

int run_snapshot_mode(const CliOptions& opts,
                      const wh::HarnessConfig& cfg,
                      wh::ProfileManager& profile_mgr,
                      const wh::DiscoveryResult& disc,
                      const std::vector<SpaceLaunchSpec>& launch_spaces) {
    wh::tui::TuiApp app;
    if (opts.demo_mode) {
        app.populate_demo_state();
        app.state().cockpit.platform_name = wh::platform_kind_name(wh::detect_platform());
        if (!opts.theme.empty()) app.set_theme(opts.theme);
        if (!opts.dock_arg.empty()) app.set_cockpit_dock(cfg.layout.cockpit_dock);
        if (opts.split_flag) app.state().layout.pane_split = wh::PaneSplitMode::SplitVertical;
        if (opts.compact_mode || cfg.layout.compact_mode) app.state().layout.compact_mode = true;
    } else {
        wh::SpaceManager mgr;
        std::unique_ptr<wh::AgentEngine> primary_eng;
        for (size_t idx = 0; idx < launch_spaces.size(); ++idx) {
            const auto& ls = launch_spaces[idx];
            std::string prof_id = ls.profile_id.empty() ? profile_mgr.default_profile_id() : ls.profile_id;
            const wh::AccountProfile* prof = profile_mgr.get(prof_id);
            wh::HarnessConfig scfg = prof ? wh::apply_profile_to_config(cfg, *prof) : cfg;
            scfg.workspace_dir = ls.path;
            auto prov = (!opts.mock_mode && prof) ? wh::create_provider_for_profile(*prof) : nullptr;
            auto eng = std::make_unique<wh::AgentEngine>(scfg, prov);
            eng->apply_model_token_budget(opts.hard_ctx, opts.eff_ctx);
            if (prof) eng->cockpit().set_profile_info(prof->id, prof->label);
            eng->poll_warpgrid_status(cfg.layout.agentcenter_open);
            auto gs = eng->ledger().capture_git_state();
            std::string branch = gs.is_git_repo ? gs.branch : "no-git";
            std::string sid = mgr.add_space(ls.name, ls.path, branch, idx < 2);
            mgr.set_space_git_counts(sid,
                                     static_cast<int>(gs.modified_files.size()),
                                     static_cast<int>(gs.added_files.size()),
                                     branch);
            std::string akind = prof ? wh::profile_kind_name(prof->kind) : "warpgrid";
            std::string pid = mgr.add_pane(sid, "p1", akind, scfg.model_name, branch);
            mgr.update_pane_cockpit(pid, eng->cockpit().snapshot());
            if (idx == 0) primary_eng = std::move(eng);
        }

        auto gs = primary_eng->ledger().capture_git_state();
        auto& st = app.state();
        st.layout             = cfg.layout;
        st.sync_from_layout();
        st.spaces             = build_space_views(mgr);
        st.active_pane_id     = mgr.active_pane_id();
        st.available_profiles = profile_mgr.list();
        st.default_profile_id = profile_mgr.default_profile_id();
        st.integrations       = disc.integrations;
        st.repo_name          = launch_spaces.front().name;
        st.workspace_dir      = primary_eng->config().workspace_dir;
        st.branch             = gs.is_git_repo ? gs.branch : "no-git";
        st.git_remote_label   = detect_git_remote_label(st.workspace_dir);
        st.execution_mode     = static_cast<int>(cfg.execution_mode);
        st.model_label        = primary_eng->config().model_name;
        st.smol_label         = primary_eng->config().smol_model.empty() ? "smol:auto" : primary_eng->config().smol_model;
        st.theme              = wh::tui::get_theme(cfg.theme);
        st.files              = scan_workspace_explorer(primary_eng->config().workspace_dir, gs);
        st.steps              = primary_eng->ledger().plan_steps();
        st.checkpoints        = primary_eng->ledger().checkpoints();
        st.cockpit            = primary_eng->cockpit().snapshot();
        st.terminal_logs.push_back("[mako] " + disc.summary);
    }
    if (const std::string badge = format_security_mode_badge(opts); !badge.empty()) {
        app.state().status_flash = badge;
        app.state().terminal_logs.push_back(badge + " active");
    }
    std::string out = opts.plain_snapshot ? app.render_plain_snapshot(opts.snap_w, opts.snap_h)
                                          : app.render_single_frame(opts.snap_w, opts.snap_h);
    std::fwrite(out.data(), 1, out.size(), stdout);
    if (opts.plain_snapshot) std::fputc('\n', stdout);
    return 0;
}

int run_interactive_app(wh::tui::TuiApp& app, bool no_alt_screen) {
    if (!no_alt_screen) {
        return app.run_interactive();
    }
    wh::tui::Terminal term;
    term.set_use_alt_screen(false);
    if (!term.enter_raw_mode()) {
        std::string snap = app.render_plain_snapshot(120, 36);
        term.write_all(snap + "\n");
        return 0;
    }
    auto [w, h] = term.get_size();
    while (true) {
        if (app.on_poll_tick) app.on_poll_tick(app.state());
        std::string diff = app.render_single_frame(w, h);
        if (!diff.empty()) {
            term.write_all(diff);
        }
        wh::tui::InputEvent ev;
        if (term.poll_event(ev, 33)) {
            if (ev.key == wh::tui::Key::Resize && ev.width > 0 && ev.height > 0) {
                w = ev.width;
                h = ev.height;
            }
            if (!app.handle_event(ev)) break;
        }
    }
    return 0;
}

int run_demo_interactive_mode(const CliOptions& opts,
                              const wh::HarnessConfig& cfg) {
    wh::tui::TuiApp app;
    app.populate_demo_state();
    app.state().cockpit.platform_name = wh::platform_kind_name(wh::detect_platform());
    if (!opts.theme.empty()) app.set_theme(opts.theme);
    if (!opts.dock_arg.empty()) app.set_cockpit_dock(cfg.layout.cockpit_dock);
    if (opts.split_flag) app.state().layout.pane_split = wh::PaneSplitMode::SplitVertical;
    if (opts.compact_mode || cfg.layout.compact_mode) app.state().layout.compact_mode = true;
    if (const std::string badge = format_security_mode_badge(opts); !badge.empty()) {
        app.state().status_flash = badge;
        app.state().terminal_logs.push_back(badge + " active (demo mode)");
    }
    app.on_save_layout = [&](const std::string& th, const wh::LayoutConfig& l) {
        if (save_layout_preserving_toml(opts.resolved_toml, th, l)) {
            app.state().terminal_logs.push_back("[layout] saved to " + opts.resolved_toml);
        }
    };
    app.on_set_default_profile = [&](const std::string& pid) {
        app.state().default_profile_id = pid;
        for (const auto& p : app.state().available_profiles) {
            if (p.id == pid) {
                app.state().cockpit.active_profile_id    = p.id;
                app.state().cockpit.active_profile_label = p.label;
                if (!p.model.empty()) app.state().model_label = p.model;
                app.state().terminal_logs.push_back("[setup] Default global -> " + p.label);
                break;
            }
        }
    };
    app.on_assign_pane_profile = [&](const std::string& pid) {
        for (const auto& p : app.state().available_profiles) {
            if (p.id == pid) {
                app.state().cockpit.active_profile_id    = p.id;
                app.state().cockpit.active_profile_label = p.label;
                if (!p.model.empty()) app.state().model_label = p.model;
                app.state().terminal_logs.push_back("[setup] Pane ativa -> " + p.label);
                break;
            }
        }
    };
    app.on_toggle_agentcenter = [&](bool open) {
        if (open) {
            app.state().cockpit.machine = wh::sample_machine_health();
            app.state().terminal_logs.push_back("[agentcenter] Mini aberto (coleta sob demanda ativa)");
        } else {
            app.state().terminal_logs.push_back("[agentcenter] Fechado (0% CPU em background)");
        }
    };
    app.on_submit_prompt = [&](const std::string& text) {
        wh::Message um;
        um.role = wh::Role::User;
        um.content = text;
        app.state().messages.push_back(um);
        wh::Message am;
        am.role = wh::Role::Assistant;
        am.content = "[demo:" + app.state().cockpit.active_profile_label + "] Recebido: \"" + text +
                     "\" — Cockpit ativo (Verdict " + wh::verdict_name(app.state().cockpit.verdict) + ").";
        app.state().messages.push_back(am);
        app.state().cockpit.ctx_used_tokens += 240;
        app.state().cockpit.effective_ctx_pct =
            100.0f * static_cast<float>(app.state().cockpit.ctx_used_tokens) /
            static_cast<float>(std::max<uint32_t>(1, app.state().cockpit.ctx_effective_limit));
        app.state().terminal_logs.push_back("[demo] turn completed (0 prefix mutations)");
    };
    return run_interactive_app(app, opts.no_alt_screen);
}

} // namespace wh::cli
