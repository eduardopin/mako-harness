#include "tui_wiring_internal.hpp"
#include "harness/machine_monitor.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>

namespace wh::cli {

using tui_wiring_detail::compact_snippet;
using tui_wiring_detail::emit_collie_beacon_async;

void LiveTuiRuntime::Impl::run_terminal_pane_command(const std::string& pid, const std::string& text, bool from_remote) {
    auto term_it = terminal_pane_cwd.find(pid);
    if (term_it == terminal_pane_cwd.end()) return;
    std::string cmd = wh::trim_ws(text);
    if (cmd.empty()) return;
    if (cfg.security_mode != wh::SecurityMode::Standard) {
        append_chat_message(pid, wh::Role::Assistant,
                            "Blocked by security mode (" +
                                std::string(wh::security_mode_name(cfg.security_mode)) +
                                "): interactive shell execution disabled.");
        space_mgr.set_pane_state(pid, wh::PaneState::Blocked);
        sync_state();
        return;
    }
    const std::string old_cwd = term_it->second;
    const auto prev = terminal_pane_prev_cwd.find(pid);
    const std::string oldpwd = prev == terminal_pane_prev_cwd.end() ? "" : prev->second;
    if (from_remote) {
        wh::AgentExecutionMode mode;
        {
            std::lock_guard<std::mutex> lk(state_meta_mu_);
            mode = current_exec_mode;
        }
        const auto plan = classify_direct_shell_command(cmd, mode, cfg.security_mode,
                                                        /*terminal_input=*/true);
        if (plan.action == DirectShellAction::Blocked) {
            append_chat_message(pid, wh::Role::Assistant, "[shell bloqueado] " + plan.reason);
            space_mgr.set_pane_state(pid, wh::PaneState::Blocked);
            sync_state();
            return;
        }
        if (plan.action != DirectShellAction::RunImmediate) {
            start_async_shell_command(pid, cmd, old_cwd, plan.action == DirectShellAction::RequireApproval,
                                      plan.reason, wh::execution_mode_name(mode), oldpwd);
            return;
        }
    }
    append_chat_message(pid, wh::Role::User, "$ " + cmd);
    space_mgr.set_pane_state(pid, wh::PaneState::Working);

    finish_terminal_pane_command(pid, run_terminal_process(cmd, old_cwd, oldpwd));
}

wh::IsolatedProcessResult LiveTuiRuntime::Impl::run_terminal_process(const std::string& cmd, const std::string& cwd,
                                                                     const std::string& oldpwd) {
    std::map<std::string, std::string> term_env;
    if (!oldpwd.empty()) term_env["OLDPWD"] = oldpwd;
#ifdef _WIN32
    std::string wrapped = cmd + " & echo __CGHAR_CWD__=%CD%";
    return wh::run_process_isolated("cmd.exe", {"/C", wrapped}, cwd, term_env, {}, "", nullptr, 30000);
#else
    std::string wrapped = cmd + "\n__cghar_rc=$?\nprintf '\\n__CGHAR_CWD__=%s\\n' \"$PWD\"\nexit $__cghar_rc";
    return wh::run_process_isolated("/bin/sh", {"-c", wrapped}, cwd, term_env, {}, "", nullptr, 30000);
#endif
}

// Pane navigation and UI state stay on the UI thread, including after remote approval.
void LiveTuiRuntime::Impl::finish_terminal_pane_command(const std::string& pid, wh::IsolatedProcessResult res) {
    auto term_it = terminal_pane_cwd.find(pid);
    if (term_it == terminal_pane_cwd.end()) return;
    const std::string old_cwd = term_it->second;
    static constexpr const char* kCwdMarker = "__CGHAR_CWD__=";
    std::string out_clean = std::move(res.stdout_data);
    std::string tracked_cwd;
    size_t mpos = out_clean.rfind(kCwdMarker);
    if (mpos != std::string::npos) {
        size_t val_start = mpos + std::strlen(kCwdMarker);
        size_t val_end = out_clean.find_first_of("\r\n", val_start);
        tracked_cwd = (val_end == std::string::npos)
                          ? out_clean.substr(val_start)
                          : out_clean.substr(val_start, val_end - val_start);
        size_t erase_from = (mpos > 0 && out_clean[mpos - 1] == '\n') ? (mpos - 1) : mpos;
        out_clean.erase(erase_from);
    }

    bool cwd_changed = false;
    if (!tracked_cwd.empty()) {
        std::error_code ec;
        auto canon = std::filesystem::weakly_canonical(std::filesystem::path(tracked_cwd), ec);
        std::string next_cwd = (!ec && !canon.empty()) ? canon.string() : tracked_cwd;
        if (std::filesystem::is_directory(next_cwd, ec) && next_cwd != old_cwd) {
            terminal_pane_prev_cwd[pid] = old_cwd;
            term_it->second = next_cwd;
            cwd_changed = true;
        }
    }

    auto gs = sync_terminal_space_metadata(pid, term_it->second);
    if (cwd_changed) {
        app.state().terminal_logs.push_back(
            "[term] diretorio -> " + term_it->second +
            (gs.is_git_repo ? (" [" + gs.branch + "]") : ""));
    }

    std::string reply = out_clean;
    if (!res.stderr_data.empty()) {
        if (!reply.empty() && reply.back() != '\n') reply.push_back('\n');
        reply += res.stderr_data;
    }
    if (reply.empty()) {
        if (cwd_changed) {
            reply = "cwd -> " + term_it->second + (gs.is_git_repo ? ("  [" + gs.branch + "]") : "");
        } else {
            reply = "(exit " + std::to_string(res.exit_code) + ")";
        }
    }
    if (reply.size() > 8192) reply = reply.substr(0, 8192) + "\n... [truncado]";
    space_mgr.set_pane_state(pid, res.exit_code == 0 ? wh::PaneState::Done : wh::PaneState::Blocked);
    append_chat_message(pid, wh::Role::Assistant, reply);
    sync_state();
}

bool LiveTuiRuntime::Impl::change_active_directory(const std::string& target, std::string* err_out) {
    const std::string cur_dir = app.state().workspace_dir.empty() ? cfg.workspace_dir : app.state().workspace_dir;
    std::string raw = wh::trim_ws(target);
    if (raw.empty() || raw == "~") raw = wh::home_directory();
    else if (raw.rfind("~/", 0) == 0) raw = wh::expand_user_path(raw);

    std::filesystem::path candidate(raw);
    if (candidate.is_relative()) {
        candidate = std::filesystem::path(cur_dir) / candidate;
    }
    std::error_code ec;
    auto canon = std::filesystem::weakly_canonical(candidate, ec);
    std::string new_dir = (!ec && !canon.empty()) ? canon.string() : candidate.lexically_normal().string();
    if (!std::filesystem::is_directory(new_dir, ec) || ec) {
        if (err_out) *err_out = "Diretorio invalido: " + target;
        app.state().status_flash = "Pasta invalida: " + target;
        return false;
    }

    const std::string active_pid = space_mgr.active_pane_id();
    auto term_it = terminal_pane_cwd.find(active_pid);
    if (term_it != terminal_pane_cwd.end()) {
        terminal_pane_prev_cwd[active_pid] = term_it->second;
        term_it->second = new_dir;
    } else if (wh::AgentEngine* eng = active_engine()) {
        eng->set_workspace_dir(new_dir);
    }

    auto gs = wh::GroundTruthLedger::probe_git_state(new_dir);
    const std::string branch   = gs.is_git_repo ? gs.branch : "no-git";
    const std::string dir_name = (new_dir == wh::home_directory()) ? "~" : space_display_name(new_dir);
    const std::string remote   = detect_git_remote_label(new_dir);

    wh::PaneSession ps;
    if (space_mgr.get_pane(active_pid, ps)) {
        space_mgr.update_space_path(ps.space_id, new_dir, dir_name, branch,
                                    static_cast<int>(gs.modified_files.size()),
                                    static_cast<int>(gs.added_files.size()));
    }

    auto& st = app.state();
    st.workspace_dir    = new_dir;
    st.repo_name        = dir_name;
    st.branch           = branch;
    st.git_remote_label = remote;
    st.selected_file_idx = 0;
    st.explorer_scroll   = 0;
    last_explorer_ws_.clear(); // force fresh Windows-Explorer all-collapsed view on cd
    apply_explorer_scan_collapsed_default(st, new_dir, scan_workspace_explorer(new_dir, gs));
    st.spaces            = build_space_views(space_mgr);
    st.status_flash      = "Pasta -> " + new_dir;
    st.terminal_logs.push_back("[dir] " + new_dir + " [" + branch + "] · " + remote);

    init_mako_store_and_supervisor(new_dir);
    load_workspace_input_history(new_dir);
    seed_file_watches(new_dir, st.files);
    return true;
}

void LiveTuiRuntime::Impl::wire_callbacks() {
    app.on_toggle_space = [this](const std::string& sid) {
        space_mgr.toggle_space_expanded(sid);
        sync_state();
    };
    app.on_select_pane = [this](const std::string& pid) {
        if (space_mgr.select_pane(pid)) {
            update_wg_target_for_active_pane();
            sync_state();
        }
    };
    app.on_new_pane = [this](const std::string& sid) {
        std::string pid = spawn_pane_for_space(sid);
        if (!pid.empty()) {
            space_mgr.select_pane(pid);
            app.state().terminal_logs.push_back("[projeto] nova pane " + pid);
            sync_state();
        }
    };
    app.on_new_pane_with_kind = [this](const std::string& sid, const std::string& preset) {
        std::string target_sid = sid;
        if (target_sid.empty()) {
            wh::PaneSession cur_ps;
            if (space_mgr.get_pane(space_mgr.active_pane_id(), cur_ps)) target_sid = cur_ps.space_id;
        }
        if (target_sid.empty()) {
            auto sps = space_mgr.snapshot_spaces();
            if (!sps.empty()) target_sid = sps.front().id;
        }
        if (target_sid.empty()) return;

        std::string pid;
        if (preset == "terminal") {
            pid = spawn_terminal_pane_for_space(target_sid);
        } else {
            const wh::AccountProfile* prof = find_profile_for_preset(preset);
            std::string prof_id = prof ? prof->id : "";
            pid = spawn_pane_for_space(target_sid, "", prof_id);
        }
        if (!pid.empty()) {
            space_mgr.set_space_expanded(target_sid, true);
            space_mgr.select_pane(pid);
            app.state().terminal_logs.push_back("[projeto] aberta pane '" + preset + "' (" + pid + ")");
            sync_state();
        }
    };
    app.on_open_or_create_project = [this](const std::string& raw_path, bool git_init, const std::string& agenfk_id) {
        std::string expanded = wh::expand_user_path(wh::trim_ws(raw_path));
        if (expanded.empty()) return;
        std::error_code ec;
        if (!std::filesystem::exists(expanded, ec)) {
            std::filesystem::create_directories(expanded, ec);
            if (ec) {
                app.state().terminal_logs.push_back("[projeto] erro ao criar pasta: " + ec.message());
                return;
            }
        }
        if (git_init && !std::filesystem::exists(std::filesystem::path(expanded) / ".git", ec)) {
            (void)wh::run_process_isolated("git", {"init", "-q"}, expanded, {}, {}, "", nullptr, 5000);
        }
        for (const auto& sp : space_mgr.snapshot_spaces()) {
            if (sp.repo_path == expanded) {
                space_mgr.set_space_expanded(sp.id, true);
                if (!sp.panes.empty()) space_mgr.select_pane(sp.panes.front().id);
                app.state().terminal_logs.push_back("[projeto] focado projeto existente: " + sp.name);
                sync_state();
                return;
            }
        }
        wh::GroundTruthLedger tmp_ledger;
        (void)tmp_ledger.open(expanded, cfg.harness_dir);
        auto gs = tmp_ledger.capture_git_state();
        std::string sname = space_display_name(expanded);
        std::string branch = gs.is_git_repo ? gs.branch : "no-git";
        std::string sid = space_mgr.add_space(sname, expanded, branch, true);
        space_mgr.set_space_git_counts(sid, static_cast<int>(gs.modified_files.size()),
                                       static_cast<int>(gs.added_files.size()), branch);
        std::string pid = spawn_pane_for_space(sid);
        if (!pid.empty()) space_mgr.select_pane(pid);
        if (!agenfk_id.empty()) {
            app.state().agenfk_project_id = agenfk_id;
            app.state().agenfk_project_name = sname;
        }
        app.state().terminal_logs.push_back("[projeto] aberto: " + sname + " (" + expanded + ")");
        refresh_project_candidates();
        sync_state();
    };
    app.on_open_new_terminal = [this](const std::string& raw_dir) {
        std::string dir = raw_dir.empty() ? wh::home_directory() : wh::expand_user_path(wh::trim_ws(raw_dir));
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) {
            dir = wh::home_directory();
        } else {
            auto canon = std::filesystem::weakly_canonical(std::filesystem::path(dir), ec);
            if (!ec && !canon.empty()) dir = canon.string();
        }
        auto gs = wh::GroundTruthLedger::probe_git_state(dir);
        std::string sname = (dir == wh::home_directory()) ? "~" : space_display_name(dir);
        std::string branch = gs.is_git_repo ? gs.branch : "no-git";
        std::string sid = space_mgr.add_space(sname, dir, branch, true);
        space_mgr.set_space_git_counts(sid, static_cast<int>(gs.modified_files.size()),
                                       static_cast<int>(gs.added_files.size()), branch);
        std::string pid = spawn_terminal_pane_for_space(sid);
        if (!pid.empty()) {
            space_mgr.select_pane(pid);
            app.state().terminal_logs.push_back(
                "[terminal] aberto em " + dir + " — use 'cd <pasta>' para navegar; o menu lateral acompanha!");
        }
        sync_state();
    };
    app.on_refresh_agenfk = [this]() {
        refresh_agenfk_board();
        app.state().terminal_logs.push_back("[agenfk] " + std::to_string(app.state().agenfk_cards.size()) +
                                            " cards carregados para " + app.state().agenfk_project_name);
    };
    app.on_work_agenfk_card = [this](const std::string& item_id) {
        const wh::AgenFkItem* chosen = nullptr;
        for (const auto& it : cached_agenfk_items) {
            if (it.id == item_id) { chosen = &it; break; }
        }
        if (!chosen) return;
        auto gk = agenfk_client.gatekeeper(chosen->id, "Working on card from mako", app.state().workspace_dir);
        std::string card_prompt = wh::build_card_prompt(*chosen, gk.raw_stdout);
        app.state().terminal_logs.push_back("[agenfk] iniciando card #" + chosen->short_id + ": " + chosen->title);
        start_async_llm_turn(space_mgr.active_pane_id(), card_prompt);
    };
    app.on_open_agenfk_ui = [this](const std::string& item_id) {
        auto r = agenfk_client.open_ui(item_id);
        app.state().terminal_logs.push_back(r.ok ? ("[agenfk] dashboard aberto (" + item_id + ")")
                                                 : ("[agenfk] erro ao abrir UI: " + r.message));
    };
    wire_model_callbacks();
    app.on_refresh_memory = [this]() {
        refresh_memory_view();
        app.state().terminal_logs.push_back(
            "[memory] carregadas " + std::to_string(app.state().memory_items.size()) +
            " memorias soberanas (Global: " + std::to_string(app.state().memory_global_count) +
            ", Projeto: " + std::to_string(app.state().memory_project_count) + ")");
    };
    app.on_toggle_memory_pin = [this](const std::string& id, bool new_pinned) {
        shared_memory.set_pinned(id, new_pinned);
        refresh_memory_view();
        app.state().terminal_logs.push_back(
            std::string("[memory] ") + id + (new_pinned ? " fixada no prefixo cache-friendly" : " desfixada"));
    };
    app.on_forget_memory = [this](const std::string& id) {
        shared_memory.forget(id);
        refresh_memory_view();
        app.state().terminal_logs.push_back("[memory] memoria " + id + " arquivada (bi-temporal)");
    };
    app.on_consolidate_memory = [this]() {
        size_t added = 0;
        if (wh::AgentEngine* eng = active_engine()) {
            added = shared_memory.consolidate_from_ledger(eng->ledger(), eng->config().model_name);
        } else {
            wh::GroundTruthLedger led;
            (void)led.open(app.state().workspace_dir.empty() ? cfg.workspace_dir : app.state().workspace_dir, cfg.harness_dir);
            added = shared_memory.consolidate_from_ledger(led, "manual-consolidate");
        }
        refresh_memory_view();
        app.state().terminal_logs.push_back(
            "[memory] consolidacao concluida: +" + std::to_string(added) + " novos fatos duraveis");
    };
    app.on_close_pane = [this](const std::string& pid) {
        const size_t total_panes = pane_engines.size() + terminal_pane_cwd.size();
        if (total_panes <= 1) {
            app.state().terminal_logs.push_back("[projeto] nao e possivel fechar a ultima pane");
            return;
        }
        if (turn_running_.load(std::memory_order_acquire)) {
            app.state().status_flash = "Aguarde ou pressione Esc antes de fechar a pane";
            return;
        }
        if (space_mgr.close_pane(pid)) {
            pane_engines.erase(pid);
            pane_profile_kinds.erase(pid);
            terminal_pane_cwd.erase(pid);
            terminal_pane_prev_cwd.erase(pid);
            pane_ui_messages.erase(pid);
            pane_synced_history_n.erase(pid);
            pane_has_optimistic_user.erase(pid);
            app.state().terminal_logs.push_back("[projeto] fechada pane " + pid);
            sync_state();
        }
    };
    wire_integration_callbacks();
    app.on_run_insights = [this]() {
        app.state().layout.agentcenter_open = true;
        refresh_agentcenter_on_demand();
        auto br = wh::build_guarded_briefing(app.state().insights);
        app.state().terminal_logs.push_back("[insights] " + br.text);
        for (const auto& f : br.findings) {
            app.state().terminal_logs.push_back("  [" + f.severity + "] " + f.text);
        }
    };
    app.on_save_layout = [this](const std::string& th, const wh::LayoutConfig& l) {
        if (save_layout_preserving_toml(opts.resolved_toml, th, l)) {
            app.state().terminal_logs.push_back("[layout] saved to " + opts.resolved_toml);
        } else {
            app.state().terminal_logs.push_back("[layout] failed to write " + opts.resolved_toml);
        }
    };

