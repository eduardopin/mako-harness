#include "daemon/mako_daemon.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace wh::daemon {

namespace {

int64_t now_epoch_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

int64_t now_mono_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string parent_dir_of(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return ".";
    if (slash == 0) return "/";
    return path.substr(0, slash);
}

bool mkdir_p_ancestors(const std::string& dir, mode_t mode) {
    if (dir.empty() || dir == "/" || dir == ".") return true;
    struct stat st{};
    if (::stat(dir.c_str(), &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    const std::string parent = parent_dir_of(dir);
    if (parent != dir && !mkdir_p_ancestors(parent, mode)) return false;
    if (::mkdir(dir.c_str(), mode) != 0 && errno != EEXIST) return false;
    return true;
}

} // namespace

bool ensure_private_socket_dir(const std::string& raw_dir, std::string& err) {
    err.clear();
    if (raw_dir.empty()) {
        err = "socket dir path is empty";
        return false;
    }

    std::string dir = raw_dir;
    while (dir.size() > 1 && dir.back() == '/') {
        dir.pop_back();
    }

    if (dir == "/" || dir == "/tmp") {
        err = "refusing shared directory as private socket dir: " + dir;
        return false;
    }

    struct stat lst{};
    if (::lstat(dir.c_str(), &lst) == 0) {
        if (S_ISLNK(lst.st_mode)) {
            err = "socket dir is a symlink (refusing to follow): " + dir;
            return false;
        }
        if (!S_ISDIR(lst.st_mode)) {
            err = "socket dir exists and is not a directory: " + dir;
            return false;
        }
    } else if (errno == ENOENT) {
        const std::string parent = parent_dir_of(dir);
        if (parent != dir && !mkdir_p_ancestors(parent, 0700)) {
            err = "failed to create parent dir for '" + dir + "': " + std::strerror(errno);
            return false;
        }
        if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
            err = "failed to create socket dir '" + dir + "': " + std::strerror(errno);
            return false;
        }
        if (::lstat(dir.c_str(), &lst) != 0) {
            err = "lstat failed on socket dir '" + dir + "': " + std::strerror(errno);
            return false;
        }
        if (S_ISLNK(lst.st_mode) || !S_ISDIR(lst.st_mode)) {
            err = "socket dir is a symlink or not a directory: " + dir;
            return false;
        }
    } else {
        err = "lstat failed on socket dir '" + dir + "': " + std::strerror(errno);
        return false;
    }

    int dirfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dirfd < 0) {
        if (errno == ELOOP || errno == ENOTDIR) {
            err = "socket dir is a symlink or not a directory: " + dir;
        } else {
            err = "failed to open socket dir '" + dir + "': " + std::strerror(errno);
        }
        return false;
    }

    struct stat st{};
    if (::fstat(dirfd, &st) != 0) {
        err = "fstat failed on socket dir '" + dir + "': " + std::strerror(errno);
        ::close(dirfd);
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        err = "socket dir fd is not a directory: " + dir;
        ::close(dirfd);
        return false;
    }
    const uid_t my_uid = ::geteuid();
    if (st.st_uid != my_uid) {
        err = "socket dir '" + dir + "' is owned by uid " + std::to_string(st.st_uid) +
              ", expected " + std::to_string(my_uid);
        ::close(dirfd);
        return false;
    }
    if ((st.st_mode & 07777) != 0700) {
        if (::fchmod(dirfd, 0700) != 0) {
            err = "fchmod 0700 failed on socket dir '" + dir + "': " + std::strerror(errno);
            ::close(dirfd);
            return false;
        }
    }
    ::close(dirfd);
    return true;
}

MakoDaemon::MakoDaemon(DaemonConfig cfg)
    : cfg_(std::move(cfg)) {
    sock_path_ = cfg_.socket_path.empty() ? default_socket_path() : cfg_.socket_path;
}

MakoDaemon::~MakoDaemon() {
    stop();
}

bool MakoDaemon::ensure_parent_dir(const std::string& path, std::string* out_err) {
    const std::string dir = parent_dir_of(path);
    std::string err;
    if (!ensure_private_socket_dir(dir, err)) {
        if (out_err) *out_err = std::move(err);
        return false;
    }
    return true;
}

bool MakoDaemon::acquire_socket_lock(const std::string& path, std::string* out_err) {
    lock_path_ = path + ".lock";
    int fd = ::open(lock_path_.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (out_err) {
            *out_err = "failed to open socket lock '" + lock_path_ + "': " + std::strerror(errno);
        }
        return false;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid()) {
        if (out_err) {
            *out_err = "socket lock '" + lock_path_ + "' failed ownership/type verification";
        }
        ::close(fd);
        return false;
    }

    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int err = errno;
        ::close(fd);
        if (err == EWOULDBLOCK || err == EAGAIN) {
            if (out_err) {
                *out_err = "another mako-daemon instance already holds lock: " + lock_path_;
            }
        } else if (out_err) {
            *out_err = "flock failed on '" + lock_path_ + "': " + std::strerror(err);
        }
        return false;
    }

    if ((st.st_mode & 07777) != 0600) {
        (void)::fchmod(fd, 0600);
    }

    lock_fd_   = fd;
    lock_held_ = true;
    return true;
}

