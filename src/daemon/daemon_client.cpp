#include "daemon/daemon_client.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace wh::daemon {

namespace {

int64_t steady_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace

DaemonClient::~DaemonClient() {
    disconnect();
}

void DaemonClient::disconnect() {
    if (sock_fd_ >= 0) {
        ::close(sock_fd_);
        sock_fd_ = -1;
    }
    framer_.reset();
    pending_events_.clear();
}

bool DaemonClient::connect(const std::string& sock_path,
                           const std::string& client_id,
                           uint16_t cols,
                           uint16_t rows,
                           WelcomeInfo* out_welcome,
                           std::string* out_err,
                           int timeout_ms) {
    disconnect();

    const std::string path = sock_path.empty() ? default_socket_path() : sock_path;
    struct sockaddr_un addr{};
    if (path.size() >= sizeof(addr.sun_path)) {
        if (out_err) *out_err = "socket path too long: " + path;
        return false;
    }

    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        if (out_err) *out_err = std::string("socket() failed: ") + std::strerror(errno);
        return false;
    }

    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (out_err) *out_err = "connect('" + path + "') failed: " + std::strerror(errno);
        ::close(fd);
        return false;
    }

    // Strict SO_PEERCRED UID verification before sending handshake
    struct ucred cred{};
    socklen_t cred_len = sizeof(cred);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0) {
        if (out_err) *out_err = std::string("getsockopt(SO_PEERCRED) failed: ") + std::strerror(errno);
        ::close(fd);
        return false;
    }
    const uid_t my_uid = ::geteuid();
    if (cred.uid != my_uid) {
        if (out_err) {
            *out_err = "daemon SO_PEERCRED UID mismatch (peer=" + std::to_string(cred.uid) +
                       ", expected=" + std::to_string(my_uid) + ")";
        }
        ::close(fd);
        return false;
    }

    int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl < 0 || ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
        if (out_err) *out_err = std::string("fcntl(O_NONBLOCK) failed: ") + std::strerror(errno);
        ::close(fd);
        return false;
    }

    sock_fd_ = fd;

    const uint64_t req_id = next_req_id_++;
    wh::Json reply;
    if (!rpc_call(make_hello(req_id, client_id, cols, rows), req_id, reply, timeout_ms, out_err)) {
        disconnect();
        return false;
    }

    if (reply.get("type").as_str() != "welcome") {
        if (out_err) {
            *out_err = "expected welcome, got: " + reply.get("type").as_str() +
                       " (" + reply.get("message").as_str() + ")";
        }
        disconnect();
        return false;
    }

    if (out_welcome) {
        out_welcome->daemon_pid     = static_cast<int>(reply.get("daemon_pid").as_int(0));
        out_welcome->epoch          = reply.get("epoch").as_int(0);
        out_welcome->rev            = static_cast<uint64_t>(reply.get("rev").as_int(0));
        out_welcome->spaces         = reply.get("spaces");
        out_welcome->active_pane_id = reply.get("active_pane_id").as_str();
    }
    return true;
}

bool DaemonClient::send_all(const std::string& frame, int timeout_ms, std::string* out_err) {
    if (sock_fd_ < 0) {
        if (out_err) *out_err = "not connected";
        return false;
    }

    const int64_t deadline = steady_now_ms() + timeout_ms;
    size_t sent = 0;
    while (sent < frame.size()) {
        ssize_t n = ::send(sock_fd_, frame.data() + sent, frame.size() - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const int64_t rem = deadline - steady_now_ms();
            if (rem <= 0) {
                if (out_err) *out_err = "send timeout";
                return false;
            }
            struct pollfd pfd{};
            pfd.fd     = sock_fd_;
            pfd.events = POLLOUT;
            int pr = ::poll(&pfd, 1, static_cast<int>(rem));
            if (pr < 0 && errno == EINTR) continue;
            if (pr <= 0) {
                if (out_err) *out_err = "send poll timeout/error";
                return false;
            }
            continue;
        }
        if (out_err) *out_err = std::string("send failed: ") + std::strerror(errno);
        disconnect();
        return false;
    }
    return true;
}