    // W6 Execution Mode Wiring + Discipline Badge
    app.on_change_execution_mode = [this](int mode) {
        int clamped = std::clamp(mode, 0, 2);
        wh::AgentExecutionMode next_m = static_cast<wh::AgentExecutionMode>(clamped);
        wh::ecosystem::DisciplineIdentity did{};
        {
            std::lock_guard<std::mutex> mlk(state_meta_mu_);
            current_exec_mode = next_m;
            gamification.set_discipline(current_exec_mode == wh::AgentExecutionMode::Plan
                                            ? wh::ecosystem::AgentDiscipline::Arquiteto
                                            : wh::ecosystem::AgentDiscipline::Executor);
            did = gamification.current_identity();
        }
        for (auto& [pid, eng] : pane_engines) {
            if (eng) eng->set_execution_mode(next_m);
            space_mgr.mutate_pane(pid, [&](wh::PaneSession& ps) {
                ps.cockpit.approval_mode = wh::execution_mode_name(next_m);
            });
        }
        app.state().execution_mode       = clamped;
        app.state().cockpit.approval_mode = wh::execution_mode_name(next_m);
        app.state().gamification_badge   = format_gamification_badge_now();
        app.state().terminal_logs.push_back(
            "[mode] " + std::string(wh::execution_mode_name(next_m)) +
            " · " + did.icon + " " + did.name);
    };

