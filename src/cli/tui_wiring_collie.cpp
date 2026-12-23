#include "tui_wiring_internal.hpp"
#include "harness/collie_spaces_adapter.hpp"
#include "harness/context_mode.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace wh::cli {

using tui_wiring_detail::emit_collie_beacon_async;
using tui_wiring_detail::lower_copy;

namespace {

bool is_unix_socket_live(const std::string& sock_path) {
#ifdef _WIN32
    (void)sock_path;
    return false;
#else
    if (sock_path.empty()) return false;
    struct stat st{};
    if (::lstat(sock_path.c_str(), &st) != 0) return false;
    if (!S_ISSOCK(st.st_mode)) return false;

    struct sockaddr_un addr{};
    if (sock_path.size() >= sizeof(addr.sun_path)) return false;

    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int fdfl = ::fcntl(fd, F_GETFD, 0);
    if (fdfl >= 0) (void)::fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);

    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);

    int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    bool live = false;
    if (rc == 0) {
        live = true;
    } else if (errno == EINPROGRESS || errno == EAGAIN) {
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        if (::poll(&pfd, 1, 50) > 0) {
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                live = true;
            }
        }
    }
    ::close(fd);
    return live;
#endif
}

std::string find_collie_binary() {
#ifdef _WIN32
    return wh::find_executable_in_path("collie");
#else
    std::string bin = wh::find_executable_in_path("collie");
    if (!bin.empty()) return bin;
    std::string fallback = wh::expand_user_path("~/.local/bin/collie");
    if (!fallback.empty() && ::access(fallback.c_str(), X_OK) == 0) {
        return fallback;
    }
    return {};
#endif
}

wh::ApprovalDecision parse_remote_approval_answer(const std::string& raw) {
    std::string low = lower_copy(wh::trim_ws(raw));
    if (low == "1" || low == "a" || low == "allow" || low == "allow-once" ||
        low == "allow_once" || low == "accept" || low == "yes" || low == "y" ||
        low == "ok" || low == "permitir 1x" || low == "permitir" ||
        low.rfind("permitir 1", 0) == 0) {
        return wh::ApprovalDecision::AllowOnce;
    }
    if (low == "2" || low == "s" || low == "session" || low == "allow-session" ||
        low == "allow_session" || low == "allow-always" || low == "allow_always" ||
        low == "always" || low == "always allow" ||
        low == "permitir na sessao" || low == "permitir na sessão" ||
        low.find("sess") != std::string::npos) {
        return wh::ApprovalDecision::AllowSessionTool;
    }
    return wh::ApprovalDecision::Deny;
}

} // namespace

