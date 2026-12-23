#include "tui_wiring_internal.hpp"
#include "harness/machine_monitor.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#else
#include <process.h>
#endif

namespace wh::cli {

using tui_wiring_detail::atomic_write_regular_file_bytes;
using tui_wiring_detail::canonical_ws_path;
using tui_wiring_detail::tui_workspace_meta_key;

namespace {

std::string tui_legacy_workspace_meta_key(const std::string& canon_ws) {
    return "__mako_meta__:" + wh::Sha256::hash_hex(canon_ws).substr(0, 16);
}

std::vector<wh::storage::TurnRecord> read_store_session_turns(const wh::storage::MakoStore& store,
                                                              const std::string& sid,
                                                              size_t max_turns = 500u) {
    std::vector<wh::storage::TurnRecord> turns;
    if (!store.is_open() || sid.empty()) return turns;
    int64_t next_off = 0;
    for (int page_i = 0; page_i < 64 && turns.size() < max_turns; ++page_i) {
        auto page = store.read_session_page(sid, next_off, 256 * 1024);
        if (page.turns.empty()) break;
        for (auto& tr : page.turns) {
            turns.push_back(std::move(tr));
            if (turns.size() >= max_turns) break;
        }
        if (!page.has_more || page.next_byte_offset <= next_off) break;
        next_off = page.next_byte_offset;
    }
    return turns;
}

inline uint64_t current_pid_u64() {
#ifdef _WIN32
    return static_cast<uint64_t>(::_getpid());
#else
    return static_cast<uint64_t>(::getpid());
#endif
}

} // namespace

namespace tui_wiring_detail {

std::string compact_snippet(const std::string& s, size_t max_len) {
    std::string clean;
    clean.reserve(std::min(s.size(), max_len + 4));
    for (char c : s) {
        if (c == '\n' || c == '\r' || c == '\t') clean.push_back(' ');
        else clean.push_back(c);
        if (clean.size() >= max_len) break;
    }
    if (s.size() > max_len) clean += "...";
    return clean;
}

std::string lower_copy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string canonical_ws_path(const std::string& dir) {
    if (dir.empty()) return {};
    std::error_code ec;
    auto p = std::filesystem::weakly_canonical(std::filesystem::path(dir), ec);
    if (ec || p.empty()) {
        p = std::filesystem::absolute(std::filesystem::path(dir), ec);
    }
    return p.empty() ? dir : p.string();
}

std::string tui_workspace_meta_key(const std::string& canon_ws) {
    return "__mako_meta__:ws:" + wh::Sha256::hash_hex(canon_ws).substr(0, 16);
}

bool atomic_write_regular_file_bytes(const std::filesystem::path& full,
                                     const std::string& data,
                                     std::string* err_out) {
    static std::atomic<uint64_t> tmp_seq{0};
#ifdef _WIN32
    std::error_code ec;
    auto st = std::filesystem::symlink_status(full, ec);
    if (!ec && std::filesystem::is_symlink(st)) {
        if (err_out) *err_out = "refusing to overwrite symlink: " + full.string();
        return false;
    }
    const std::filesystem::path parent = full.has_parent_path() ? full.parent_path() : std::filesystem::path(".");
    std::filesystem::create_directories(parent, ec);
    const std::string tmp_name = "." + full.filename().string() + ".mako.tmp." +
                                 std::to_string(static_cast<uint64_t>(::_getpid())) + "." +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    const std::filesystem::path tmp_path = parent / tmp_name;
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            if (err_out) *err_out = "cannot create temp file";
            return false;
        }
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::filesystem::remove(tmp_path, ec);
            if (err_out) *err_out = "write failed";
            return false;
        }
    }
    ec.clear();
    std::filesystem::rename(tmp_path, full, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(full, rm_ec);
        ec.clear();
        std::filesystem::rename(tmp_path, full, ec);
        if (ec) {
            std::filesystem::remove(tmp_path, rm_ec);
            if (err_out) *err_out = "atomic rename failed: " + ec.message();
            return false;
        }
    }
    return true;
#else
    struct stat st{};
    mode_t mode = 0644;
    if (::lstat(full.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            if (err_out) *err_out = "refusing to overwrite symlink: " + full.string();
            return false;
        }
        mode = static_cast<mode_t>(st.st_mode & 0777);
    }

    const std::filesystem::path parent = full.has_parent_path() ? full.parent_path() : std::filesystem::path(".");
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    const std::string tmp_name = "." + full.filename().string() + ".mako.tmp." +
                                 std::to_string(static_cast<uint64_t>(::getpid())) + "." +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    const std::filesystem::path tmp_path = parent / tmp_name;

    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) {
        if (err_out) *err_out = "cannot create temp file: " + std::string(std::strerror(errno));
        return false;
    }

    size_t written = 0;
    while (written < data.size()) {
        const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            const int saved = errno;
            ::close(fd);
            ::unlink(tmp_path.c_str());
            if (err_out) *err_out = "write failed: " + std::string(std::strerror(saved));
            return false;
        }
        written += static_cast<size_t>(n);
    }
    if (::fsync(fd) != 0) {
        const int saved = errno;
        ::close(fd);
        ::unlink(tmp_path.c_str());
        if (err_out) *err_out = "fsync failed: " + std::string(std::strerror(saved));
        return false;
    }
    if (::close(fd) != 0) {
        const int saved = errno;
        ::unlink(tmp_path.c_str());
        if (err_out) *err_out = "close failed: " + std::string(std::strerror(saved));
        return false;
    }
    if (::rename(tmp_path.c_str(), full.c_str()) != 0) {
        const int saved = errno;
        ::unlink(tmp_path.c_str());
        if (err_out) *err_out = "atomic rename failed: " + std::string(std::strerror(saved));
        return false;
    }
    return true;
#endif
}

} // namespace tui_wiring_detail

LiveTuiRuntime::Impl::Impl(wh::tui::TuiApp& app_in,
                           const CliOptions& opts_in,
                           const wh::HarnessConfig& cfg_in,
                           wh::ProfileManager& profile_mgr_in,
                           wh::DiscoveryResult& disc_in,
                           const std::vector<SpaceLaunchSpec>& launch_spaces_in)
    : app(app_in),
      opts(opts_in),
      cfg(cfg_in),
      profile_mgr(profile_mgr_in),
      disc(disc_in),
      launch_spaces(launch_spaces_in),
      trusted_hooks(wh::TrustedHookStore::default_store_path()),
      ttsr_engine(wh::supervisor::TtsrEngine::with_default_rules()) {
    current_exec_mode = cfg.execution_mode;
    if (opts.restricted_mode) current_exec_mode = wh::AgentExecutionMode::Plan;
    else if (opts.safe_mode)  current_exec_mode = wh::AgentExecutionMode::Manual;

    gamification.set_mode(wh::ecosystem::GamificationMode::Full);
    gamification.set_discipline(current_exec_mode == wh::AgentExecutionMode::Plan
                                    ? wh::ecosystem::AgentDiscipline::Arquiteto
                                    : wh::ecosystem::AgentDiscipline::Executor);

    store_session_id = "sess-" + std::to_string(steady_now_ms()) + "-" + std::to_string(current_pid_u64());

    // H4: Per-process 8-hex-char runtime nonce for Collie live item & ask IDs
    {
        uint64_t seed[3] = {
            static_cast<uint64_t>(steady_now_ms()),
            current_pid_u64(),
            reinterpret_cast<uintptr_t>(this)
        };
        collie_runtime_nonce_ = wh::Sha256::hash_hex(seed, sizeof(seed), 8);
        space_mgr.set_runtime_nonce(collie_runtime_nonce_);
    }

    shared_memory.open(cfg.workspace_dir);
    (void)trusted_hooks.load();

    init_daemon_and_security();
    init_mako_store_and_supervisor(cfg.workspace_dir);
    init_warpgrid_poller();
    init_spaces_and_panes();
    init_collie();
    init_ui_state();
    wire_callbacks();
}