    wire_approval_callbacks();

    // W6 Sidebar & /cd Directory Navigation Wiring
    app.on_change_directory = [this](const std::string& target) {
        (void)change_active_directory(target);
    };

    // P1 Multiline Composer History Persistence Wiring
    app.on_history_pushed = [this](const std::string&) {
        save_workspace_input_history(active_workspace_dir());
    };

    // W6 Async Prompt & Slash Command Submission
    app.on_submit_prompt = [this](const std::string& text) {
        const std::string active_pid = space_mgr.active_pane_id();
        std::string trimmed = wh::trim_ws(text);
        if (trimmed.empty()) return;

        if (app.state().composer.history.empty() || app.state().composer.history.back() != text) {
            app.state().composer.push_history(text);
            save_workspace_input_history(active_workspace_dir());
        }

        if (terminal_pane_cwd.find(active_pid) != terminal_pane_cwd.end()) {
            run_terminal_pane_command(active_pid, trimmed, /*from_remote=*/false);
            return;
        }
        if (trimmed[0] == '/' && handle_slash_command(active_pid, trimmed)) {
            return;
        }
        if (trimmed[0] == '!') {
            handle_bang_command(active_pid, trimmed);
            return;
        }
        start_async_llm_turn(active_pid, text);
    };

    wire_diff_callbacks();
    wire_checkpoint_and_step_callbacks();
    app.on_manual_handoff = [this]() {
        (void)handle_slash_command(space_mgr.active_pane_id(), "/handoff");
    };