bool MakoDaemon::cleanup_stale_socket(const std::string& path, std::string* out_err) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) {
        if (errno == ENOENT) return true;
        if (out_err) *out_err = "lstat failed on '" + path + "': " + std::strerror(errno);
        return false;
    }
    if (!S_ISSOCK(st.st_mode)) {
        if (out_err) *out_err = "socket path exists and is not a UNIX socket: " + path;
        return false;
    }

    int probe = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (probe >= 0) {
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        int rc = ::connect(probe, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
        const int err = errno;
        ::close(probe);
        if (rc == 0 || err == EINPROGRESS) {
            if (out_err) *out_err = "another mako-daemon is already listening on: " + path;
            return false;
        }
    }

    if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
        if (out_err) *out_err = "failed to remove stale socket '" + path + "': " + std::strerror(errno);
        return false;
    }
    return true;
}

bool MakoDaemon::epoll_add(int fd, uint32_t events) {
    struct epoll_event ev{};
    ev.events  = events;
    ev.data.fd = fd;
    return ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) == 0;
}

bool MakoDaemon::epoll_mod(int fd, uint32_t events) {
    struct epoll_event ev{};
    ev.events  = events;
    ev.data.fd = fd;
    return ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ev) == 0;
}

void MakoDaemon::epoll_del(int fd) {
    if (epoll_fd_ >= 0 && fd >= 0) {
        (void)::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
    }
}

bool MakoDaemon::start(std::string* out_err) {
    if (started_) return true;

    struct sockaddr_un addr{};
    if (sock_path_.empty() || sock_path_.size() >= sizeof(addr.sun_path)) {
        if (out_err) *out_err = "invalid or overly long AF_UNIX socket path: " + sock_path_;
        return false;
    }

    if (!ensure_parent_dir(sock_path_, out_err)) return false;
    if (!acquire_socket_lock(sock_path_, out_err)) return false;
    if (!cleanup_stale_socket(sock_path_, out_err)) {
        stop();
        return false;
    }

    if (cfg_.enable_store) {
        db_path_ = cfg_.db_path.empty() ? (parent_dir_of(sock_path_) + "/mako.db") : cfg_.db_path;
        if (db_path_ != ":memory:") {
            // Codex H10 addendum: Validate DB parent directory (O_NOFOLLOW + fchmod 0700 + UID ownership)
            // and reject symlink/non-regular DB file or -wal/-shm sidecars before opening SQLite.
            std::string dir_err;
            if (!ensure_private_socket_dir(parent_dir_of(db_path_), dir_err)) {
                if (out_err) {
                    *out_err = "invalid SQLite DB parent dir for '" + db_path_ + "': " + dir_err;
                }
                stop();
                return false;
            }
            const std::string check_paths[] = {db_path_, db_path_ + "-wal", db_path_ + "-shm"};
            for (const auto& cp : check_paths) {
                struct stat db_st{};
                if (::lstat(cp.c_str(), &db_st) == 0) {
                    if (S_ISLNK(db_st.st_mode) || !S_ISREG(db_st.st_mode)) {
                        if (out_err) {
                            *out_err = "refusing symlink or non-regular SQLite path: " + cp;
                        }
                        stop();
                        return false;
                    }
                }
            }
        }
        std::string db_err;
        if (!store_.open(db_path_, &db_err)) {
            if (out_err) *out_err = "failed to open SQLite store '" + db_path_ + "': " + db_err;
            stop();
            return false;
        }
    }

    // Never die on client SIGKILL / broken pipe
    ::signal(SIGPIPE, SIG_IGN);

    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) {
        if (out_err) *out_err = std::string("epoll_create1 failed: ") + std::strerror(errno);
        stop();
        return false;
    }

    wakeup_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeup_fd_ < 0 || !epoll_add(wakeup_fd_, EPOLLIN)) {
        if (out_err) *out_err = std::string("eventfd setup failed: ") + std::strerror(errno);
        stop();
        return false;
    }

    if (cfg_.handle_signals) {
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGCHLD);
        sigaddset(&mask, SIGTERM);
        sigaddset(&mask, SIGINT);
        if (::pthread_sigmask(SIG_BLOCK, &mask, &old_sigmask_) == 0) {
            sigmask_saved_ = true;
            signal_fd_ = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
            if (signal_fd_ < 0 || !epoll_add(signal_fd_, EPOLLIN)) {
                if (out_err) *out_err = std::string("signalfd setup failed: ") + std::strerror(errno);
                stop();
                return false;
            }
        }
    }

    listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
        if (out_err) *out_err = std::string("socket(AF_UNIX) failed: ") + std::strerror(errno);
        stop();
        return false;
    }

    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock_path_.c_str(), sizeof(addr.sun_path) - 1);

    const mode_t old_umask = ::umask(0177);
    const int bind_rc = ::bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    const int bind_err = errno;
    ::umask(old_umask);

    if (bind_rc != 0) {
        if (out_err) *out_err = "bind('" + sock_path_ + "') failed: " + std::strerror(bind_err);
        stop();
        return false;
    }
    socket_bound_ = true;

    struct stat sock_st{};
    if (::lstat(sock_path_.c_str(), &sock_st) != 0 || !S_ISSOCK(sock_st.st_mode)) {
        if (out_err) *out_err = "bound path is not a UNIX socket: " + sock_path_;
        stop();
        return false;
    }
    if ((sock_st.st_mode & 0777) != 0600) {
        if (::chmod(sock_path_.c_str(), 0600) != 0) {
            if (out_err) *out_err = std::string("chmod 0600 on socket failed: ") + std::strerror(errno);
            stop();
            return false;
        }
    }

    if (::listen(listen_fd_, 64) != 0) {
        if (out_err) *out_err = std::string("listen failed: ") + std::strerror(errno);
        stop();
        return false;
    }

    if (!epoll_add(listen_fd_, EPOLLIN)) {
        if (out_err) *out_err = std::string("epoll_add(listen_fd) failed: ") + std::strerror(errno);
        stop();
        return false;
    }

    start_epoch_ms_ = now_epoch_ms();
    start_mono_ms_  = now_mono_ms();
    next_rss_ms_ = 0;
    stop_requested_.store(false, std::memory_order_release);
    started_ = true;
    return true;
}