bool DaemonClient::read_available(std::vector<wh::Json>& out_msgs, bool& out_eof, std::string* out_err) {
    out_eof = false;
    if (sock_fd_ < 0) {
        out_eof = true;
        return false;
    }

    char buf[8192];
    std::vector<std::string> lines;
    while (true) {
        ssize_t n = ::recv(sock_fd_, buf, sizeof(buf), 0);
        if (n > 0) {
            auto st = framer_.feed(buf, static_cast<size_t>(n), lines);
            if (st == LineFramer::Status::FrameTooLarge) {
                if (out_err) *out_err = "incoming IPC frame exceeded 4 MiB";
                disconnect();
                out_eof = true;
                return false;
            }
            continue;
        }
        if (n == 0) {
            out_eof = true;
            break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        if (out_err) *out_err = std::string("recv failed: ") + std::strerror(errno);
        out_eof = true;
        break;
    }

    for (const auto& line : lines) {
        wh::Json msg;
        if (decode_frame(line, msg)) {
            out_msgs.push_back(std::move(msg));
        }
    }
    if (out_eof) {
        disconnect();
    }
    return true;
}

DaemonEvent DaemonClient::parse_event(const wh::Json& msg) {
    DaemonEvent ev;
    ev.type = msg.get("type").as_str();
    ev.raw  = msg;
    if (ev.type == "pane.output") {
        ev.pane_id = msg.get("pane_id").as_str();
        ev.seq     = static_cast<uint64_t>(msg.get("seq").as_int(0));
        (void)base64_decode(msg.get("data_b64").as_str(), ev.data);
    } else if (ev.type == "pane.exited") {
        ev.pane_id   = msg.get("pane_id").as_str();
        ev.pid       = static_cast<int>(msg.get("pid").as_int(-1));
        ev.exit_code = static_cast<int>(msg.get("exit_code").as_int(0));
    } else if (ev.type == "space.delta") {
        ev.rev = static_cast<uint64_t>(msg.get("rev").as_int(0));
    }
    return ev;
}

bool DaemonClient::rpc_call(const wh::Json& req,
                            uint64_t req_id,
                            wh::Json& out_reply,
                            int timeout_ms,
                            std::string* out_err) {
    if (!send_all(encode_frame(req), timeout_ms, out_err)) {
        return false;
    }

    const int64_t deadline = steady_now_ms() + timeout_ms;
    while (true) {
        std::vector<wh::Json> msgs;
        bool eof = false;
        (void)read_available(msgs, eof, out_err);

        bool found = false;
        for (auto& m : msgs) {
            const uint64_t mid = m.has("id") ? static_cast<uint64_t>(m.get("id").as_int(0)) : 0;
            if (!found && mid == req_id && req_id != 0) {
                out_reply = std::move(m);
                found = true;
            } else {
                pending_events_.push_back(parse_event(m));
            }
        }
        if (found) return true;

        if (eof || sock_fd_ < 0) {
            if (out_err && out_err->empty()) *out_err = "daemon disconnected before reply";
            return false;
        }

        const int64_t rem = deadline - steady_now_ms();
        if (rem <= 0) {
            if (out_err) *out_err = "RPC timeout waiting for reply";
            return false;
        }

        struct pollfd pfd{};
        pfd.fd     = sock_fd_;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, static_cast<int>(rem));
        if (pr < 0 && errno == EINTR) continue;
        if (pr == 0) {
            if (out_err) *out_err = "RPC timeout waiting for reply";
            return false;
        }
        if (pr < 0) {
            if (out_err) *out_err = std::string("poll failed: ") + std::strerror(errno);
            disconnect();
            return false;
        }
    }
}

bool DaemonClient::create_space(const std::string& name,
                                const std::string& repo_path,
                                const std::string& branch,
                                std::string& out_space_id,
                                std::string* out_err) {
    const uint64_t id = next_req_id_++;
    wh::Json reply;
    if (!rpc_call(make_space_create(id, name, repo_path, branch), id, reply, 5000, out_err)) {
        return false;
    }
    if (reply.get("type").as_str() != "space.created") {
        if (out_err) *out_err = reply.get("message").as_str("space.create failed");
        return false;
    }
    out_space_id = reply.get("space_id").as_str();
    return !out_space_id.empty();
}