    // W6 Non-Blocking Live Poll Tick (drains async turn state + approval modal + WarpGrid telemetry)
    app.on_poll_tick = [this](wh::tui::WorkbenchState& st) {
        drain_collie_prompts(st);

        // 2. Drain shared async turn state under turn_mu_
        bool need_open_modal  = false;
        bool need_close_modal = false;
        wh::ApprovalRequest modal_req;
        bool finished_now = false;
        bool was_shell_task = false;
        bool was_subagent_task = false;
        std::string fin_pid;
        std::string fin_shell_reply;
        std::optional<wh::IsolatedProcessResult> terminal_result;
        int fin_shell_exit = 0;
        bool fin_subagent_ok = false;
        std::string fin_subagent_reply;
        std::string fin_subagent_summary;
        wh::AgentEngine::TurnResult fin_res;
        std::string fin_sup_alert;
        std::string fin_gamify_badge;
        float fin_tok_s = 0.0f;
        uint64_t fin_tokens = 0;
        bool fin_collie_reply_finalized = false;

        std::vector<std::string> skill_notices;
        std::string skill_notice_pid;
        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            for (auto& l : shared_turn_.pending_logs) {
                st.terminal_logs.push_back(std::move(l));
            }
            shared_turn_.pending_logs.clear();
            if (!shared_turn_.pending_skill_notices.empty()) {
                skill_notices = std::move(shared_turn_.pending_skill_notices);
                shared_turn_.pending_skill_notices.clear();
                skill_notice_pid = shared_turn_.pane_id;
            }

            if (shared_turn_.has_live_diffs) {
                st.pending_diffs = shared_turn_.live_pending_diffs;
                shared_turn_.has_live_diffs = false;
            }
            if (shared_turn_.has_live_steps) {
                st.steps = shared_turn_.live_steps;
                shared_turn_.has_live_steps = false;
            }
            if (shared_turn_.has_live_checkpoints) {
                st.checkpoints = shared_turn_.live_checkpoints;
                shared_turn_.has_live_checkpoints = false;
            }

            if (turn_running_.load(std::memory_order_acquire) || shared_turn_.turn_finished) {
                if (!shared_turn_.ttsr_alert.empty()) {
                    st.supervisor_alert = shared_turn_.ttsr_alert;
                }
            }

            if (shared_turn_.approval_resolved_remotely) {
                shared_turn_.approval_resolved_remotely = false;
                if (st.approval.visible) {
                    need_close_modal = true;
                }
            }

            if (turn_running_.load(std::memory_order_acquire)) {
                st.live.active              = true;
                live_turn_pid_              = shared_turn_.pane_id;
                st.live.phase               = shared_turn_.phase;
                st.live.active_tool         = shared_turn_.active_tool;
                st.live.live_tokens         = shared_turn_.live_tokens;
                st.live.uncommitted_tokens  = shared_turn_.uncommitted_tokens;
                st.live.live_tok_s          = shared_turn_.live_tok_s;
                const auto now_tp = std::chrono::steady_clock::now();
                const double wall_s = std::chrono::duration<double>(now_tp - shared_turn_.started_at).count();
                const bool in_round = shared_turn_.round_started_at.time_since_epoch().count() != 0;
                st.live.round_sec =
                    in_round ? std::chrono::duration<double>(now_tp - shared_turn_.round_started_at).count() : 0.0;
                st.live.elapsed_sec         = std::max(shared_turn_.elapsed_sec, wall_s);
                st.live.streaming_reasoning = shared_turn_.streaming_reasoning;
                st.live.streaming_content   = shared_turn_.streaming_content;

                if (shared_turn_.approval_pending && !st.approval.visible) {
                    need_open_modal = true;
                    modal_req = shared_turn_.pending_approval_req;
                } else if (!shared_turn_.approval_pending && st.approval.visible) {
                    need_close_modal = true;
                }
            }

            if (shared_turn_.turn_finished) {
                finished_now         = true;
                was_shell_task       = shared_turn_.is_shell_task;
                was_subagent_task    = shared_turn_.is_subagent_task;
                fin_pid              = shared_turn_.pane_id;
                fin_shell_reply      = std::move(shared_turn_.finished_shell_reply);
                terminal_result      = std::move(shared_turn_.terminal_result);
                fin_shell_exit       = shared_turn_.finished_shell_exit;
                fin_subagent_ok      = shared_turn_.finished_subagent_ok;
                fin_subagent_reply   = std::move(shared_turn_.finished_subagent_reply);
                fin_subagent_summary = std::move(shared_turn_.finished_subagent_summary);
                fin_res              = std::move(shared_turn_.finished_result);
                fin_sup_alert        = std::move(shared_turn_.finished_supervisor_alert);
                fin_gamify_badge     = std::move(shared_turn_.finished_gamification_badge);
                fin_tok_s            = shared_turn_.finished_tok_s;
                fin_tokens           = shared_turn_.finished_tokens;
                fin_collie_reply_finalized = shared_turn_.collie_reply_finalized;
                shared_turn_.turn_finished = false;
            }
        }