LiveTuiRuntime::Impl::~Impl() {
    // RAII shutdown: cancel any in-flight worker + wake approval wait + join all threads!
    app_exiting_.store(true, std::memory_order_release);
    turn_cancel_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(turn_mu_);
        if (shared_turn_.approval_pending) {
            shared_turn_.pending_approval_decision = wh::ApprovalDecision::Deny;
            shared_turn_.approval_resolved = true;
            shared_turn_.approval_pending  = false;
        }
    }
    approval_cv_.notify_all();
    if (turn_worker_.joinable()) {
        turn_worker_.join();
    }
    wg_stop.store(true, std::memory_order_release);
    if (wg_thread.joinable()) {
        wg_thread.join();
    }
#ifndef _WIN32
    if (daemon_client.is_connected()) {
        (void)daemon_client.detach();
    }
#endif
    collie_server.stop();
    mako_store.close();
}

void LiveTuiRuntime::Impl::init_daemon_and_security() {
#ifndef _WIN32
    if (opts.attach_daemon || !opts.daemon_socket.empty()) {
        wh::daemon::WelcomeInfo welcome;
        std::string derr;
        const std::string sock = opts.daemon_socket.empty()
                                     ? wh::daemon::default_socket_path()
                                     : opts.daemon_socket;
        if (daemon_client.connect(sock, "mako-tui", 120, 36, &welcome, &derr, 2000)) {
            std::string msg = "[daemon] attached pid=" + std::to_string(welcome.daemon_pid) +
                              " sock=" + sock;
            app.state().status_flash = msg;
            app.state().terminal_logs.push_back(std::move(msg));
        } else {
            app.state().terminal_logs.push_back(
                "[daemon] offline (" + derr + ") — continuing in standalone mode");
        }
    }
#endif

    if (const std::string sec_badge = format_security_mode_badge(opts); !sec_badge.empty()) {
        app.state().status_flash = sec_badge;
        app.state().terminal_logs.push_back(sec_badge + " active");
    }

    if (!opts.warpgrid_ctrl_socket.empty()) {
        std::string ctrl_err;
        const bool ctrl_ok = wh::warpgrid::WarpGridControlClient::verify_unix_socket_security(
            opts.warpgrid_ctrl_socket, ctrl_err);
        app.state().terminal_logs.push_back(
            ctrl_ok ? ("[warpgrid-ctrl] verified 0600 socket: " + opts.warpgrid_ctrl_socket)
                    : ("[warpgrid-ctrl] socket check warning: " + ctrl_err));
    }
}

void LiveTuiRuntime::Impl::init_mako_store_and_supervisor(const std::string& ws_dir) {
    if (opts.demo_mode || ws_dir.empty()) return;
    std::string resolved = canonical_ws_path(ws_dir);
    if (resolved == mako_store_ws && mako_store.is_open()) return;

    std::error_code ec;
    std::filesystem::path mako_dir = std::filesystem::path(resolved) / ".mako";
    const bool ws_writable = (::access(resolved.c_str(), W_OK) == 0);
    if (ws_writable) {
        std::filesystem::create_directories(mako_dir, ec);
#ifndef _WIN32
        if (!ec) (void)::chmod(mako_dir.c_str(), 0700);
#endif
    }

    std::string db_path;
    if (!opts.db_path.empty()) {
        db_path = wh::expand_user_path(opts.db_path);
        std::filesystem::path db_parent = std::filesystem::path(db_path).parent_path();
        if (!db_parent.empty()) {
            std::filesystem::create_directories(db_parent, ec);
        }
    } else {
        if (!ws_writable || ec) return;
        db_path = (mako_dir / "mako.db").string();
    }

    std::string err;
    mako_store.close();
    if (mako_store.open(db_path, &err)) {
        (void)::chmod(db_path.c_str(), 0600);
        mako_store_ws = resolved;
        std::string prev_sid;
        auto meta_turns = read_store_session_turns(mako_store, tui_workspace_meta_key(resolved));
        for (auto it = meta_turns.rbegin(); it != meta_turns.rend(); ++it) {
            if (!it->content.empty() && it->content != store_session_id) {
                prev_sid = it->content;
                break;
            }
        }
        if (prev_sid.empty()) {
            auto leg_turns = read_store_session_turns(mako_store, tui_legacy_workspace_meta_key(resolved));
            for (auto it = leg_turns.rbegin(); it != leg_turns.rend(); ++it) {
                if (!it->content.empty() && it->content != store_session_id) {
                    prev_sid = it->content;
                    break;
                }
            }
        }
        if (prev_sid.empty()) {
            prev_sid = read_last_session_id(resolved);
        }
        if (!prev_sid.empty() && prev_sid != store_session_id) {
            previous_store_session_id = std::move(prev_sid);
        }
    }

    if (ws_writable) {
        shadow_recorder.set_jsonl_path((mako_dir / "shadow_decisions.jsonl").string());
    }
}

std::string LiveTuiRuntime::Impl::input_history_path_for(const std::string& ws_dir) const {
    if (ws_dir.empty()) return {};
    std::string resolved = canonical_ws_path(ws_dir);
    if (resolved.empty()) return {};
    return (std::filesystem::path(resolved) / ".mako" / "input_history.txt").string();
}

void LiveTuiRuntime::Impl::load_workspace_input_history(const std::string& ws_dir) {
    if (opts.demo_mode || ws_dir.empty()) return;
    const std::string path = input_history_path_for(ws_dir);
    if (!path.empty()) {
        (void)app.state().composer.load_history_file(path);
    }
}

void LiveTuiRuntime::Impl::save_workspace_input_history(const std::string& ws_dir) const {
    if (opts.demo_mode || ws_dir.empty()) return;
    std::string resolved = canonical_ws_path(ws_dir);
    if (resolved.empty() || ::access(resolved.c_str(), W_OK) != 0) return;
    const std::string path = input_history_path_for(resolved);
    if (!path.empty()) {
        (void)app.state().composer.save_history_file(path);
    }
}