int MakoDaemon::run() {
    if (!started_) return -1;

    constexpr int kMaxEvents = 64;
    struct epoll_event events[kMaxEvents];

    while (!stop_requested_.load(std::memory_order_acquire)) {
        // Sleep indefinitely in kernel until an fd or signal wakes us -> 0.0% idle CPU.
        int n = ::epoll_wait(epoll_fd_, events, kMaxEvents, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }

        for (int i = 0; i < n; ++i) {
            const int fd = events[i].data.fd;
            const uint32_t ev = events[i].events;

            if (fd == wakeup_fd_) {
                handle_wakeup();
            } else if (fd == signal_fd_) {
                handle_signals();
            } else if (fd == listen_fd_) {
                accept_clients();
            } else if (clients_.find(fd) != clients_.end()) {
                handle_client_event(fd, ev);
            } else if (pty_.find_by_fd(fd) != nullptr) {
                handle_pty_event(fd, ev);
            }
        }
    }

    // Best-effort flush of any pending ack frames (e.g. shutdown ok) before closing
    for (auto& [fd, c] : clients_) {
        if (c.out_off < c.out_buf.size()) {
            (void)flush_client_out(c);
        }
    }

    stop();
    return 0;
}

void MakoDaemon::request_stop() {
    stop_requested_.store(true, std::memory_order_release);
    if (wakeup_fd_ >= 0) {
        uint64_t one = 1;
        ssize_t ignored = ::write(wakeup_fd_, &one, sizeof(one));
        (void)ignored;
    }
}

void MakoDaemon::stop() {
    for (auto& [fd, c] : clients_) {
        epoll_del(fd);
        ::close(fd);
    }
    clients_.clear();

    if (store_.is_open()) {
        for (const auto& [pane_id, _] : pane_to_space_) {
            persist_pane_vt_snapshot(pane_id);
        }
    }

    for (int pty_fd : pty_.all_master_fds()) {
        epoll_del(pty_fd);
    }
    pty_.close_all();
    store_.close();
    space_last_turn_.clear();
    pane_to_space_.clear();

    if (listen_fd_ >= 0) {
        epoll_del(listen_fd_);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (signal_fd_ >= 0) {
        epoll_del(signal_fd_);
        ::close(signal_fd_);
        signal_fd_ = -1;
    }
    if (wakeup_fd_ >= 0) {
        epoll_del(wakeup_fd_);
        ::close(wakeup_fd_);
        wakeup_fd_ = -1;
    }
    if (epoll_fd_ >= 0) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
    }
    if (socket_bound_) {
        (void)::unlink(sock_path_.c_str());
        socket_bound_ = false;
    }
    if (lock_fd_ >= 0) {
        if (lock_held_ && !lock_path_.empty()) {
            (void)::unlink(lock_path_.c_str());
        }
        ::close(lock_fd_);
        lock_fd_   = -1;
        lock_held_ = false;
    }
    if (sigmask_saved_) {
        (void)::pthread_sigmask(SIG_SETMASK, &old_sigmask_, nullptr);
        sigmask_saved_ = false;
    }
    started_ = false;
}

void MakoDaemon::accept_clients() {
    const uid_t my_uid = ::geteuid();
    while (true) {
        int cfd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break; // EAGAIN / EWOULDBLOCK
        }

        // Strict SO_PEERCRED UID verification
        struct ucred cred{};
        socklen_t len = sizeof(cred);
        if (::getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 ||
            !verify_peer_uid(cred.uid, my_uid)) {
            ::close(cfd);
            continue;
        }

        if (!epoll_add(cfd, EPOLLIN)) {
            ::close(cfd);
            continue;
        }

        ClientConn conn;
        conn.fd       = cfd;
        conn.peer_pid = cred.pid;
        conn.peer_uid = cred.uid;
        clients_.emplace(cfd, std::move(conn));
    }
}

