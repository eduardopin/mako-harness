#pragma once
// MakoDaemon: Single-threaded Linux epoll reactor multiplexing AF_UNIX clients,
// POSIX PTY master fds, eventfd wakeup, and signalfd (0.0% CPU idle).
// Owns wh::SpaceManager + PtyManager; client disconnect never kills panes.

#include "daemon/ipc_protocol.hpp"
#include "daemon/pty_manager.hpp"
#include "harness/spaces.hpp"
#include "storage/mako_store.hpp"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <string>
#include <sys/types.h>
#include <unordered_map>

namespace wh::daemon {

inline constexpr size_t kMaxClientOutBufBytes = 16u * 1024u * 1024u; // 16 MiB cap

// Safely create/verify a private 0700 socket directory owned by geteuid().
// Rejects symlinks (lstat + O_DIRECTORY | O_NOFOLLOW) and foreign-owned dirs,
// and hardens permissions via fchmod(dirfd, 0700) on the verified fd.
bool ensure_private_socket_dir(const std::string& dir, std::string& err);

struct DaemonConfig {
    std::string socket_path;           // empty -> default_socket_path()
    std::string db_path;               // empty -> <socket_dir>/mako.db
    bool        enable_store   = true; // SQLite WAL durable persistence
    bool        handle_signals = true; // install signalfd for SIGCHLD/SIGTERM/SIGINT
};

class MakoDaemon {
public:
    explicit MakoDaemon(DaemonConfig cfg = {});
    ~MakoDaemon();

    MakoDaemon(const MakoDaemon&)            = delete;
    MakoDaemon& operator=(const MakoDaemon&) = delete;
    MakoDaemon(MakoDaemon&&)                 = delete;
    MakoDaemon& operator=(MakoDaemon&&)      = delete;

    // Bind AF_UNIX socket (0700 dir, 0600 socket, stale cleanup) and init epoll.
    bool start(std::string* out_err = nullptr);

    // Blocking epoll_wait(-1) event loop (0.0% CPU when idle). Returns 0 on clean stop.
    int run();

    // Thread-safe wakeup to stop run() cleanly via eventfd.
    void request_stop();

    // Tear down clients, PTYs, fds, and unlink socket.
    void stop();

    // Security helper (SO_PEERCRED UID verification)
    static bool verify_peer_uid(uid_t peer_uid, uid_t expected_uid) {
        return peer_uid == expected_uid;
    }

    const std::string&        socket_path() const { return sock_path_; }
    const std::string&        db_path() const { return db_path_; }
    bool                      is_started() const { return started_; }
    size_t                    client_count() const { return clients_.size(); }
    wh::SpaceManager&         spaces() { return spaces_; }
    PtyManager&               pty() { return pty_; }
    wh::storage::MakoStore&   store() { return store_; }

private:
    struct ClientConn {
        int         fd                = -1;
        pid_t       peer_pid          = -1;
        uid_t       peer_uid          = 0;
        std::string client_id;
        uint16_t    cols              = 80;
        uint16_t    rows              = 24;
        bool        handshake_done    = false;
        LineFramer  framer{kMaxFrameBytes};
        std::string out_buf;
        size_t      out_off           = 0;
        bool        epollout_armed    = false;
        bool        close_after_flush = false;
    };

    bool ensure_parent_dir(const std::string& path, std::string* out_err);
    bool acquire_socket_lock(const std::string& path, std::string* out_err);
    bool cleanup_stale_socket(const std::string& path, std::string* out_err);
    bool epoll_add(int fd, uint32_t events);
    bool epoll_mod(int fd, uint32_t events);
    void epoll_del(int fd);

    void accept_clients();
    void handle_wakeup();
    void handle_signals();
    void handle_client_event(int fd, uint32_t events);
    void handle_pty_event(int fd, uint32_t events);
    bool drain_pty_output(int fd, bool drain_to_eof);

    void handle_client_message(ClientConn& c, const wh::Json& msg);
    bool queue_client_frame(ClientConn& c, const std::string& frame);
    bool flush_client_out(ClientConn& c);
    void disconnect_client(int fd);
    void broadcast_to_clients(const wh::Json& msg);
    void reap_and_broadcast_exits();

    wh::Json build_spaces_json() const;
    int64_t  uptime_ms() const;
    void     persist_turn(const std::string& session_id,
                          const std::string& role,
                          const std::string& tool_name,
                          const std::string& artifact_id,
                          const std::string& content);
    void     persist_pane_vt_snapshot(const std::string& pane_id);

    DaemonConfig                       cfg_;
    std::string                        sock_path_;
    std::string                        lock_path_;
    std::string                        db_path_;
    bool                               started_          = false;
    bool                               socket_bound_     = false;
    bool                               lock_held_        = false;
    bool                               sigmask_saved_    = false;
    sigset_t                           old_sigmask_{};
    int                                lock_fd_          = -1;
    int                                epoll_fd_         = -1;
    int                                listen_fd_        = -1;
    int                                wakeup_fd_        = -1;
    int                                signal_fd_        = -1;
    int64_t                            start_epoch_ms_   = 0;
    int64_t                            start_mono_ms_    = 0;
    int64_t                            next_rss_ms_      = 0;
    DaemonRssSample                    rss_;
    std::atomic<bool>                  stop_requested_{false};

    wh::SpaceManager                   spaces_;
    PtyManager                         pty_;
    wh::storage::MakoStore             store_;
    std::unordered_map<std::string, std::string> space_last_turn_;
    std::unordered_map<std::string, std::string> pane_to_space_;
    std::unordered_map<int, ClientConn> clients_;
};

} // namespace wh::daemon