wh::storage::CheckpointTracker* LiveTuiRuntime::Impl::get_shadow_tracker_locked(const std::string& ws_dir) {
    if (opts.demo_mode || ws_dir.empty() || shadow_unavailable.count(ws_dir)) {
        return nullptr;
    }
    auto it = shadow_trackers.find(ws_dir);
    if (it != shadow_trackers.end()) return it->second.get();
    if (::access(ws_dir.c_str(), W_OK) != 0) {
        shadow_unavailable.insert(ws_dir);
        return nullptr;
    }
    auto tracker = std::make_unique<wh::storage::CheckpointTracker>(ws_dir);
    std::string err;
    if (!tracker->init(&err)) {
        shadow_unavailable.insert(ws_dir);
        return nullptr;
    }
    auto* raw = tracker.get();
    shadow_trackers.emplace(ws_dir, std::move(tracker));
    return raw;
}

wh::storage::CheckpointTracker* LiveTuiRuntime::Impl::get_shadow_tracker(const std::string& ws_dir) {
    std::lock_guard<std::mutex> lk(ckpt_mu_);
    return get_shadow_tracker_locked(ws_dir);
}

wh::Checkpoint LiveTuiRuntime::Impl::create_workspace_checkpoint(wh::AgentEngine* eng,
                                                                 const std::string& label,
                                                                 std::string* msg_out) {
    if (!eng) return wh::Checkpoint{};
    const std::string& ws_dir = eng->config().workspace_dir;
    std::lock_guard<std::mutex> lk(ckpt_mu_);
    if (auto* tracker = get_shadow_tracker_locked(ws_dir)) {
        const std::string tag_hint = "ckpt-" + std::to_string(eng->ledger().checkpoints().size() + 1);
        auto sres = tracker->snapshot(label, tag_hint);
        if (sres.ok && !sres.commit_hash.empty()) {
            auto ck = eng->ledger().record_external_checkpoint(label, sres.commit_hash);
            ckpt_shadow_hashes[{ws_dir, ck.id}] = sres.commit_hash;
            if (msg_out) {
                const std::string short_h = sres.commit_hash.substr(0, std::min<size_t>(8, sres.commit_hash.size()));
                *msg_out = "[ckpt] #" + std::to_string(ck.id) + " " + ck.label +
                           " (shadow-git " + short_h + ", " + std::to_string(sres.file_count) + " files)";
            }
            return ck;
        }
    }
    auto ck = eng->create_checkpoint(label);
    if (msg_out) {
        *msg_out = (ck.id > 0)
                       ? ("[ckpt] #" + std::to_string(ck.id) + " " + ck.label)
                       : ("[ckpt] falha ao criar snapshot em " + ws_dir);
    }
    return ck;
}

bool LiveTuiRuntime::Impl::restore_workspace_checkpoint(wh::AgentEngine* eng,
                                                        uint32_t id,
                                                        std::string* msg_out) {
    if (!eng || id == 0) return false;
    const std::string& ws_dir = eng->config().workspace_dir;
    bool ok = false;
    std::string detail;
    std::lock_guard<std::mutex> lk(ckpt_mu_);
    std::string target_hash;
    auto hit = ckpt_shadow_hashes.find({ws_dir, id});
    if (hit != ckpt_shadow_hashes.end() && !hit->second.empty()) {
        target_hash = hit->second;
    } else {
        for (const auto& c : eng->ledger().checkpoints()) {
            if (c.id == id && !c.tree_sha.empty()) {
                target_hash = c.tree_sha;
                break;
            }
        }
    }
    if (!target_hash.empty()) {
        if (auto* tracker = get_shadow_tracker_locked(ws_dir)) {
            std::string rerr;
            auto rres = tracker->restore(target_hash, wh::storage::RestoreMode::FilesOnly, nullptr, &rerr);
            if (rres.ok) {
                ok = true;
                detail = " (shadow-git +" + std::to_string(rres.files_restored) +
                         "/-" + std::to_string(rres.files_removed) + " files)";
            } else if (!rerr.empty()) {
                detail = " (" + rerr + ")";
            }
        }
    }
    if (!ok) {
        if (eng->restore_checkpoint(id)) {
            ok = true;
            detail = " (git write-tree)";
        }
    }
    if (msg_out) {
        *msg_out = ok ? ("[ckpt] restaurado #" + std::to_string(id) + detail)
                      : ("[ckpt] falha ao restaurar #" + std::to_string(id) + detail);
    }
    return ok;
}

void LiveTuiRuntime::Impl::seed_file_watches(const std::string& ws_dir,
                                             const std::vector<wh::tui::ExplorerEntry>& entries) {
    if (!file_tracker.is_watching_enabled() || ws_dir.empty() || ws_dir == last_watched_workspace) {
        return;
    }
    last_watched_workspace = ws_dir;
    size_t added = 0;
    constexpr size_t kMaxInitialWatches = 32u;
    constexpr uintmax_t kMaxWatchFileBytes = 256u * 1024u;
    std::error_code ec;
    for (const auto& entry : entries) {
        if (added >= kMaxInitialWatches) break;
        if (entry.is_dir) continue;
        std::filesystem::path full = std::filesystem::path(ws_dir) / entry.path;
        if (!std::filesystem::is_regular_file(full, ec) || ec) continue;
        auto sz = std::filesystem::file_size(full, ec);
        if (ec || sz > kMaxWatchFileBytes) continue;
        std::string full_str = full.string();
        if (file_tracker.get_tracked(full_str).has_value()) continue;
        std::ifstream in(full_str, std::ios::binary);
        if (!in) continue;
        std::ostringstream ss;
        ss << in.rdbuf();
        if (file_tracker.record_read(full_str, ss.str(), 0)) {
            ++added;
        }
    }
}

std::string LiveTuiRuntime::Impl::read_last_session_id(const std::string& ws_dir) {
    if (ws_dir.empty()) return {};
    std::filesystem::path p = std::filesystem::path(ws_dir) / ".mako" / "last_session.txt";
#ifdef _WIN32
    std::error_code ec;
    auto st = std::filesystem::symlink_status(p, ec);
    if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) return {};
#else
    struct stat st{};
    if (::lstat(p.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) return {};
#endif
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    std::string line;
    if (!std::getline(in, line)) return {};
    return wh::trim_ws(line);
}