void MakoDaemon::handle_wakeup() {
    uint64_t val = 0;
    while (::read(wakeup_fd_, &val, sizeof(val)) > 0) {}
}

void MakoDaemon::handle_signals() {
    struct signalfd_siginfo info{};
    bool saw_sigchld = false;
    while (true) {
        ssize_t n = ::read(signal_fd_, &info, sizeof(info));
        if (n != static_cast<ssize_t>(sizeof(info))) break;
        if (info.ssi_signo == SIGCHLD) {
            saw_sigchld = true;
        } else if (info.ssi_signo == SIGTERM || info.ssi_signo == SIGINT) {
            stop_requested_.store(true, std::memory_order_release);
        }
    }
    if (saw_sigchld) {
        reap_and_broadcast_exits();
    }
}

void MakoDaemon::handle_client_event(int fd, uint32_t events) {
    auto it = clients_.find(fd);
    if (it == clients_.end()) return;

    if (events & EPOLLOUT) {
        if (!flush_client_out(it->second)) {
            disconnect_client(fd);
            return;
        }
        // flush_client_out may have requested close_after_flush
        if (clients_.find(fd) == clients_.end()) return;
    }

    if (events & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
        char buf[8192];
        std::vector<std::string> lines;
        bool disconnect = false;

        while (true) {
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n > 0) {
                auto st = it->second.framer.feed(buf, static_cast<size_t>(n), lines);
                if (st == LineFramer::Status::FrameTooLarge) {
                    (void)queue_client_frame(
                        it->second,
                        encode_frame(make_error(0, "frame_too_large", "NDJSON frame exceeded 4 MiB limit")));
                    disconnect = true;
                    break;
                }
                continue;
            }
            if (n == 0) {
                disconnect = true;
                break;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            disconnect = true;
            break;
        }

        for (const auto& line : lines) {
            auto cur = clients_.find(fd);
            if (cur == clients_.end()) return;
            wh::Json msg;
            if (!decode_frame(line, msg)) {
                (void)queue_client_frame(
                    cur->second,
                    encode_frame(make_error(0, "bad_json", "Malformed JSON frame or missing type")));
                continue;
            }
            handle_client_message(cur->second, msg);
        }

        if (disconnect) {
            // Client disconnect NEVER touches SpaceManager or PtyManager!
            disconnect_client(fd);
            return;
        }
    }

    auto check = clients_.find(fd);
    if (check != clients_.end() && check->second.close_after_flush &&
        check->second.out_off >= check->second.out_buf.size()) {
        disconnect_client(fd);
    }
}

bool MakoDaemon::drain_pty_output(int fd, bool drain_to_eof) {
    constexpr size_t kChunkBytes     = 65536u;
    constexpr size_t kNormalDrainCap = 4u * 1024u * 1024u; // 4 MiB per epoll turn

    size_t total_drained = 0;
    bool saw_eof = false;

    while (true) {
        std::string pane_id;
        uint64_t seq = 0;
        std::string chunk;
        bool eof = false;
        ssize_t n = pty_.read_output(fd, pane_id, seq, chunk, eof, kChunkBytes);
        if (n < 0) {
            return true;
        }
        if (n > 0 && !chunk.empty()) {
            broadcast_to_clients(make_pane_output(pane_id, seq, chunk));
            if (pty_.has_pending_write(fd)) {
                (void)epoll_mod(fd, EPOLLIN | EPOLLOUT);
            }
            total_drained += static_cast<size_t>(n);
        }
        if (eof) {
            saw_eof = true;
            break;
        }
        if (n == 0) {
            // Reached EAGAIN/EWOULDBLOCK; no more buffered bytes currently available
            break;
        }
        if (!drain_to_eof && total_drained >= kNormalDrainCap) {
            break;
        }
    }
    return saw_eof;
}

void MakoDaemon::handle_pty_event(int fd, uint32_t events) {
    if (events & EPOLLOUT) {
        bool still_pending = false;
        if (!pty_.flush_writes(fd, still_pending)) {
            (void)drain_pty_output(fd, true);
            epoll_del(fd);
            pty_.detach_master_fd(fd);
            reap_and_broadcast_exits();
            return;
        }
        if (!still_pending) {
            (void)epoll_mod(fd, EPOLLIN);
        }
    }

    if (events & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
        const bool want_full_drain = (events & (EPOLLHUP | EPOLLERR)) != 0;
        const bool eof = drain_pty_output(fd, want_full_drain);
        if (eof) {
            epoll_del(fd);
            pty_.detach_master_fd(fd);
            reap_and_broadcast_exits();
        }
    }
}