bool DaemonClient::create_pane(const std::string& space_id,
                               const std::string& name,
                               const std::vector<std::string>& cmd,
                               const std::string& cwd,
                               uint16_t cols,
                               uint16_t rows,
                               const std::map<std::string, std::string>& env,
                               std::string& out_pane_id,
                               int& out_pid,
                               std::string* out_err) {
    const uint64_t id = next_req_id_++;
    wh::Json reply;
    if (!rpc_call(make_pane_create(id, space_id, name, cmd, cwd, cols, rows, env),
                  id, reply, 5000, out_err)) {
        return false;
    }
    if (reply.get("type").as_str() != "pane.created") {
        if (out_err) *out_err = reply.get("message").as_str("pane.create failed");
        return false;
    }
    out_pane_id = reply.get("pane_id").as_str();
    out_pid     = static_cast<int>(reply.get("pid").as_int(-1));
    return !out_pane_id.empty() && out_pid > 0;
}

bool DaemonClient::send_input(const std::string& pane_id,
                              const std::string& bytes,
                              std::string* out_err) {
    const uint64_t id = next_req_id_++;
    wh::Json reply;
    if (!rpc_call(make_pane_input(id, pane_id, bytes), id, reply, 5000, out_err)) {
        return false;
    }
    if (reply.get("type").as_str() != "ok") {
        if (out_err) *out_err = reply.get("message").as_str("pane.input failed");
        return false;
    }
    return true;
}

bool DaemonClient::resize_pane(const std::string& pane_id,
                               uint16_t cols,
                               uint16_t rows,
                               std::string* out_err) {
    const uint64_t id = next_req_id_++;
    wh::Json reply;
    if (!rpc_call(make_pane_resize(id, pane_id, cols, rows), id, reply, 5000, out_err)) {
        return false;
    }
    if (reply.get("type").as_str() != "ok") {
        if (out_err) *out_err = reply.get("message").as_str("pane.resize failed");
        return false;
    }
    return true;
}

bool DaemonClient::close_pane(const std::string& pane_id,
                              std::string* out_err) {
    const uint64_t id = next_req_id_++;
    wh::Json reply;
    if (!rpc_call(make_pane_close(id, pane_id), id, reply, 5000, out_err)) {
        return false;
    }
    if (reply.get("type").as_str() != "ok") {
        if (out_err) *out_err = reply.get("message").as_str("pane.close failed");
        return false;
    }
    return true;
}

bool DaemonClient::focus_pane(const std::string& pane_id,
                              std::string* out_err) {
    const uint64_t id = next_req_id_++;
    wh::Json reply;
    if (!rpc_call(make_pane_focus(id, pane_id), id, reply, 5000, out_err)) {
        return false;
    }
    if (reply.get("type").as_str() != "ok") {
        if (out_err) *out_err = reply.get("message").as_str("pane.focus failed");
        return false;
    }
    return true;
}

bool DaemonClient::get_scrollback(const std::string& pane_id,
                                  ScrollbackResult& out_res,
                                  size_t max_bytes,
                                  std::string* out_err) {
    const uint64_t id = next_req_id_++;
    wh::Json reply;
    if (!rpc_call(make_pane_scrollback_req(id, pane_id, max_bytes), id, reply, 5000, out_err)) {
        return false;
    }
    if (reply.get("type").as_str() != "pane.scrollback.res") {
        if (out_err) *out_err = reply.get("message").as_str("pane.scrollback failed");
        return false;
    }
    out_res.pane_id = reply.get("pane_id").as_str();
    out_res.alive   = reply.get("alive").as_bool(false);
    out_res.pid     = static_cast<int>(reply.get("pid").as_int(-1));
    if (!base64_decode(reply.get("data_b64").as_str(), out_res.data)) {
        if (out_err) *out_err = "invalid base64 in scrollback response";
        return false;
    }
    return true;
}

bool DaemonClient::get_pane_screen(const std::string& pane_id,
                                   VtScreenSnapshot& out_snap,
                                   std::string* out_err) {
    out_snap = VtScreenSnapshot{};
    const uint64_t id = next_req_id_++;
    wh::Json reply;
    if (!rpc_call(make_pane_screen_req(id, pane_id), id, reply, 5000, out_err)) {
        return false;
    }
    if (reply.get("type").as_str() != "pane.screen.res") {
        if (out_err) *out_err = reply.get("message").as_str("pane.screen failed");
        return false;
    }
    out_snap.valid          = true;
    out_snap.pane_id        = reply.get("pane_id").as_str();
    out_snap.cols           = static_cast<int>(reply.get("cols").as_int(0));
    out_snap.rows           = static_cast<int>(reply.get("rows").as_int(0));
    out_snap.cursor_x       = static_cast<int>(reply.get("cursor_x").as_int(0));
    out_snap.cursor_y       = static_cast<int>(reply.get("cursor_y").as_int(0));
    out_snap.cursor_visible = reply.get("cursor_visible").as_bool(true);
    out_snap.alt_screen     = reply.get("alt_screen").as_bool(false);
    out_snap.plain_lines.clear();
    if (reply.has("lines") && reply.get("lines").is_array()) {
        for (const auto& item : reply.get("lines").as_arr()) {
            out_snap.plain_lines.push_back(item.as_str());
        }
    }
    return true;
}

