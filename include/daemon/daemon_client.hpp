#pragma once
// Stateless thin AF_UNIX client for mako-daemon (mako-ipc v1).
// Exposes fd() so mako-tui can multiplex stdin + daemon events in a single poll/epoll.

#include "daemon/ipc_protocol.hpp"
#include "daemon/pty_manager.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace wh::daemon {

struct WelcomeInfo {
    int         daemon_pid = 0;
    int64_t     epoch      = 0;
    uint64_t    rev        = 0;
    wh::Json    spaces;
    std::string active_pane_id;
};

struct ScrollbackResult {
    std::string pane_id;
    std::string data; // decoded raw terminal bytes
    bool        alive = false;
    int         pid   = -1;
};

struct StatusInfo {
    int      daemon_pid = 0;
    int64_t  uptime_ms  = 0;
    uint32_t clients    = 0;
    uint32_t panes      = 0;
    uint64_t spaces_rev = 0;
    bool     rss_available = false;
    uint64_t daemon_rss_kib = 0;
    uint64_t children_rss_kib = 0;
    uint64_t rss_per_pane_kib = 0;
};

struct DaemonEvent {
    std::string type;
    wh::Json    raw;

    // Convenience decoded fields
    std::string pane_id;
    uint64_t    seq       = 0;
    std::string data;      // base64-decoded bytes for "pane.output"
    int         pid       = -1;
    int         exit_code = 0;
    uint64_t    rev       = 0;
};

class DaemonClient {
public:
    using StatusInfo = wh::daemon::StatusInfo;
    using EventCallback = std::function<void(const DaemonEvent&)>;

    DaemonClient() = default;
    ~DaemonClient();

    DaemonClient(const DaemonClient&)            = delete;
    DaemonClient& operator=(const DaemonClient&) = delete;
    DaemonClient(DaemonClient&&)                 = delete;
    DaemonClient& operator=(DaemonClient&&)      = delete;

    // Connect to AF_UNIX socket and perform hello/welcome handshake.
    bool connect(const std::string& sock_path,
                 const std::string& client_id,
                 uint16_t cols = 80,
                 uint16_t rows = 24,
                 WelcomeInfo* out_welcome = nullptr,
                 std::string* out_err = nullptr,
                 int timeout_ms = 5000);

    bool is_connected() const { return sock_fd_ >= 0; }
    int  fd() const { return sock_fd_; }

    bool create_space(const std::string& name,
                      const std::string& repo_path,
                      const std::string& branch,
                      std::string& out_space_id,
                      std::string* out_err = nullptr);

    bool create_pane(const std::string& space_id,
                     const std::string& name,
                     const std::vector<std::string>& cmd,
                     const std::string& cwd,
                     uint16_t cols,
                     uint16_t rows,
                     const std::map<std::string, std::string>& env,
                     std::string& out_pane_id,
                     int& out_pid,
                     std::string* out_err = nullptr);

    bool send_input(const std::string& pane_id,
                    const std::string& bytes,
                    std::string* out_err = nullptr);

    bool resize_pane(const std::string& pane_id,
                     uint16_t cols,
                     uint16_t rows,
                     std::string* out_err = nullptr);

    bool close_pane(const std::string& pane_id,
                    std::string* out_err = nullptr);

    bool focus_pane(const std::string& pane_id,
                    std::string* out_err = nullptr);

    bool get_scrollback(const std::string& pane_id,
                        ScrollbackResult& out_res,
                        size_t max_bytes = kDefaultScrollbackBytes,
                        std::string* out_err = nullptr);

    bool get_pane_screen(const std::string& pane_id,
                         VtScreenSnapshot& out_snap,
                         std::string* out_err = nullptr);

    bool search_store(const std::string& query,
                      std::vector<wh::Json>& out_hits,
                      int limit = 20,
                      std::string* out_err = nullptr);

    bool get_status(StatusInfo& out_status,
                    std::string* out_err = nullptr);

    bool detach(std::string* out_err = nullptr);
    bool shutdown_daemon(std::string* out_err = nullptr);

    // Poll socket (via poll()) and invoke callback for incoming push notifications.
    // Returns number of events delivered, or -1 if disconnected / error.
    int poll_events(int timeout_ms, const EventCallback& callback);

    void disconnect();

private:
    static DaemonEvent parse_event(const wh::Json& msg);
    bool               send_all(const std::string& frame, int timeout_ms, std::string* out_err);
    bool               read_available(std::vector<wh::Json>& out_msgs, bool& out_eof, std::string* out_err);
    bool               rpc_call(const wh::Json& req,
                                uint64_t req_id,
                                wh::Json& out_reply,
                                int timeout_ms,
                                std::string* out_err);

    int                     sock_fd_     = -1;
    uint64_t                next_req_id_ = 1;
    LineFramer              framer_{kMaxFrameBytes};
    std::deque<DaemonEvent> pending_events_;
};

} // namespace wh::daemon