        if (!skill_notices.empty()) {
            const std::string target_pid =
                skill_notice_pid.empty() ? space_mgr.active_pane_id() : skill_notice_pid;
            for (const auto& sn : skill_notices) {
                append_chat_message(target_pid, wh::Role::System, sn, /*mirror_to_space=*/false);
            }
            app.show_toast(compact_snippet(skill_notices.back(), 72), 4500);
        }

        if (need_close_modal && st.approval.visible) {
            app.close_approval_modal();
        }
        if (need_open_modal) {
            app.open_approval_modal(modal_req.tool_name, modal_req.target,
                                    modal_req.reason, modal_req.mode_label);
        }

        sync_warpgrid_telemetry(st);

        // 4. Finalize completed async turn (join worker cleanly on UI thread)
        if (finished_now) {
            if (turn_worker_.joinable()) {
                turn_worker_.join();
            }
            st.live.active = false;
            st.live.uncommitted_tokens = 0;
            st.live.round_sec = 0.0;
            st.live.phase.clear();
            st.live.active_tool.clear();
            st.live.streaming_reasoning.clear();
            st.live.streaming_content.clear();
            if (st.approval.visible) {
                app.close_approval_modal();
            }

            if (terminal_result) {
                finish_terminal_pane_command(fin_pid, std::move(*terminal_result));
                emit_collie_beacon_async("done", "shell-done", store_session_id, st.workspace_dir);
            } else if (was_shell_task) {
                append_chat_message(fin_pid, wh::Role::Assistant, fin_shell_reply);
                space_mgr.set_pane_state(fin_pid, fin_shell_exit == 0 ? wh::PaneState::Done : wh::PaneState::Blocked);
                emit_collie_beacon_async("done", "shell-done", store_session_id, st.workspace_dir);
                sync_state();
            } else if (was_subagent_task) {
                append_chat_message(fin_pid, wh::Role::Assistant, fin_subagent_reply);
                space_mgr.set_pane_state(fin_pid, fin_subagent_ok ? wh::PaneState::Done : wh::PaneState::Blocked);
                st.status_flash = fin_subagent_summary;
                emit_collie_beacon_async("done", fin_subagent_summary, store_session_id, st.workspace_dir);
                sync_state();
            } else {
                if (fin_tok_s > 0.05f)  st.last_tok_s = fin_tok_s;
                if (fin_tokens > 0)     st.last_turn_tokens = fin_tokens;
                st.supervisor_alert   = fin_sup_alert;
                st.gamification_badge = fin_gamify_badge;

                if (!fin_res.ok) {
                    std::string err_line = "[error] " + fin_res.error;
                    if (fin_res.error.find("Connection refused") != std::string::npos ||
                        fin_res.error.find("connect failed") != std::string::npos) {
                        std::string ep_hint;
                        if (auto eit = pane_engines.find(fin_pid); eit != pane_engines.end() && eit->second) {
                            ep_hint = eit->second->config().endpoint;
                        }
                        err_line += "\n  -> Servidor offline";
                        if (!ep_hint.empty()) err_line += " (" + ep_hint + ")";
                        err_line += ". Pressione F6 (ou /model) para escolher um modelo ✓ pronto, ou inicie o WarpGrid com 'mako qwen'.";
                    }
                    st.terminal_logs.push_back(err_line);
                    append_chat_message(fin_pid, wh::Role::Assistant, err_line);
                    space_mgr.emit_pane_settled(fin_pid, "unanswered", "error", /*transition_to_idle=*/false);
                    space_mgr.set_pane_state(fin_pid, wh::PaneState::Blocked);
                    st.status_flash = (fin_res.error.find("Cancel") != std::string::npos)
                                          ? "Turno cancelado"
                                          : ("Erro: " + compact_snippet(fin_res.error, 48));
                    emit_collie_beacon_async("done", "turn-error", store_session_id, st.workspace_dir);
                } else {
                    if (!fin_collie_reply_finalized) {
                        space_mgr.append_pane_event(fin_pid, "reply", fin_res.assistant_text);
                    }
                    space_mgr.emit_pane_settled(fin_pid, "answered", "", /*transition_to_idle=*/false);
                    space_mgr.set_pane_state(fin_pid, wh::PaneState::Done);
                    {
                        // Clear any resolved/applied diff cards so chat never appears frozen on [Diff: ... ACCEPTED]
                        st.pending_diffs.erase(
                            std::remove_if(st.pending_diffs.begin(), st.pending_diffs.end(), [](const wh::FileDiff& d) {
                                if (!d.applied) return false;
                                return std::all_of(d.hunks.begin(), d.hunks.end(), [](const wh::DiffHunk& h) {
                                    return h.decision != wh::HunkDecision::Pending;
                                });
                            }),
                            st.pending_diffs.end());
                        const int xp_earned =
                            25 + static_cast<int>(fin_res.tool_calls_executed) * 15 +
                            (fin_sup_alert.empty() ? 20 : 0);
                        const std::string headline =
                            "[missao] Missao concluida! +" + std::to_string(xp_earned) + " XP";
                        std::ostringstream m_oss;
                        if (fin_tok_s > 0.1f) {
                            char tbuf[32];
                            std::snprintf(tbuf, sizeof(tbuf), " · %.1f tok/s", fin_tok_s);
                            m_oss << tbuf;
                        }
                        if (fin_res.tool_calls_executed > 0) {
                            m_oss << " · " << fin_res.tool_calls_executed << " acao(oes)";
                        }
                        const std::string stats = m_oss.str();
                        const std::string badge = fin_gamify_badge.empty() ? "" : (" · " + fin_gamify_badge);
                        append_chat_message(fin_pid, wh::Role::System, headline + badge + stats,
                                            /*mirror_to_space=*/false);
                        // The toast lands in the status bar, which already shows the badge.
                        app.show_toast(compact_snippet(headline + stats, 76), 5000);
                    }
                    emit_collie_beacon_async("done", "turn-ok", store_session_id, st.workspace_dir);
                }
                if (auto eit = pane_engines.find(fin_pid); eit != pane_engines.end() && eit->second) {
                    auto csnap = eit->second->cockpit().snapshot();
                    wh::ProfileKind pk = wh::ProfileKind::WarpGrid;
                    if (auto pit = pane_profile_kinds.find(fin_pid); pit != pane_profile_kinds.end()) {
                        pk = pit->second;
                    }
                    enrich_cockpit_snapshot(csnap, eit->second->config().workspace_dir,
                                            st.branch, st.git_remote_label,
                                            eit->second->config().endpoint, pk);
                    space_mgr.update_pane_cockpit(fin_pid, csnap);
                }
                sync_state();
            }
        }