namespace tui_wiring_detail {

bool spawn_detached_process(const std::string& exe,
                            const std::vector<std::string>& args,
                            const std::string& stdin_payload) {
    if (exe.empty()) return false;
#ifdef _WIN32
    std::thread([exe, args, stdin_payload]() {
        (void)wh::run_process_isolated(exe, args, "", {}, {}, stdin_payload, nullptr, 15000);
    }).detach();
    return true;
#else
    int in_pipe[2] = {-1, -1};
    if (!stdin_payload.empty()) {
        if (::pipe(in_pipe) != 0) return false;
        std::string bounded = (stdin_payload.size() > 2048u) ? stdin_payload.substr(0, 2048u) : stdin_payload;
        ssize_t w = ::write(in_pipe[1], bounded.data(), bounded.size());
        (void)w;
        ::close(in_pipe[1]);
        in_pipe[1] = -1;
    }

    std::vector<std::string> argv_storage;
    argv_storage.reserve(args.size() + 1);
    argv_storage.push_back(exe);
    for (const auto& a : args) argv_storage.push_back(a);
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(argv_storage.size() + 1);
    for (auto& s : argv_storage) argv_ptrs.push_back(s.data());
    argv_ptrs.push_back(nullptr);

    pid_t pid1 = ::fork();
    if (pid1 < 0) {
        if (in_pipe[0] >= 0) ::close(in_pipe[0]);
        return false;
    }
    if (pid1 == 0) {
        (void)::setsid();
        pid_t pid2 = ::fork();
        if (pid2 != 0) {
            ::_exit(0);
        }
        int devnull = ::open("/dev/null", O_RDWR);
        if (in_pipe[0] >= 0) {
            (void)::dup2(in_pipe[0], STDIN_FILENO);
            ::close(in_pipe[0]);
        } else if (devnull >= 0) {
            (void)::dup2(devnull, STDIN_FILENO);
        }
        if (devnull >= 0) {
            (void)::dup2(devnull, STDOUT_FILENO);
            (void)::dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        ::execvp(exe.c_str(), argv_ptrs.data());
        ::_exit(127);
    }

    if (in_pipe[0] >= 0) ::close(in_pipe[0]);
    int status = 0;
    while (::waitpid(pid1, &status, 0) < 0 && errno == EINTR) {}
    return true;
#endif
}

void emit_collie_beacon_async(const std::string& state,
                              const std::string& detail,
                              const std::string& session_id,
                              const std::string& cwd) {
    const char* hp  = std::getenv("HERDR_PANE");
    const char* hpi = std::getenv("HERDR_PANE_ID");
    const char* cb  = std::getenv("COLLIE_BEACON");
    const bool enabled = (hp && hp[0] != '\0') || (hpi && hpi[0] != '\0') || (cb && cb[0] != '\0');
    if (!enabled) return;

    const std::string collie_bin = find_collie_binary();
    if (collie_bin.empty()) return;

    // Collie `beacon emit` reads a JSON hook payload on stdin (UserPromptSubmit=working,
    // Notification(idle_prompt)=waiting/blocked, Stop=idle/done).
    wh::Json payload = wh::Json::object();
    if (state == "working") {
        payload["hook_event_name"] = "UserPromptSubmit";
    } else if (state == "blocked" || state == "waiting") {
        payload["hook_event_name"]   = "Notification";
        payload["notification_type"] = "idle_prompt";
    } else {
        payload["hook_event_name"] = "Stop";
    }
    if (!session_id.empty()) payload["session_id"] = session_id;
    if (!cwd.empty())        payload["cwd"]        = cwd;
    if (!detail.empty())     payload["detail"]     = detail;

    (void)spawn_detached_process(collie_bin, {"beacon", "emit"}, payload.dump());
}

} // namespace tui_wiring_detail

std::string LiveTuiRuntime::Impl::resolve_collie_socket_path() const {
#ifdef _WIN32
    return {};
#else
    if (!cfg.collie_socket_path.empty()) {
        return wh::expand_user_path(cfg.collie_socket_path);
    }
    if (const char* env_sock = std::getenv("COLLIE_DURABLE_SOCKET"); env_sock && env_sock[0] != '\0') {
        return wh::expand_user_path(env_sock);
    }
    if (const char* xdg_rt = std::getenv("XDG_RUNTIME_DIR"); xdg_rt && xdg_rt[0] != '\0') {
        std::string base(xdg_rt);
        while (base.size() > 1 && base.back() == '/') base.pop_back();
        return base + "/mako/collie.sock";
    }
    std::string uid_dir = "/run/user/" + std::to_string(::geteuid()) + "/mako";
    std::error_code ec;
    if (std::filesystem::is_directory(uid_dir, ec) && !ec) {
        return uid_dir + "/collie.sock";
    }
    return wh::default_collie_socket_path();
#endif
}

bool LiveTuiRuntime::Impl::should_enable_collie() const {
#ifdef _WIN32
    return false;
#else
    if (opts.collie_force_disable) return false;
    if (cfg.collie_enabled || opts.collie_force_enable ||
        !cfg.collie_socket_path.empty() || !cfg.collie_http_bind.empty()) {
        return true;
    }
    if (const char* auto_env = std::getenv("MAKO_COLLIE_AUTO"); auto_env && auto_env[0] != '\0') {
        std::string v = lower_copy(auto_env);
        if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
        if (v == "0" || v == "false" || v == "no" || v == "off") return false;
    }
    // Avoid grabbing the host's live Collie socket during mock/demo/snapshot runs unless explicitly requested.
    if (opts.mock_mode || opts.demo_mode || opts.snapshot_mode) return false;

    std::error_code ec;
    if (const char* xdg_rt = std::getenv("XDG_RUNTIME_DIR"); xdg_rt && xdg_rt[0] != '\0') {
        std::string rt_dir = std::string(xdg_rt) + "/mako";
        if (std::filesystem::is_directory(rt_dir, ec) && !ec) return true;
    }
    std::string uid_dir = "/run/user/" + std::to_string(::geteuid()) + "/mako";
    if (std::filesystem::is_directory(uid_dir, ec) && !ec) return true;
    return !find_collie_binary().empty();
#endif
}

void LiveTuiRuntime::Impl::init_collie() {
    if (!should_enable_collie()) return;
    wh::CollieSpaceHooks chooks;
    chooks.on_remote_send = [this](const std::string& pid, const std::string& text) {
        std::lock_guard<std::mutex> lk(remote_mu);
        remote_prompts.emplace_back(pid, text);
    };
    chooks.on_remote_answer = [this](const std::string& pid, const std::string& ask_id, const std::string& answer) {
        const wh::ApprovalDecision dec = parse_remote_approval_answer(answer);
        bool woke = false;
        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            if (shared_turn_.approval_pending &&
                (shared_turn_.pending_approval_ask_id == ask_id ||
                 shared_turn_.pending_approval_pane_id == pid)) {
                shared_turn_.pending_approval_decision  = dec;
                shared_turn_.approval_resolved          = true;
                shared_turn_.approval_pending           = false;
                shared_turn_.approval_resolved_remotely = true;
                shared_turn_.pending_approval_ask_id.clear();
                shared_turn_.phase                      = "tool";
                shared_turn_.pending_logs.push_back(
                    "[collie] aprovacao respondida no celular: " + answer);
                woke = true;
            }
        }
        if (woke) {
            approval_cv_.notify_all();
        }
    };
    chooks.on_remote_abort = [this](const std::string& pid) {
        turn_cancel_.store(true, std::memory_order_release);
        std::string ask_id;
        std::string ask_pid;
        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            if (shared_turn_.approval_pending) {
                shared_turn_.pending_approval_decision  = wh::ApprovalDecision::Deny;
                shared_turn_.approval_resolved          = true;
                shared_turn_.approval_pending           = false;
                shared_turn_.approval_resolved_remotely = true;
                ask_id  = std::move(shared_turn_.pending_approval_ask_id);
                ask_pid = std::move(shared_turn_.pending_approval_pane_id);
            }
            shared_turn_.pending_logs.push_back("[collie] abort solicitado do celular (" + pid + ")");
        }
        approval_cv_.notify_all();
        if (!ask_id.empty() && !ask_pid.empty()) {
            (void)space_mgr.answer_pane_ask(ask_pid, ask_id, "Abortado");
        }
        emit_collie_beacon_async("done", "remote-abort", store_session_id, cfg.workspace_dir);
    };
    chooks.on_remote_action = [this](const std::string& pid, const std::string& action_id, std::string& note) -> bool {
        if (action_id == "cycle_mode") {
            // H7: Never escalate to AUTO remotely unless --auto-approve was explicitly passed at launch.
            int next_mode = 1;
            {
                std::lock_guard<std::mutex> mlk(state_meta_mu_);
                if (opts.auto_approve) {
                    next_mode = (static_cast<int>(current_exec_mode) + 1) % 3;
                } else {
                    next_mode = (current_exec_mode == wh::AgentExecutionMode::Plan) ? 1 : 0;
                }
                current_exec_mode = static_cast<wh::AgentExecutionMode>(next_mode);
            }
            const auto next_m = static_cast<wh::AgentExecutionMode>(next_mode);
            const std::string mode_str(wh::execution_mode_name(next_m));
            for (auto& [epid, eng] : pane_engines) {
                if (eng) eng->set_execution_mode(next_m);
            }
            space_mgr.mutate_pane(pid, [&](wh::PaneSession& ps) {
                ps.cockpit.approval_mode = mode_str;
            });
            remote_mode_request_.store(next_mode, std::memory_order_release);
            note = "Modo alterado -> [" + mode_str + "]";
            return true;
        }
        if (action_id == "warpgrid_status") {
            wh::warpgrid::WarpGridSnapshot snap_copy;
            wh::warpgrid::AdvisorActions   act_copy;
            std::string                    ep_copy;
            {
                std::lock_guard<std::mutex> lk(wg_mu);
                snap_copy = wg_cached_snap;
                act_copy  = wg_cached_actions;
                ep_copy   = wg_target_endpoint;
            }
            if (ep_copy.empty()) {
                auto it = pane_engines.find(pid);
                ep_copy = (it != pane_engines.end() && it->second)
                              ? it->second->config().endpoint
                              : cfg.endpoint;
            }
            note = format_warpgrid_status_text(snap_copy, act_copy, ep_copy);
            return true;
        }
        auto it = pane_engines.find(pid);
        if (it == pane_engines.end() || !it->second) return false;
        if (action_id == "handoff") {
            auto pkt = it->second->trigger_handoff();
            note = "Compactacao seamless #" + std::to_string(pkt.seq) + " (" +
                   std::to_string(pkt.prev_ctx_tokens) + " -> " +
                   std::to_string(pkt.new_ctx_tokens) + " tok)";
            space_mgr.update_pane_cockpit(pid, it->second->cockpit().snapshot());
            return true;
        }
        if (action_id == "checkpoint") {
            auto ck = it->second->create_checkpoint("collie-mobile");
            note = "Checkpoint #" + std::to_string(ck.id);
            return true;
        }
        if (action_id == "repo_map") {
            auto rm = wh::build_compact_repo_map(it->second->config().workspace_dir, 40, 2800);
            note = "## Repo Map (" + std::to_string(rm.files_scanned) + " arquivos, " +
                   std::to_string(rm.symbols_extracted) + " simbolos, ~" +
                   std::to_string(rm.est_tokens) + " tok)\n```\n" + rm.text + "```";
            return true;
        }
        if (action_id == "switch_profile") {
            std::string cur_prof = it->second->cockpit().snapshot().active_profile_id;
            std::string next_id  = profile_mgr.cycle_profile_id(cur_prof);
            const wh::AccountProfile* np = profile_mgr.get(next_id);
            if (!np) return false;
            apply_profile_to_pane(pid, *np);
            space_mgr.update_pane_cockpit(pid, it->second->cockpit().snapshot());
            note = "Conta alterada -> " + np->label + " (" + it->second->config().model_name + ")";
            return true;
        }
        return false;
    };

    auto adapter = wh::make_collie_space_adapter(space_mgr, "mako", std::move(chooks));
    std::string cerr;
    bool started = false;
    if (!cfg.collie_http_bind.empty()) {
        std::string h;
        int p = 0;
        if (parse_host_port(cfg.collie_http_bind, h, p)) {
            started = collie_server.start_http(h, p, cfg.collie_bearer_token, std::move(adapter), cerr);
            if (started) collie_bound_desc = h + ":" + std::to_string(collie_server.bound_port());
        } else {
            cerr = "invalid --collie-http format (expected host:port)";
        }
    } else {
        std::string sock = resolve_collie_socket_path();
        if (is_unix_socket_live(sock)) {
            collie_external_active = true;
            collie_bound_desc      = sock;
            app.state().terminal_logs.push_back(
                "[collie] ativo via servico (" + sock + ")");
            return;
        }
        started = collie_server.start_unix(sock, std::move(adapter), cerr);
        if (started) collie_bound_desc = sock;
    }
    if (started) {
        collie_server.set_ready(true);
        app.state().terminal_logs.push_back("[collie] durable-wire v1 ativo em " + collie_bound_desc);
    } else {
        std::fprintf(stderr, "[collie] failed to start: %s\n", cerr.c_str());
    }
}