void MakoDaemon::handle_client_message(ClientConn& c, const wh::Json& msg) {
    const std::string type = msg.get("type").as_str();
    const uint64_t req_id  = msg.has("id") ? static_cast<uint64_t>(msg.get("id").as_int(0)) : 0;

    if (type == "hello") {
        const int v = static_cast<int>(msg.get("v").as_int(0));
        if (v != kIpcProtocolVersion) {
            (void)queue_client_frame(
                c, encode_frame(make_error(req_id, "unsupported_version",
                                           "Unsupported protocol version")));
            c.close_after_flush = true;
            return;
        }
        c.client_id      = msg.get("client_id").as_str("anon");
        c.cols           = static_cast<uint16_t>(std::clamp<int64_t>(msg.get("cols").as_int(80), 1, 1000));
        c.rows           = static_cast<uint16_t>(std::clamp<int64_t>(msg.get("rows").as_int(24), 1, 500));
        c.handshake_done = true;

        wh::Json welcome = make_welcome(
            req_id,
            static_cast<int>(::getpid()),
            start_epoch_ms_,
            spaces_.revision(),
            build_spaces_json(),
            spaces_.active_pane_id());
        (void)queue_client_frame(c, encode_frame(welcome));
        return;
    }

    if (!c.handshake_done) {
        (void)queue_client_frame(
            c, encode_frame(make_error(req_id, "handshake_required",
                                       "Send hello before other commands")));
        return;
    }

    if (type == "space.create") {
        const std::string name      = msg.get("name").as_str("default");
        const std::string repo_path = msg.get("repo_path").as_str("");
        const std::string branch    = msg.get("branch").as_str("main");

        const std::string space_id = spaces_.add_space(name, repo_path, branch, true);
        {
            wh::Json meta = wh::Json::object();
            meta["event"]     = "space.create";
            meta["space_id"]  = space_id;
            meta["name"]      = name;
            meta["repo_path"] = repo_path;
            meta["branch"]    = branch;
            persist_turn(space_id, "space", "space.create", space_id, meta.dump());
        }
        (void)queue_client_frame(c, encode_frame(make_space_created(req_id, space_id)));
        broadcast_to_clients(make_space_delta(spaces_.revision(), build_spaces_json()));
        return;
    }

    if (type == "pane.create") {
        const std::string space_id = msg.get("space_id").as_str();
        const std::string name     = msg.get("name").as_str("shell");
        const std::string cwd      = msg.get("cwd").as_str();
        const uint16_t    cols     = static_cast<uint16_t>(std::clamp<int64_t>(msg.get("cols").as_int(c.cols ? c.cols : 80), 1, 1000));
        const uint16_t    rows     = static_cast<uint16_t>(std::clamp<int64_t>(msg.get("rows").as_int(c.rows ? c.rows : 24), 1, 500));

        wh::Space sp;
        if (space_id.empty() || !spaces_.get_space(space_id, sp)) {
            (void)queue_client_frame(
                c, encode_frame(make_error(req_id, "space_not_found",
                                           "Unknown space_id: " + space_id)));
            return;
        }

        std::vector<std::string> cmd;
        if (msg.has("cmd")) {
            const wh::Json& cj = msg.get("cmd");
            if (cj.is_array()) {
                for (const auto& item : cj.as_arr()) {
                    if (item.is_string() && !item.as_str().empty()) {
                        cmd.push_back(item.as_str());
                    }
                }
            } else if (cj.is_string() && !cj.as_str().empty()) {
                cmd.push_back(cj.as_str());
            }
        }
        if (cmd.empty()) {
            cmd.push_back("/bin/sh");
        }

        std::map<std::string, std::string> env;
        if (msg.has("env") && msg.get("env").is_object()) {
            for (const auto& [k, v] : msg.get("env").as_obj()) {
                if (v.is_string()) env[k] = v.as_str();
            }
        }

        const std::string pane_id = spaces_.add_pane(space_id, name, "pty");
        if (pane_id.empty()) {
            (void)queue_client_frame(
                c, encode_frame(make_error(req_id, "pane_create_failed",
                                           "SpaceManager::add_pane failed")));
            return;
        }

        PtySpawnSpec spec;
        spec.pane_id = pane_id;
        spec.cmd     = std::move(cmd);
        spec.cwd     = cwd;
        spec.cols    = cols;
        spec.rows    = rows;
        spec.env     = std::move(env);

        int master_fd = -1;
        pid_t child_pid = -1;
        std::string err;
        if (!pty_.spawn(spec, master_fd, child_pid, err)) {
            (void)spaces_.close_pane(pane_id);
            (void)queue_client_frame(
                c, encode_frame(make_error(req_id, "pty_spawn_failed", err)));
            return;
        }

        if (!epoll_add(master_fd, EPOLLIN)) {
            (void)pty_.close_pane(pane_id);
            (void)spaces_.close_pane(pane_id);
            (void)queue_client_frame(
                c, encode_frame(make_error(req_id, "epoll_failed",
                                           "Failed to watch PTY master fd")));
            return;
        }

        (void)spaces_.set_pane_state(pane_id, wh::PaneState::Working);
        pane_to_space_[pane_id] = space_id;
        {
            wh::Json meta = wh::Json::object();
            meta["event"]    = "pane.create";
            meta["space_id"] = space_id;
            meta["pane_id"]  = pane_id;
            meta["name"]     = name;
            meta["cwd"]      = cwd;
            meta["cols"]     = int(cols);
            meta["rows"]     = int(rows);
            meta["pid"]      = static_cast<int>(child_pid);
            persist_turn(space_id, "pane", "pane.create", pane_id, meta.dump());
        }
        (void)queue_client_frame(
            c, encode_frame(make_pane_created(req_id, pane_id, static_cast<int>(child_pid))));
        broadcast_to_clients(make_space_delta(spaces_.revision(), build_spaces_json()));
        return;
    }

    if (type == "pane.input") {
        const std::string pane_id  = msg.get("pane_id").as_str();
        const std::string data_b64 = msg.get("data_b64").as_str();
        std::string raw;
        if (!base64_decode(data_b64, raw)) {
            (void)queue_client_frame(
                c, encode_frame(make_error(req_id, "bad_base64", "Invalid data_b64")));
            return;
        }
        bool want_write = false;
        if (!pty_.write_input(pane_id, raw.data(), raw.size(), want_write)) {
            (void)queue_client_frame(
                c, encode_frame(make_error(req_id, "pane_write_failed",
                                           "Pane not found or not writable: " + pane_id)));
            return;
        }
        if (want_write) {
            int pty_fd = pty_.master_fd_for(pane_id);
            if (pty_fd >= 0) (void)epoll_mod(pty_fd, EPOLLIN | EPOLLOUT);
        }
        // H4: NEVER persist raw PTY keystrokes (pane.input) in plaintext SQLite — sudo/ssh passwords occur here.
        if (req_id != 0) {
            (void)queue_client_frame(c, encode_frame(make_ok(req_id, "pane.input")));
        }
        return;
    }

    if (type == "pane.resize") {
        const std::string pane_id = msg.get("pane_id").as_str();
        const uint16_t    cols    = static_cast<uint16_t>(std::clamp<int64_t>(msg.get("cols").as_int(80), 1, 1000));
        const uint16_t    rows    = static_cast<uint16_t>(std::clamp<int64_t>(msg.get("rows").as_int(24), 1, 500));
        if (!pty_.resize(pane_id, cols, rows)) {
            (void)queue_client_frame(
                c, encode_frame(make_error(req_id, "pane_resize_failed",
                                           "Pane not found or closed: " + pane_id)));
            return;
        }
        if (req_id != 0) {
            (void)queue_client_frame(c, encode_frame(make_ok(req_id, "pane.resize")));
        }
        return;
    }

    if (type == "pane.close") {
        const std::string pane_id = msg.get("pane_id").as_str();
        persist_pane_vt_snapshot(pane_id);
        const int pty_fd = pty_.master_fd_for(pane_id);
        if (pty_fd >= 0) epoll_del(pty_fd);

        const bool closed_pty   = pty_.close_pane(pane_id);
        const bool closed_space = spaces_.close_pane(pane_id);
        if (!closed_pty && !closed_space) {
            (void)queue_client_frame(
                c, encode_frame(make_error(req_id, "pane_not_found",
                                           "Unknown pane_id: " + pane_id)));
            return;
        }
        {
            auto pit = pane_to_space_.find(pane_id);
            const std::string session_id = (pit != pane_to_space_.end()) ? pit->second : pane_id;
            wh::Json meta = wh::Json::object();
            meta["event"]   = "pane.close";
            meta["pane_id"] = pane_id;
            persist_turn(session_id, "pane", "pane.close", pane_id, meta.dump());
            if (pit != pane_to_space_.end()) pane_to_space_.erase(pit);
        }
        (void)queue_client_frame(c, encode_frame(make_ok(req_id, "pane.close")));
        broadcast_to_clients(make_space_delta(spaces_.revision(), build_spaces_json()));
        return;
    }

    if (type == "pane.focus") {
        const std::string pane_id = msg.get("pane_id").as_str();
        if (!spaces_.select_pane(pane_id)) {
            (void)queue_client_frame(
                c, encode_frame(make_error(req_id, "pane_not_found",
                                           "Unknown pane_id: " + pane_id)));
            return;
        }
        (void)queue_client_frame(c, encode_frame(make_ok(req_id, "pane.focus")));
        broadcast_to_clients(make_space_delta(spaces_.revision(), build_spaces_json()));
        return;
    }

    if (type == "pane.scrollback") {
        const std::string pane_id   = msg.get("pane_id").as_str();
        const size_t      max_bytes = static_cast<size_t>(
            msg.get("max_bytes").as_int(static_cast<int64_t>(kDefaultScrollbackBytes)));
        std::string data;
        bool alive = false;
        pid_t pid = -1;
        if (!pty_.get_scrollback(pane_id, max_bytes, data, alive, pid)) {
            (void)queue_client_frame(
                c, encode_frame(make_error(req_id, "pane_not_found",
                                           "Unknown pane_id: " + pane_id)));
            return;
        }
        (void)queue_client_frame(
            c, encode_frame(make_pane_scrollback_res(
                   req_id, pane_id, data, alive, static_cast<int>(pid))));
        return;
    }

    if (type == "pane.screen") {
        const std::string pane_id = msg.get("pane_id").as_str();
        VtScreenSnapshot snap = pty_.snapshot_vt_screen(pane_id);
        if (!snap.valid) {
            (void)queue_client_frame(
                c, encode_frame(make_error(req_id, "pane_not_found",
                                           "Unknown pane_id or VT unavailable: " + pane_id)));
            return;
        }
        (void)queue_client_frame(
            c, encode_frame(make_pane_screen_res(
                   req_id, snap.pane_id, snap.cols, snap.rows,
                   snap.cursor_x, snap.cursor_y, snap.cursor_visible,
                   snap.alt_screen, snap.plain_lines)));
        return;
    }

    if (type == "store.search") {
        const std::string query = msg.get("query").as_str();
        const int limit = static_cast<int>(msg.get("limit").as_int(20));
        wh::Json hits = wh::Json::array();
        if (store_.is_open() && !query.empty()) {
            for (const auto& h : store_.search_fts(query, limit)) {
                wh::Json hj = wh::Json::object();
                hj["turn_id"]    = h.turn_id;
                hj["session_id"] = h.session_id;
                hj["role"]       = h.role;
                hj["snippet"]    = h.snippet;
                hj["rank"]       = h.rank;
                hj["created_ms"] = h.created_ms;
                hits.push(std::move(hj));
            }
        }
        (void)queue_client_frame(c, encode_frame(make_store_search_res(req_id, hits)));
        return;
    }

    if (type == "status.get") {
        const auto now = now_mono_ms();
        if (now >= next_rss_ms_) {
            std::vector<pid_t> children;
            for (const auto& [pane_id, space] : pane_to_space_) {
                const auto* pane = pty_.find_by_pane(pane_id);
                if (pane && pane->alive) children.push_back(pane->child_pid);
            }
            rss_ = sample_daemon_rss(::getpid(), children);
            next_rss_ms_ = now + 1000;
        }
        wh::Json res = make_status_res(
            req_id,
            static_cast<int>(::getpid()),
            uptime_ms(),
            static_cast<uint32_t>(clients_.size()),
            static_cast<uint32_t>(pty_.total_count()),
            spaces_.revision(), rss_);
        (void)queue_client_frame(c, encode_frame(res));
        return;
    }

    if (type == "detach") {
        (void)queue_client_frame(c, encode_frame(make_ok(req_id, "detach")));
        c.close_after_flush = true;
        return;
    }

    if (type == "shutdown") {
        (void)queue_client_frame(c, encode_frame(make_ok(req_id, "shutdown")));
        stop_requested_.store(true, std::memory_order_release);
        return;
    }

    (void)queue_client_frame(
        c, encode_frame(make_error(req_id, "unknown_type", "Unknown message type: " + type)));
}