        // Every tick, every provider: the cockpit always shows the engine's current numbers.
        if (auto eit = pane_engines.find(space_mgr.active_pane_id());
            eit != pane_engines.end() && eit->second) {
            st.cockpit = build_live_cockpit(*eit->second, eit->first, eit->second->config().workspace_dir,
                                            st.branch, st.git_remote_label);
        }

        // 5. Non-blocking Linux inotify poll
        if (file_tracker.is_watching_enabled()) {
            auto ext_changes = file_tracker.poll_external_changes();
            if (!ext_changes.empty()) {
                std::string first_name = std::filesystem::path(ext_changes.front().path).filename().string();
                std::string note = std::string("[inotify] external ") +
                                   (ext_changes.front().deleted ? "delete: " : "edit: ") +
                                   first_name;
                if (ext_changes.size() > 1) {
                    note += " (+" + std::to_string(ext_changes.size() - 1) + " more)";
                }
                st.status_flash = note;
                st.terminal_logs.push_back(std::move(note));
            }
        }

#ifndef _WIN32
        // 6. Non-blocking mako-daemon event scoop
        if (daemon_client.is_connected()) {
            (void)daemon_client.poll_events(0, [&](const wh::daemon::DaemonEvent& ev) {
                if (ev.type == "pane.exited") {
                    std::string note = "[daemon] pane " + ev.pane_id +
                                       " exited (code=" + std::to_string(ev.exit_code) + ")";
                    st.status_flash = note;
                    st.terminal_logs.push_back(std::move(note));
                }
            });
        }
#endif