void LiveTuiRuntime::Impl::write_last_session_pointer(const std::string& ws_dir,
                                                      const std::string& sid,
                                                      const std::string& last_turn_id) {
    if (ws_dir.empty() || sid.empty()) return;
    std::filesystem::path dir = std::filesystem::path(ws_dir) / ".mako";
    std::filesystem::path dst = dir / "last_session.txt";
#ifdef _WIN32
    std::error_code ec;
    auto dst_st = std::filesystem::symlink_status(dir, ec);
    if (ec || std::filesystem::is_symlink(dst_st) || !std::filesystem::is_directory(dst_st)) return;
    (void)atomic_write_regular_file_bytes(dst, sid + "\n" + last_turn_id + "\n", nullptr);
#else
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return;
    if (::lstat(dst.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) return;
    std::filesystem::path tmp = dir / (".last_session.tmp." + std::to_string(::getpid()));
    ::unlink(tmp.c_str());
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return;
    std::string payload = sid + "\n" + last_turn_id + "\n";
    size_t off = 0;
    bool ok = true;
    while (off < payload.size()) {
        ssize_t n = ::write(fd, payload.data() + off, payload.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += static_cast<size_t>(n);
    }
    if (::close(fd) != 0) ok = false;
    if (!ok || ::rename(tmp.c_str(), dst.c_str()) != 0) {
        ::unlink(tmp.c_str());
    }
#endif
}

wh::AgentEngine* LiveTuiRuntime::Impl::active_engine() {
    std::string pid = space_mgr.active_pane_id();
    auto it = pane_engines.find(pid);
    if (it != pane_engines.end() && it->second) return it->second.get();
    if (!pane_engines.empty()) return pane_engines.begin()->second.get();
    return nullptr;
}

std::string LiveTuiRuntime::Impl::format_gamification_badge_now() {
    std::lock_guard<std::mutex> lk(state_meta_mu_);
    return gamification.format_statusbar(steady_now_ms());
}

void LiveTuiRuntime::Impl::append_chat_message(const std::string& pid,
                                               wh::Role role,
                                               const std::string& content,
                                               bool mirror_to_space) {
    wh::Message m;
    m.role = role;
    m.content = content;
    m.timestamp_ms = steady_now_ms();
    pane_ui_messages[pid].push_back(m);
    if (pid == space_mgr.active_pane_id()) {
        app.state().messages = pane_ui_messages[pid];
    }
    if (!mirror_to_space) return;
    if (role == wh::Role::User) {
        space_mgr.append_pane_event(pid, "user", content);
    } else if (role == wh::Role::Assistant) {
        space_mgr.append_pane_event(pid, "reply", content);
    } else {
        space_mgr.append_pane_event(pid, "notice", content);
    }
}

void LiveTuiRuntime::Impl::sync_engine_history_into_ui(const std::string& pid, wh::AgentEngine* eng) {
    if (!eng) return;
    const auto& hist = eng->history();
    size_t& synced = pane_synced_history_n[pid];
    auto& ui_msgs = pane_ui_messages[pid];
    if (hist.size() < synced) {
        // Compaction/handoff shrank history; keep existing UI stream and reset cursor
        synced = hist.size();
        return;
    }
    bool& had_opt = pane_has_optimistic_user[pid];
    for (size_t i = synced; i < hist.size(); ++i) {
        const auto& hm = hist[i];
        if (had_opt && hm.role == wh::Role::User) {
            had_opt = false;
            continue;
        }
        ui_msgs.push_back(hm);
    }
    synced = hist.size();
}

std::string LiveTuiRuntime::Impl::spawn_terminal_pane_for_space(const std::string& sid) {
    wh::Space sp;
    if (!space_mgr.get_space(sid, sp)) return "";
    int term_n = 1;
    for (const auto& p : sp.panes) {
        if (p.agent_kind == "terminal") ++term_n;
    }
    std::string pname = (term_n == 1) ? "Term" : ("Term-" + std::to_string(term_n));
    std::string pid = space_mgr.add_pane(sid, pname, "terminal", "shell", sp.branch);
    if (pid.empty()) return "";
    terminal_pane_cwd[pid] = sp.repo_path;
    wh::Message welcome;
    welcome.role = wh::Role::Assistant;
    welcome.content = "[Terminal Shell] Diretorio: " + sp.repo_path +
                      "\nNavegue com 'cd <pasta>' — o menu lateral (FILES e PROJETOS) acompanha o diretorio!"
                      "\nComandos shell (git, ls, mkdir, make...) — 0 tokens de LLM.";
    pane_ui_messages[pid].push_back(std::move(welcome));
    return pid;
}

void LiveTuiRuntime::Impl::refresh_project_candidates() {
    std::vector<wh::tui::ProjectCandidate> cands;
    cands.push_back({"Novo Terminal (navegar por cd)", wh::home_directory(), "terminal", ""});
    for (const auto& [name, path] : wh::scan_local_project_dirs()) {
        cands.push_back({name, path, "dir", ""});
    }
    if (agenfk_client.is_available()) {
        auto fk_projs = agenfk_client.list_projects();
        for (const auto& fp : fk_projs) {
            std::string p = fp.project_root.empty()
                                ? (wh::home_directory() + "/projects/" + fp.name)
                                : fp.project_root;
            cands.push_back({fp.name, p, "agenfk", fp.id});
        }
    }
    app.state().project_candidates = std::move(cands);
}

void LiveTuiRuntime::Impl::refresh_agenfk_board() {
    auto& st = app.state();
    st.agenfk_cards.clear();
    cached_agenfk_items.clear();
    if (!agenfk_client.is_available()) {
        st.agenfk_project_name = "(agenfk CLI nao encontrado no PATH)";
        st.agenfk_project_id.clear();
        return;
    }
    std::string ws = st.workspace_dir.empty() ? cfg.workspace_dir : st.workspace_dir;
    std::string err;
    std::string proj_id = agenfk_client.current_project(ws, &err);
    if (proj_id.empty()) {
        auto projs = agenfk_client.list_projects();
        std::string ws_name = space_display_name(ws);
        for (const auto& fp : projs) {
            if (fp.project_root == ws || fp.name == ws_name) {
                proj_id = fp.id;
                st.agenfk_project_name = fp.name;
                break;
            }
        }
        if (proj_id.empty()) {
            st.agenfk_project_id.clear();
            st.agenfk_project_name = ws_name + " (nao vinculado ao AgenFK — rode `agenfk init`)";
            return;
        }
    } else {
        st.agenfk_project_name = space_display_name(ws);
    }
    st.agenfk_project_id = proj_id;
    auto items = agenfk_client.list_items(proj_id, true, &err);
    if (items.empty()) {
        items = agenfk_client.list_items(proj_id, false, &err);
    }
    cached_agenfk_items = items;
    for (const auto& it : items) {
        st.agenfk_cards.push_back({it.id, it.short_id, it.type, it.title, it.status, it.branch_name});
    }
}

bool LiveTuiRuntime::Impl::restore_session_into_pane(const std::string& pid,
                                                     const std::string& raw_target,
                                                     bool is_startup,
                                                     std::string* out_note) {
    auto eit = pane_engines.find(pid);
    if (eit == pane_engines.end() || !eit->second) return false;
    wh::AgentEngine* eng = eit->second.get();
    if (!mako_store.is_open()) return false;

    const std::string canon_ws = canonical_ws_path(eng->config().workspace_dir);
    std::string target = wh::trim_ws(raw_target);
    const bool is_implicit_latest = (target.empty() || target == "last" || target == "latest");

    if (is_implicit_latest) {
        target.clear();
        // H9: Strictly workspace-scoped implicit resume lookup — NEVER fall back to
        // __mako_meta__:global or cross-workspace latest_handoff()!
        std::string cur_sid;
        {
            std::lock_guard<std::mutex> mlk(state_meta_mu_);
            cur_sid = store_session_id;
        }
        auto meta_turns = read_store_session_turns(mako_store, tui_workspace_meta_key(canon_ws));
        for (auto it = meta_turns.rbegin(); it != meta_turns.rend(); ++it) {
            if (!it->content.empty() && it->content != cur_sid) {
                target = it->content;
                break;
            }
        }
        if (target.empty()) {
            auto leg_turns = read_store_session_turns(mako_store, tui_legacy_workspace_meta_key(canon_ws));
            for (auto it = leg_turns.rbegin(); it != leg_turns.rend(); ++it) {
                if (!it->content.empty() && it->content != cur_sid) {
                    target = it->content;
                    break;
                }
            }
        }
        if (target.empty() && mako_store_ws == canon_ws) {
            std::lock_guard<std::mutex> mlk(state_meta_mu_);
            if (!previous_store_session_id.empty() && previous_store_session_id != store_session_id) {
                target = previous_store_session_id;
            }
        }
        if (target.empty()) {
            std::string disk_sid = read_last_session_id(canon_ws);
            if (!disk_sid.empty() && disk_sid != cur_sid) {
                target = std::move(disk_sid);
            }
        }
    }

    if (target.empty()) {
        return false;
    }

    std::vector<wh::storage::TurnRecord> turns = read_store_session_turns(mako_store, target, 500u);
    if (turns.empty() && !is_implicit_latest) {
        turns = mako_store.get_branch_path(target);
    }
    if (turns.empty()) {
        return false;
    }

    const std::string resumed_sid = turns.back().session_id;
    const std::string resumed_tip = turns.back().id;
    {
        std::lock_guard<std::mutex> mlk(state_meta_mu_);
        store_session_id   = resumed_sid;
        store_last_turn_id = resumed_tip;
    }

    auto& ui_msgs = pane_ui_messages[pid];
    ui_msgs.clear();
    std::vector<wh::Message> restored_llm_msgs;
    restored_llm_msgs.reserve(turns.size());
    for (const auto& tr : turns) {
        wh::Message m;
        if (tr.role == "user")           m.role = wh::Role::User;
        else if (tr.role == "tool")      m.role = wh::Role::Tool;
        else if (tr.role == "system")    m.role = wh::Role::System;
        else                             m.role = wh::Role::Assistant;
        m.content      = tr.content;
        m.token_count  = static_cast<uint32_t>(std::max<int64_t>(0, tr.token_count));
        m.timestamp_ms = tr.created_ms;
        if (tr.role == "user" || tr.role == "assistant") {
            restored_llm_msgs.push_back(m);
        }
        ui_msgs.push_back(std::move(m));
    }

    // H8: Restore prior User/Assistant turns into AgentEngine history_ so the LLM actually
    // receives the restored conversation on the very next turn!
    eng->restore_history(restored_llm_msgs);
    pane_synced_history_n[pid]    = eng->history().size();
    pane_has_optimistic_user[pid] = false;
    space_mgr.update_pane_cockpit(pid, eng->cockpit().snapshot());

    std::string note = "[resume] Sessao " + resumed_sid + " restaurada (" +
                       std::to_string(turns.size()) + " turns de .mako/mako.db)";
    append_chat_message(pid, wh::Role::Assistant, note, /*mirror_to_space=*/false);
    app.state().status_flash = note;
    app.state().terminal_logs.push_back(note);
    if (!is_startup) {
        sync_state();
    }
    if (out_note) *out_note = note;
    return true;
}

std::string LiveTuiRuntime::Impl::spawn_pane_for_space(const std::string& sid,
                                                       const std::string& label_override,
                                                       const std::string& explicit_profile) {
    wh::Space sp;
    if (!space_mgr.get_space(sid, sp)) return "";

    // H10: Apply identical CLI/config/profile precedence via resolve_cli_execution_target()
    // so --profile X --model Y, --endpoint, --config, and local model lock work in TUI too!
    CliOptions pane_opts = opts;
    if (!explicit_profile.empty()) {
        pane_opts.profile_arg      = explicit_profile;
        pane_opts.explicit_profile = true;
        if (explicit_profile != opts.profile_arg) {
            pane_opts.explicit_model    = false;
            pane_opts.model_name.clear();
            pane_opts.explicit_endpoint = false;
            pane_opts.endpoint.clear();
        }
    } else {
        const std::string space_prof = profile_mgr.bound_profile_for_space(sid);
        if (!space_prof.empty() && !opts.explicit_profile && !opts.explicit_endpoint && !opts.explicit_config) {
            pane_opts.profile_arg      = space_prof;
            pane_opts.explicit_profile = true;
        }
    }

    wh::HarnessConfig base_cfg = cfg;
    base_cfg.workspace_dir     = sp.repo_path;
    auto target = resolve_cli_execution_target(pane_opts, base_cfg, profile_mgr);

    wh::HarnessConfig pcfg = std::move(target.cfg);
    pcfg.workspace_dir     = sp.repo_path;
    pcfg.execution_mode    = current_exec_mode;

    std::shared_ptr<wh::LlmProvider> prov;
    wh::ProfileKind eff_kind = wh::ProfileKind::WarpGrid;
    if (opts.mock_mode) {
        prov     = nullptr;
        eff_kind = wh::ProfileKind::Mock;
    } else {
        prov = std::move(target.provider);
        if (target.used_profile) {
            if (const auto* rp = profile_mgr.get(target.profile_id)) {
                eff_kind = rp->kind;
            }
        } else if (pcfg.provider == "openai" || pcfg.provider == "openai-compat") {
            eff_kind = wh::ProfileKind::OpenAICompat;
        } else {
            eff_kind = wh::ProfileKind::WarpGrid;
        }
    }

    auto eng = std::make_unique<wh::AgentEngine>(pcfg, prov);
    eng->cockpit().update_machine_health(wh::sample_machine_health());
    eng->set_execution_mode(current_exec_mode);
    eng->set_max_tool_rounds(pcfg.max_tool_rounds);
    eng->hooks().set_trust_store(&trusted_hooks);
    if (pcfg.security_mode == wh::SecurityMode::SafeMode) {
        eng->hooks().set_block_all_repo_hooks(true);
    }
    eng->apply_model_token_budget(target.hard_ctx_override, target.eff_ctx_override);
    if (!target.profile_id.empty()) {
        eng->cockpit().set_profile_info(target.profile_id, target.profile_label);
    }
    if (!opts.trace_path.empty()) {
        eng->trace_exporter().enable(opts.trace_path);
    }
    if (!opts.mock_mode && is_local_warpgrid_endpoint(pcfg.endpoint, eff_kind)) {
        eng->poll_warpgrid_status(false);
    }
    auto gs = eng->ledger().capture_git_state();
    std::string branch = gs.is_git_repo ? gs.branch : sp.branch;
    std::string pname = label_override;
    if (pname.empty()) {
        switch (eff_kind) {
            case wh::ProfileKind::ClaudeCli:      pname = "Claude"; break;
            case wh::ProfileKind::CodexCli:       pname = "Codex";  break;
            case wh::ProfileKind::AgyCli:         pname = "Gemini"; break;
            case wh::ProfileKind::GoogleAIStudio: pname = "AIStudio"; break;
            case wh::ProfileKind::OpenRouter:     pname = "OpenRouter"; break;
            case wh::ProfileKind::DeepInfra:      pname = "DeepInfra"; break;
            default:                              pname = "Local";  break;
        }
        int dup = 0;
        for (const auto& existing : sp.panes) {
            if (existing.name == pname || existing.name.rfind(pname + "-", 0) == 0) ++dup;
        }
        if (dup > 0) pname += "-" + std::to_string(dup + 1);
    }
    std::string pid = space_mgr.add_pane(sid, pname, wh::profile_kind_name(eff_kind), eng->config().model_name, branch);
    if (pid.empty()) return "";
    if (target.used_profile && !target.profile_id.empty()) {
        profile_mgr.bind_pane(pid, target.profile_id);
    }
    pane_profile_kinds[pid] = eff_kind;
    space_mgr.update_pane_cockpit(pid, eng->cockpit().snapshot());

    wh::AgentEngine* eng_ptr = eng.get();
    pane_engines[pid] = std::move(eng);

    // H8: Honor `mako --resume [id]` on TUI startup (restore into BOTH engine history & UI messages).
    bool restored_from_cli_resume = false;
    if (!opts.demo_mode && opts.has_resume && !startup_resume_done_) {
        startup_resume_done_ = true;
        restored_from_cli_resume = restore_session_into_pane(pid, opts.resume_session_id, /*is_startup=*/true);
        if (!restored_from_cli_resume) {
            const std::string miss = "[resume] No previous session found for this workspace; starting fresh.";
            app.state().terminal_logs.push_back(miss);
            std::fprintf(stderr, "%s\n", miss.c_str());
        }
    }

    // P0 Group D: Auto-pickup latest N2 handoff on pane/session startup (keeps Zone 1 frozen prefix intact)
    if (!opts.demo_mode && !restored_from_cli_resume) {
        auto pk = eng_ptr->auto_pickup_latest_handoff(/*inject_into_history=*/true);
        if (pk.found) {
            pane_synced_history_n[pid] = eng_ptr->history().size();
            std::string fname = std::filesystem::path(pk.handoff_file).filename().string();
            if (fname.empty()) fname = pk.handoff_file;
            std::string note = "[pickup] Contexto restaurado do ultimo handoff: " + fname +
                               " (~" + std::to_string(pk.est_tokens) + " tok" +
                               (pk.drift_summary.empty() ? "" : (" · " + pk.drift_summary)) + ")";
            append_chat_message(pid, wh::Role::Assistant, note, /*mirror_to_space=*/false);
            app.state().terminal_logs.push_back(note);
            space_mgr.update_pane_cockpit(pid, eng_ptr->cockpit().snapshot());
        }
    }

    return pid;
}

void LiveTuiRuntime::Impl::init_spaces_and_panes() {
    for (size_t idx = 0; idx < launch_spaces.size(); ++idx) {
        const auto& ls = launch_spaces[idx];
        wh::GroundTruthLedger tmp_ledger;
        (void)tmp_ledger.open(ls.path, cfg.harness_dir);
        auto gs = tmp_ledger.capture_git_state();
        std::string branch = gs.is_git_repo ? gs.branch : "no-git";
        std::string sid = space_mgr.add_space(ls.name, ls.path, branch, ls.expanded);
        if (!ls.profile_id.empty()) {
            profile_mgr.bind_space(sid, ls.profile_id);
        }
        space_mgr.set_space_git_counts(sid,
                                       static_cast<int>(gs.modified_files.size()),
                                       static_cast<int>(gs.added_files.size()),
                                       branch);
        std::string pid = spawn_pane_for_space(sid, "", ls.profile_id);
        if (idx == 1 && !pid.empty()) {
            space_mgr.select_secondary_pane(pid);
        }
    }
}

void LiveTuiRuntime::Impl::apply_explorer_scan_collapsed_default(wh::tui::WorkbenchState& st,
                                                                 const std::string& ws_dir,
                                                                 std::vector<wh::tui::ExplorerEntry> scanned) {
    const bool ws_changed = (ws_dir != last_explorer_ws_);
    if (ws_changed) {
        last_explorer_ws_ = ws_dir;
        st.collapsed_dirs.clear();
        for (auto& e : scanned) {
            if (e.is_dir && e.path != "..") {
                std::string norm = wh::tui::normalize_dir_path(e.path);
                st.collapsed_dirs.insert(norm);
                e.expanded = false;
            }
        }
    } else {
        for (auto& e : scanned) {
            if (e.is_dir && e.path != "..") {
                std::string norm = wh::tui::normalize_dir_path(e.path);
                e.expanded = (st.collapsed_dirs.count(norm) == 0);
            }
        }
    }
    st.files = std::move(scanned);
}

void LiveTuiRuntime::Impl::refresh_agentcenter_on_demand() {
    if (!app.state().layout.agentcenter_open) return;
    wh::MachineHealth mh = wh::sample_machine_health();
    if (wh::AgentEngine* eng = active_engine()) {
        if (active_pane_uses_local_warpgrid()) {
            eng->poll_warpgrid_status(true);
        }
        eng->cockpit().update_machine_health(mh);
        app.state().cockpit = eng->cockpit().snapshot();
        space_mgr.update_pane_cockpit(space_mgr.active_pane_id(), app.state().cockpit);
    }
    wh::InsightOptions iopts;
    iopts.handoff_index = &handoff_idx;
    app.state().insights = wh::evaluate_insights(space_mgr.snapshot_spaces(), mh, iopts);
}

wh::GitState LiveTuiRuntime::Impl::sync_terminal_space_metadata(const std::string& pid, const std::string& cwd) {
    auto gs = wh::GroundTruthLedger::probe_git_state(cwd);
    std::string branch = gs.is_git_repo ? gs.branch : "no-git";
    std::string dir_name = (cwd == wh::home_directory()) ? "~" : space_display_name(cwd);
    wh::PaneSession ps;
    if (space_mgr.get_pane(pid, ps)) {
        wh::Space sp;
        if (space_mgr.get_space(ps.space_id, sp)) {
            bool has_llm_pane = false;
            for (const auto& p : sp.panes) {
                if (p.agent_kind != "terminal") { has_llm_pane = true; break; }
            }
            if (!has_llm_pane) {
                space_mgr.update_space_path(ps.space_id, cwd, dir_name, branch,
                                            static_cast<int>(gs.modified_files.size()),
                                            static_cast<int>(gs.added_files.size()));
            } else if (sp.repo_path == cwd) {
                space_mgr.set_space_git_counts(ps.space_id,
                                               static_cast<int>(gs.modified_files.size()),
                                               static_cast<int>(gs.added_files.size()),
                                               branch);
            }
        }
    }
    return gs;
}

void LiveTuiRuntime::Impl::sync_state() {
    auto& st = app.state();
    st.spaces             = build_space_views(space_mgr);
    st.active_pane_id     = space_mgr.active_pane_id();
    st.secondary_pane_id  = space_mgr.secondary_pane_id();
    st.default_profile_id = profile_mgr.default_profile_id();
    st.available_profiles = profile_mgr.list();
    // Always put active [Default] FIRST, then READY (✓) profiles, then unready profiles
    std::stable_sort(st.available_profiles.begin(), st.available_profiles.end(),
                     [&](const wh::AccountProfile& a, const wh::AccountProfile& b) {
                         const bool a_def = (!st.default_profile_id.empty() && a.id == st.default_profile_id);
                         const bool b_def = (!st.default_profile_id.empty() && b.id == st.default_profile_id);
                         if (a_def != b_def) return a_def;
                         if (a.detected_ready != b.detected_ready) return a.detected_ready;
                         return false;
                     });
    st.execution_mode     = static_cast<int>(current_exec_mode);
    st.gamification_badge = format_gamification_badge_now();

    auto term_it = terminal_pane_cwd.find(st.active_pane_id);
    if (term_it != terminal_pane_cwd.end()) {
        const std::string& cwd = term_it->second;
        auto gs = sync_terminal_space_metadata(st.active_pane_id, cwd);
        st.repo_name        = (cwd == wh::home_directory()) ? "~" : space_display_name(cwd);
        st.branch           = gs.is_git_repo ? gs.branch : "no-git";
        st.workspace_dir    = cwd;
        st.git_remote_label = detect_git_remote_label(cwd);
        apply_explorer_scan_collapsed_default(st, cwd, scan_workspace_explorer(cwd, gs));
        st.model_label      = "Terminal Shell ($)";
        st.smol_label.clear();
        st.messages         = pane_ui_messages[st.active_pane_id];
        st.pending_diffs.clear();
        st.cockpit.active_profile_label = "Shell Local";
        st.spaces           = build_space_views(space_mgr);
        return;
    }

    wh::AgentEngine* eng = active_engine();
    if (!eng) return;

    eng->cockpit().set_collie_status(
        collie_server.running() || collie_external_active,
        collie_server.is_phone_active(), collie_bound_desc);
    auto snap = eng->cockpit().snapshot();

    auto gs = eng->ledger().capture_git_state();
    const std::string ws_dir = eng->config().workspace_dir;
    const std::string branch = gs.is_git_repo ? gs.branch : "no-git";
    const std::string remote = detect_git_remote_label(ws_dir);
    wh::ProfileKind pk = wh::ProfileKind::WarpGrid;
    if (auto pit = pane_profile_kinds.find(st.active_pane_id); pit != pane_profile_kinds.end()) {
        pk = pit->second;
    }
    enrich_cockpit_snapshot(snap, ws_dir, branch, remote, eng->config().endpoint, pk);
    space_mgr.update_pane_cockpit(st.active_pane_id, snap);

    wh::PaneSession ps;
    if (space_mgr.get_pane(st.active_pane_id, ps)) {
        space_mgr.set_space_git_counts(ps.space_id,
                                       static_cast<int>(gs.modified_files.size()),
                                       static_cast<int>(gs.added_files.size()),
                                       branch);
        wh::Space sp;
        if (space_mgr.get_space(ps.space_id, sp)) {
            st.repo_name = sp.name;
        }
    } else {
        st.repo_name = space_display_name(ws_dir);
    }

    st.branch           = branch;
    st.workspace_dir    = ws_dir;
    st.git_remote_label = remote;
    st.model_label      = eng->config().model_name.empty() ? snap.model_name : eng->config().model_name;
    st.smol_label       = eng->config().smol_model.empty() ? "smol:auto" : eng->config().smol_model;
    apply_explorer_scan_collapsed_default(st, ws_dir, scan_workspace_explorer(ws_dir, gs));
    seed_file_watches(ws_dir, st.files);
    st.steps            = eng->ledger().plan_steps();
    st.checkpoints      = eng->ledger().checkpoints();
    sync_engine_history_into_ui(st.active_pane_id, eng);
    st.messages         = pane_ui_messages[st.active_pane_id];
    st.pending_diffs.clear();
    for (const auto& d : eng->pending_diffs()) {
        const bool has_pending_hunk = std::any_of(d.hunks.begin(), d.hunks.end(), [](const wh::DiffHunk& h) {
            return h.decision == wh::HunkDecision::Pending;
        });
        if (!d.applied || has_pending_hunk) {
            st.pending_diffs.push_back(d);
        }
    }
    st.cockpit          = build_live_cockpit(*eng, st.active_pane_id, ws_dir, branch, remote);
    st.spaces           = build_space_views(space_mgr);

    if (!st.secondary_pane_id.empty()) {
        auto sit = pane_engines.find(st.secondary_pane_id);
        wh::PaneSession sps;
        if (sit != pane_engines.end() && sit->second && space_mgr.get_pane(st.secondary_pane_id, sps)) {
            wh::Space ssp;
            std::string sp_name = space_mgr.get_space(sps.space_id, ssp) ? ssp.name : sps.space_id;
            st.secondary_pane_title = sp_name + " · " + sps.name;
            st.secondary_messages   = sit->second->history();
        }
    }
}

void LiveTuiRuntime::Impl::refresh_memory_view() {
    std::string ws = app.state().workspace_dir.empty() ? cfg.workspace_dir : app.state().workspace_dir;
    shared_memory.open(ws);
    auto st_mem = shared_memory.stats();
    app.state().memory_global_count  = st_mem.global_active;
    app.state().memory_project_count = st_mem.project_active;
    app.state().memory_items.clear();
    for (const auto& e : shared_memory.list_entries(false)) {
        app.state().memory_items.push_back({
            e.id,
            (e.scope == wh::MemoryScope::Global) ? "GLOBAL" : "PROJ",
            e.category, e.title, e.content, e.pinned, e.source_model
        });
    }
}

std::string LiveTuiRuntime::Impl::active_workspace_dir() const {
    const std::string& st_ws = app.state().workspace_dir;
    if (!st_ws.empty() && (st_ws != "." || cfg.workspace_dir.empty() || cfg.workspace_dir == ".")) {
        return st_ws;
    }
    return cfg.workspace_dir;
}

void LiveTuiRuntime::Impl::init_ui_state() {
    app.state().layout = cfg.layout;
    app.state().sync_from_layout();
    if (!cfg.workspace_dir.empty() &&
        (app.state().workspace_dir.empty() || app.state().workspace_dir == ".")) {
        app.state().workspace_dir = cfg.workspace_dir;
    }
    app.state().execution_mode = static_cast<int>(current_exec_mode);
    app.set_theme(cfg.theme);
    refresh_integrations();
    refresh_project_candidates();
    refresh_model_picker_items(false);
    refresh_memory_view();
    load_workspace_input_history(cfg.workspace_dir);
    if (wh::AgentEngine* eng = active_engine()) {
        eng->cockpit().update_machine_health(wh::sample_machine_health());
        eng->cockpit().set_collie_status(
            collie_server.running() || collie_external_active,
            collie_server.is_phone_active(), collie_bound_desc);
    }
    sync_state();
    app.state().focused_pane = 3; // Start directly in Composer so typing/Enter/arrows work immediately!
    {
        std::string ready_summary = disc.summary;
        if (const auto* def_p = profile_mgr.get(profile_mgr.default_profile_id());
            def_p != nullptr && def_p->detected_ready) {
            ready_summary = def_p->label + " · " + def_p->model + " (" + def_p->status_hint + ")";
        }
        app.state().terminal_logs.push_back(
            "[mako] Pronto · " + ready_summary + " · F6/Alt+M Modelo · F4 Contas · Shift+Tab Modo · Ctrl+Q Sair");
    }
    const bool default_ready = [&]() {
        if (const auto* dp = profile_mgr.get(profile_mgr.default_profile_id())) {
            return dp->detected_ready;
        }
        return false;
    }();
    if (!default_ready && disc.ready_count == 0 && opts.endpoint.empty() && !opts.mock_mode) {
        app.state().setup_modal_visible = true;
    }
}

bool LiveTuiRuntime::Impl::handle_steps_command(const std::string& active_pid, const std::string& trimmed,
                                                const std::string& rest, wh::AgentEngine* eng) {
    append_chat_message(active_pid, wh::Role::User, trimmed);
    auto steps = eng->ledger().plan_steps();
    if (rest.empty()) {
        app.state().sidebar_subtab = 1;
        if (steps.empty()) {
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "[steps] Nenhum passo registrado.\n"
                "Uso: /step <titulo> | /step done <N> | /step start <N> | /step toggle <N> | /step clear");
        } else {
            std::ostringstream oss;
            oss << "Passos (" << steps.size() << "):";
            for (size_t i = 0; i < steps.size(); ++i) {
                const char* mk = "[ ]";
                if (steps[i].status == wh::StepStatus::Done) mk = "[x]";
                else if (steps[i].status == wh::StepStatus::InProgress) mk = "[>]";
                else if (steps[i].status == wh::StepStatus::Failed) mk = "[!]";
                else if (steps[i].status == wh::StepStatus::Skipped) mk = "[-]";
                oss << "\n  " << (i + 1) << ". " << mk << " " << steps[i].title;
            }
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
        }
        return true;
    }
    std::string sub_cmd, sub_arg;
    {
        size_t sp = rest.find_first_of(" \t");
        if (sp == std::string::npos) {
            sub_cmd = rest;
        } else {
            sub_cmd = rest.substr(0, sp);
            sub_arg = rest.substr(sp);
            size_t a = sub_arg.find_first_not_of(" \t");
            sub_arg = (a == std::string::npos) ? "" : sub_arg.substr(a);
        }
    }
    std::string sub_lc = sub_cmd;
    for (char& c : sub_lc) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    if (sub_lc == "clear" || sub_lc == "limpar") {
        steps.clear();
        eng->ledger().set_plan_steps(steps);
        app.state().selected_step_idx = 0;
        app.state().steps_scroll = 0;
        sync_state();
        append_chat_message(active_pid, wh::Role::Assistant, "[steps] Checklist limpo.");
        return true;
    }
    auto update_idx = [&](const std::string& num_s, wh::StepStatus new_st, bool toggle_mode) -> bool {
        int idx = -1;
        try { idx = std::stoi(num_s) - 1; } catch (...) { idx = -1; }
        if (idx < 0 || idx >= static_cast<int>(steps.size())) return false;
        auto& s = steps[static_cast<size_t>(idx)];
        if (toggle_mode) {
            if (s.status == wh::StepStatus::Pending) s.status = wh::StepStatus::InProgress;
            else if (s.status == wh::StepStatus::InProgress) s.status = wh::StepStatus::Done;
            else s.status = wh::StepStatus::Pending;
        } else {
            s.status = new_st;
        }
        eng->ledger().set_plan_steps(steps);
        app.state().sidebar_subtab = 1;
        sync_state();
        append_chat_message(active_pid, wh::Role::Assistant,
                            "[steps] #" + std::to_string(idx + 1) + " atualizado: " + s.title);
        return true;
    };
    if (sub_lc == "done" || sub_lc == "ok") {
        if (!update_idx(sub_arg, wh::StepStatus::Done, false)) {
            append_chat_message(active_pid, wh::Role::Assistant, "[steps] Indice invalido. Use /step done <1..N>.");
        }
        return true;
    }
    if (sub_lc == "start" || sub_lc == "run") {
        if (!update_idx(sub_arg, wh::StepStatus::InProgress, false)) {
            append_chat_message(active_pid, wh::Role::Assistant, "[steps] Indice invalido. Use /step start <1..N>.");
        }
        return true;
    }
    if (sub_lc == "fail") {
        if (!update_idx(sub_arg, wh::StepStatus::Failed, false)) {
            append_chat_message(active_pid, wh::Role::Assistant, "[steps] Indice invalido. Use /step fail <1..N>.");
        }
        return true;
    }
    if (sub_lc == "toggle") {
        if (!update_idx(sub_arg, wh::StepStatus::Pending, true)) {
            append_chat_message(active_pid, wh::Role::Assistant, "[steps] Indice invalido. Use /step toggle <1..N>.");
        }
        return true;
    }
    std::string title = (sub_lc == "add" && !sub_arg.empty()) ? sub_arg : rest;
    wh::PlanStep ps;
    ps.id     = "s" + std::to_string(steps.size() + 1);
    ps.title  = title;
    ps.status = wh::StepStatus::Pending;
    steps.push_back(std::move(ps));
    eng->ledger().set_plan_steps(steps);
    app.state().sidebar_subtab = 1;
    sync_state();
    append_chat_message(active_pid, wh::Role::Assistant,
                        "[steps] Adicionado #" + std::to_string(steps.size()) + ": " + title);
    return true;
}

void LiveTuiRuntime::Impl::wire_checkpoint_and_step_callbacks() {
    app.on_create_checkpoint = [this](const std::string& label) {
        wh::AgentEngine* eng = active_engine();
        if (!eng) return;
        std::string msg;
        auto ck = create_workspace_checkpoint(eng, label.empty() ? "manual" : label, &msg);
        app.state().status_flash = msg;
        app.state().terminal_logs.push_back(msg);
        if (ck.id > 0) {
            app.state().selected_ckpt_idx = 1; // highlight newest checkpoint
            app.state().ckpt_scroll = 0;
        }
        sync_state();
    };
    app.on_restore_checkpoint = [this](uint32_t id) {
        wh::AgentEngine* eng = active_engine();
        if (!eng) return;
        std::string msg;
        (void)restore_workspace_checkpoint(eng, id, &msg);
        app.state().status_flash = msg;
        app.state().terminal_logs.push_back(msg);
        sync_state();
    };
    app.on_toggle_step = [this](int step_idx) {
        wh::AgentEngine* eng = active_engine();
        if (!eng) return;
        auto steps = eng->ledger().plan_steps();
        if (step_idx < 0 || step_idx >= static_cast<int>(steps.size())) return;
        auto& s = steps[static_cast<size_t>(step_idx)];
        const char* next_lbl = "pendente";
        if (s.status == wh::StepStatus::Pending)         { s.status = wh::StepStatus::InProgress; next_lbl = "em andamento"; }
        else if (s.status == wh::StepStatus::InProgress) { s.status = wh::StepStatus::Done;       next_lbl = "concluido"; }
        else                                             { s.status = wh::StepStatus::Pending;    next_lbl = "pendente"; }
        eng->ledger().set_plan_steps(steps);
        app.state().status_flash = "[step] " + s.title + " -> " + next_lbl;
        sync_state();
    };
    app.on_clear_steps = [this]() {
        wh::AgentEngine* eng = active_engine();
        if (!eng) return;
        eng->ledger().set_plan_steps({});
        app.state().selected_step_idx = 0;
        app.state().steps_scroll = 0;
        app.state().status_flash = "[steps] Checklist limpo";
        sync_state();
    };
}

} // namespace wh::cli