bool MakoDaemon::queue_client_frame(ClientConn& c, const std::string& frame) {
    if (frame.empty()) return true;

    const size_t pending = c.out_buf.size() - c.out_off;
    if (pending + frame.size() > kMaxClientOutBufBytes) {
        return false;
    }

    if (pending == 0) {
        size_t sent = 0;
        while (sent < frame.size()) {
            ssize_t n = ::send(c.fd, frame.data() + sent, frame.size() - sent, MSG_NOSIGNAL);
            if (n > 0) {
                sent += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                c.out_buf.assign(frame.data() + sent, frame.size() - sent);
                c.out_off = 0;
                if (!c.epollout_armed) {
                    (void)epoll_mod(c.fd, EPOLLIN | EPOLLOUT);
                    c.epollout_armed = true;
                }
                return true;
            }
            return false;
        }
        return true;
    }

    if (c.out_off >= 4096) {
        c.out_buf.erase(0, c.out_off);
        c.out_off = 0;
    }
    c.out_buf.append(frame);
    if (!c.epollout_armed) {
        (void)epoll_mod(c.fd, EPOLLIN | EPOLLOUT);
        c.epollout_armed = true;
    }
    return true;
}

bool MakoDaemon::flush_client_out(ClientConn& c) {
    while (c.out_off < c.out_buf.size()) {
        const size_t rem = c.out_buf.size() - c.out_off;
        ssize_t n = ::send(c.fd, c.out_buf.data() + c.out_off, rem, MSG_NOSIGNAL);
        if (n > 0) {
            c.out_off += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return true;
        }
        return false;
    }

    c.out_buf.clear();
    c.out_off = 0;
    if (c.epollout_armed) {
        (void)epoll_mod(c.fd, EPOLLIN);
        c.epollout_armed = false;
    }
    if (c.close_after_flush) {
        disconnect_client(c.fd);
    }
    return true;
}