        // 7. Periodic cockpit refresh (1.5s cadence, skipped while active engine is mid-turn to avoid races)
        const int64_t now = steady_now_ms();
        if (now - last_poll_ms < 1500) return;
        last_poll_ms = now;
        if (!turn_running_.load(std::memory_order_acquire)) {
            st.gamification_badge = format_gamification_badge_now();
            if (wh::AgentEngine* eng = active_engine()) {
                const bool collect_ac = st.layout.agentcenter_open;
                eng->cockpit().update_machine_health(wh::sample_machine_health());
                eng->cockpit().set_collie_status(
                    collie_server.running() || collie_external_active,
                    collie_server.is_phone_active(), collie_bound_desc);
                st.cockpit = build_live_cockpit(*eng, space_mgr.active_pane_id(), eng->config().workspace_dir,
                                                st.branch, st.git_remote_label);
                space_mgr.update_pane_cockpit(space_mgr.active_pane_id(), st.cockpit);
                if (collect_ac) {
                    wh::InsightOptions iopts;
                    iopts.handoff_index = &handoff_idx;
                    st.insights = wh::evaluate_insights(space_mgr.snapshot_spaces(), st.cockpit.machine, iopts);
                }
                st.spaces = build_space_views(space_mgr);
            }
        }
    };
}

} // namespace wh::cli