bool DaemonClient::search_store(const std::string& query,
                                std::vector<wh::Json>& out_hits,
                                int limit,
                                std::string* out_err) {
    out_hits.clear();
    const uint64_t id = next_req_id_++;
    wh::Json reply;
    if (!rpc_call(make_store_search_req(id, query, limit), id, reply, 5000, out_err)) {
        return false;
    }
    if (reply.get("type").as_str() != "store.search.res") {
        if (out_err) *out_err = reply.get("message").as_str("store.search failed");
        return false;
    }
    if (reply.has("hits") && reply.get("hits").is_array()) {
        for (const auto& item : reply.get("hits").as_arr()) {
            out_hits.push_back(item);
        }
    }
    return true;
}

bool DaemonClient::get_status(StatusInfo& out_status, std::string* out_err) {
    const uint64_t id = next_req_id_++;
    wh::Json reply;
    if (!rpc_call(make_status_get(id), id, reply, 5000, out_err)) {
        return false;
    }
    if (reply.get("type").as_str() != "status.res") {
        if (out_err) *out_err = reply.get("message").as_str("status.get failed");
        return false;
    }
    out_status.daemon_pid = static_cast<int>(reply.get("daemon_pid").as_int(0));
    out_status.uptime_ms  = reply.get("uptime_ms").as_int(0);
    out_status.clients    = static_cast<uint32_t>(reply.get("clients").as_int(0));
    out_status.panes      = static_cast<uint32_t>(reply.get("panes").as_int(0));
    out_status.spaces_rev = static_cast<uint64_t>(reply.get("spaces_rev").as_int(0));
    out_status.rss_available = reply.get("rss_available").as_bool(false);
    out_status.daemon_rss_kib = reply.get("daemon_rss_kib").as_int(0);
    out_status.children_rss_kib = reply.get("children_rss_kib").as_int(0);
    out_status.rss_per_pane_kib = reply.get("rss_per_pane_kib").as_int(0);
    return true;
}

bool DaemonClient::detach(std::string* out_err) {
    const uint64_t id = next_req_id_++;
    wh::Json reply;
    const bool ok = rpc_call(make_detach(id), id, reply, 5000, out_err);
    disconnect();
    return ok && reply.get("type").as_str() == "ok";
}

bool DaemonClient::shutdown_daemon(std::string* out_err) {
    const uint64_t id = next_req_id_++;
    wh::Json reply;
    const bool ok = rpc_call(make_shutdown(id), id, reply, 5000, out_err);
    disconnect();
    return ok && reply.get("type").as_str() == "ok";
}

int DaemonClient::poll_events(int timeout_ms, const EventCallback& callback) {
    int delivered = 0;
    while (!pending_events_.empty()) {
        DaemonEvent ev = std::move(pending_events_.front());
        pending_events_.pop_front();
        if (callback) callback(ev);
        ++delivered;
    }

    if (sock_fd_ < 0) {
        return delivered > 0 ? delivered : -1;
    }

    // If we already delivered buffered events, do a non-blocking scoop (0 ms)
    const int wait_ms = delivered > 0 ? 0 : timeout_ms;
    struct pollfd pfd{};
    pfd.fd     = sock_fd_;
    pfd.events = POLLIN;
    int pr = ::poll(&pfd, 1, wait_ms);
    if (pr < 0) {
        if (errno == EINTR) return delivered;
        disconnect();
        return delivered > 0 ? delivered : -1;
    }
    if (pr == 0) {
        return delivered;
    }

    std::vector<wh::Json> msgs;
    bool eof = false;
    (void)read_available(msgs, eof, nullptr);
    for (const auto& m : msgs) {
        DaemonEvent ev = parse_event(m);
        if (callback) callback(ev);
        ++delivered;
    }
    if (eof && delivered == 0) return -1;
    return delivered;
}

} // namespace wh::daemon