void MakoDaemon::disconnect_client(int fd) {
    auto it = clients_.find(fd);
    if (it == clients_.end()) return;
    epoll_del(fd);
    ::close(fd);
    clients_.erase(it);
}

void MakoDaemon::broadcast_to_clients(const wh::Json& msg) {
    if (clients_.empty()) return;
    const std::string frame = encode_frame(msg);
    std::vector<int> dead_fds;
    for (auto& [fd, c] : clients_) {
        if (!c.handshake_done) continue;
        if (!queue_client_frame(c, frame)) {
            dead_fds.push_back(fd);
        }
    }
    for (int fd : dead_fds) {
        disconnect_client(fd);
    }
}

void MakoDaemon::reap_and_broadcast_exits() {
    auto exits = pty_.reap_children();
    if (exits.empty()) return;

    for (const auto& ex : exits) {
        const int pty_fd = pty_.master_fd_for(ex.pane_id);
        if (pty_fd >= 0) {
            // Drain all remaining buffered output to true EOF/EIO before closing master_fd
            const bool eof = drain_pty_output(pty_fd, true);
            if (eof) {
                epoll_del(pty_fd);
                pty_.detach_master_fd(pty_fd);
            }
        }
        (void)spaces_.set_pane_state(ex.pane_id, wh::PaneState::Done);
        {
            auto pit = pane_to_space_.find(ex.pane_id);
            const std::string session_id = (pit != pane_to_space_.end()) ? pit->second : ex.pane_id;
            wh::Json meta = wh::Json::object();
            meta["event"]     = "pane.exited";
            meta["pane_id"]   = ex.pane_id;
            meta["pid"]       = static_cast<int>(ex.pid);
            meta["exit_code"] = ex.exit_code;
            persist_turn(session_id, "system", "pane.exited", ex.pane_id, meta.dump());
        }
        broadcast_to_clients(make_pane_exited(ex.pane_id, static_cast<int>(ex.pid), ex.exit_code));
    }
    broadcast_to_clients(make_space_delta(spaces_.revision(), build_spaces_json()));
}