void LiveTuiRuntime::Impl::drain_collie_prompts(wh::tui::WorkbenchState& st) {
    // 0. Sync remote mode cycle triggered from Collie phone
    if (int rmode = remote_mode_request_.exchange(-1, std::memory_order_acq_rel); rmode >= 0) {
        if (app.on_change_execution_mode) {
            app.on_change_execution_mode(rmode);
        }
        st.status_flash = "[collie] modo -> " +
                          std::string(wh::execution_mode_name(static_cast<wh::AgentExecutionMode>(std::clamp(rmode, 0, 2))));
    }

    // 1. Drain remote Collie prompts (only when idle so we never double-spawn)
    if (!turn_running_.load(std::memory_order_acquire) && !turn_worker_.joinable()) {
        std::pair<std::string, std::string> next_remote;
        bool has_remote = false;
        {
            std::lock_guard<std::mutex> lk(remote_mu);
            if (!remote_prompts.empty()) {
                next_remote = std::move(remote_prompts.front());
                remote_prompts.pop_front();
                has_remote = true;
            }
        }
        if (has_remote) {
            std::string rtrimmed = wh::trim_ws(next_remote.second);
            const bool terminal = terminal_pane_cwd.contains(next_remote.first);
            if (terminal || (!rtrimmed.empty() && rtrimmed[0] == '!')) {
                // An approval may clear the composer. Preserve the local user's draft.
                const std::string draft     = st.input_buffer;
                const auto        draft_cur = st.input_cursor;
                if (terminal) run_terminal_pane_command(next_remote.first, rtrimmed, /*from_remote=*/true);
                else handle_bang_command(next_remote.first, rtrimmed);
                st.input_buffer = draft;
                st.input_cursor = draft_cur;
            } else if (!rtrimmed.empty() && rtrimmed[0] == '/' &&
                       handle_slash_command(next_remote.first, rtrimmed)) {
                // handled as slash command
            } else {
                start_async_llm_turn(next_remote.first, next_remote.second, /*from_remote=*/true);
            }
        }
    }
}