wh::Json MakoDaemon::build_spaces_json() const {
    wh::Json arr = wh::Json::array();
    const auto spaces = spaces_.snapshot_spaces();
    for (const auto& sp : spaces) {
        wh::Json sj = wh::Json::object();
        sj["id"]        = sp.id;
        sj["name"]      = sp.name;
        sj["repo_path"] = sp.repo_path;
        sj["branch"]    = sp.branch;
        sj["expanded"]  = sp.expanded;

        wh::Json panes = wh::Json::array();
        for (const auto& p : sp.panes) {
            wh::Json pj = wh::Json::object();
            pj["id"]       = p.id;
            pj["space_id"] = p.space_id;
            pj["name"]     = p.name;
            pj["state"]    = std::string(wh::pane_state_name(p.state));
            if (const PtySession* ps = pty_.find_by_pane(p.id)) {
                pj["pid"]       = static_cast<int>(ps->child_pid);
                pj["alive"]     = ps->alive;
                pj["exit_code"] = ps->exit_code;
                pj["cols"]      = int(ps->cols);
                pj["rows"]      = int(ps->rows);
            } else {
                pj["pid"]       = -1;
                pj["alive"]     = false;
                pj["exit_code"] = 0;
                pj["cols"]      = 80;
                pj["rows"]      = 24;
            }
            panes.push(std::move(pj));
        }
        sj["panes"] = std::move(panes);
        arr.push(std::move(sj));
    }
    return arr;
}

int64_t MakoDaemon::uptime_ms() const {
    const int64_t dt = now_mono_ms() - start_mono_ms_;
    return dt >= 0 ? dt : 0;
}

void MakoDaemon::persist_turn(const std::string& session_id,
                              const std::string& role,
                              const std::string& tool_name,
                              const std::string& artifact_id,
                              const std::string& content) {
    if (!store_.is_open() || session_id.empty()) return;
    wh::storage::TurnRecord rec;
    rec.session_id  = session_id;
    auto it = space_last_turn_.find(session_id);
    if (it != space_last_turn_.end()) {
        rec.parent_id = it->second;
    }
    rec.role        = role;
    rec.tool_name   = tool_name;
    rec.artifact_id = artifact_id;
    rec.content     = content;
    rec.token_count = static_cast<int64_t>((content.size() + 3u) / 4u);
    wh::storage::TurnRecord saved;
    if (store_.append_turn(rec, &saved, nullptr) && !saved.id.empty()) {
        space_last_turn_[session_id] = saved.id;
    }
}

void MakoDaemon::persist_pane_vt_snapshot(const std::string& pane_id) {
    if (!store_.is_open() || pane_id.empty()) return;
    VtScreenSnapshot snap = pty_.snapshot_vt_screen(pane_id);
    if (!snap.valid) return;
    std::string rendered;
    for (const auto& line : snap.plain_lines) {
        if (line.empty()) continue;
        if (!rendered.empty()) rendered.push_back('\n');
        rendered += line;
    }
    if (rendered.empty()) return;
    auto pit = pane_to_space_.find(pane_id);
    const std::string session_id = (pit != pane_to_space_.end()) ? pit->second : pane_id;
    persist_turn(session_id, "assistant", "pane.vt_snapshot", pane_id, rendered);
}

} // namespace wh::daemon