// ============================================================================
// LiveTuiRuntime Public Wrapper + Entrypoint
// ============================================================================

LiveTuiRuntime::LiveTuiRuntime(wh::tui::TuiApp& app,
                               const CliOptions& opts,
                               const wh::HarnessConfig& cfg,
                               wh::ProfileManager& profile_mgr,
                               wh::DiscoveryResult& disc,
                               const std::vector<SpaceLaunchSpec>& launch_spaces)
    : impl(std::make_unique<Impl>(app, opts, cfg, profile_mgr, disc, launch_spaces)) {}

LiveTuiRuntime::~LiveTuiRuntime() = default;

void LiveTuiRuntime::set_active_provider_for_test(std::shared_ptr<wh::LlmProvider> prov) {
    if (!impl || !prov) return;
    if (wh::AgentEngine* eng = impl->active_engine()) {
        eng->set_provider(std::move(prov));
    }
}

bool LiveTuiRuntime::is_turn_running() const {
    return impl && impl->turn_running_.load(std::memory_order_acquire);
}

bool LiveTuiRuntime::is_collie_running() const {
    return impl && impl->collie_server.running();
}

std::string LiveTuiRuntime::collie_bound_address() const {
    return impl ? impl->collie_bound_desc : std::string{};
}

std::string LiveTuiRuntime::active_pane_id() const {
    return impl ? impl->space_mgr.active_pane_id() : std::string{};
}

int run_live_tui_mode(const CliOptions& opts,
                      const wh::HarnessConfig& cfg,
                      wh::ProfileManager& profile_mgr,
                      wh::DiscoveryResult& disc,
                      const std::vector<SpaceLaunchSpec>& launch_spaces) {
    wh::tui::TuiApp app;
    LiveTuiRuntime runtime(app, opts, cfg, profile_mgr, disc, launch_spaces);
    return run_interactive_app(app, opts.no_alt_screen);
}

} // namespace wh::cli
