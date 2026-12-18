// MAKO Harness v4 — Native WarpGrid v1 Telemetry, Control & Advisor Client.
// Pure POSIX AF_INET + AF_UNIX sockets, zero external dependencies.

#include "warpgrid/telemetry_client.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mutex>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <algorithm>
#include <cctype>
#include <utility>

namespace wh::warpgrid {

namespace {

struct ParsedHttpUrl {
    std::string host;
    int         port = 80;
    std::string base_path; // "" or "/prefix" (no trailing slash)
};

bool parse_http_url(const std::string& raw_url, ParsedHttpUrl& out, std::string& err) {
    std::string u = raw_url;
    if (u.rfind("http://", 0) == 0) {
        u = u.substr(7);
    } else if (u.rfind("https://", 0) == 0) {
        err = "HTTPS is not supported directly by local WarpGrid client; use loopback http:// or AF_UNIX";
        return false;
    } else {
        err = "Invalid URL scheme (expected http://): " + raw_url;
        return false;
    }

    std::string authority;
    std::string path;
    const size_t slash = u.find('/');
    if (slash == std::string::npos) {
        authority = u;
    } else {
        authority = u.substr(0, slash);
        path = u.substr(slash);
    }

    if (authority.empty()) {
        err = "Missing host in URL: " + raw_url;
        return false;
    }

    // Strip trailing slashes from base path
    while (!path.empty() && path.back() == '/') {
        path.pop_back();
    }

    // Handle [IPv6]:port or host:port
    if (authority.front() == '[') {
        const size_t close_br = authority.find(']');
        if (close_br == std::string::npos) {
            err = "Malformed IPv6 host in URL: " + raw_url;
            return false;
        }
        out.host = authority.substr(1, close_br - 1);
        out.port = 80;
        if (close_br + 1 < authority.size() && authority[close_br + 1] == ':') {
            out.port = std::atoi(authority.substr(close_br + 2).c_str());
        }
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            out.host = authority.substr(0, colon);
            out.port = std::atoi(authority.substr(colon + 1).c_str());
        } else {
            out.host = authority;
            out.port = 80;
        }
    }

    if (out.host.empty() || out.port <= 0 || out.port > 65535) {
        err = "Invalid host/port in URL: " + raw_url;
        return false;
    }
    out.base_path = path;
    return true;
}

int64_t steady_now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

#ifdef _WIN32
using wg_sock_t = SOCKET;
constexpr wg_sock_t kInvalidWgSock = INVALID_SOCKET;

void ensure_wg_winsock() {
    static std::once_flag once;
    std::call_once(once, [] {
        WSADATA wsa{};
        (void)::WSAStartup(MAKEWORD(2, 2), &wsa);
    });
}

inline void close_wg_sock(wg_sock_t fd) {
    if (fd != INVALID_SOCKET) ::closesocket(fd);
}

bool set_nonblocking(wg_sock_t fd, bool nb) noexcept {
    u_long mode = nb ? 1u : 0u;
    return ::ioctlsocket(fd, FIONBIO, &mode) == 0;
}
#else
using wg_sock_t = int;
constexpr wg_sock_t kInvalidWgSock = -1;

inline void ensure_wg_winsock() {}

inline void close_wg_sock(wg_sock_t fd) {
    if (fd >= 0) ::close(fd);
}

bool set_nonblocking(wg_sock_t fd, bool nb) noexcept {
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    const int next = nb ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    return fcntl(fd, F_SETFL, next) == 0;
}
#endif

wg_sock_t connect_tcp_with_timeout(const std::string& host, int port, int timeout_ms, std::string& err) {
    ensure_wg_winsock();
    struct addrinfo hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = nullptr;
    const std::string port_str = std::to_string(port);
    const int gai = getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
    if (gai != 0 || !res) {
#ifdef _WIN32
        err = "DNS resolution failed for " + host + " (code " + std::to_string(gai) + ")";
#else
        err = std::string("DNS resolution failed for ") + host + ": " + gai_strerror(gai);
#endif
        return kInvalidWgSock;
    }

    wg_sock_t sock_fd = kInvalidWgSock;
    for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
#ifdef _WIN32
        wg_sock_t fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd == INVALID_SOCKET) continue;
        set_nonblocking(fd, true);
        int rc = ::connect(fd, p->ai_addr, static_cast<int>(p->ai_addrlen));
        if (rc == 0) {
            sock_fd = fd;
            break;
        }
        const int werr = ::WSAGetLastError();
        if (werr == WSAEWOULDBLOCK || werr == WSAEINPROGRESS) {
            WSAPOLLFD pfd{};
            pfd.fd     = fd;
            pfd.events = POLLWRNORM;
            const int prc = ::WSAPoll(&pfd, 1, timeout_ms);
            if (prc > 0) {
                int so_err = 0;
                int len = sizeof(so_err);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &len) == 0 &&
                    so_err == 0 && !(pfd.revents & POLLERR)) {
                    sock_fd = fd;
                    break;
                }
                err = "TCP connect failed (WSA " + std::to_string(so_err ? so_err : WSAECONNREFUSED) + ")";
            } else if (prc == 0) {
                err = "TCP connect timed out";
            } else {
                err = "WSAPoll() error during connect (WSA " + std::to_string(::WSAGetLastError()) + ")";
            }
        } else {
            err = "TCP connect error (WSA " + std::to_string(werr) + ")";
        }
        close_wg_sock(fd);
#else
        int fd = ::socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC, p->ai_protocol);
        if (fd < 0) continue;

        set_nonblocking(fd, true);
        int rc = ::connect(fd, p->ai_addr, p->ai_addrlen);
        if (rc == 0) {
            sock_fd = fd;
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd{};
            pfd.fd     = fd;
            pfd.events = POLLOUT;
            const int prc = ::poll(&pfd, 1, timeout_ms);
            if (prc > 0) {
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                    sock_fd = fd;
                    break;
                }
                err = std::string("TCP connect failed: ") + std::strerror(so_err);
            } else if (prc == 0) {
                err = "TCP connect timed out";
            } else {
                err = std::string("poll() error during connect: ") + std::strerror(errno);
            }
        } else {
            err = std::string("TCP connect error: ") + std::strerror(errno);
        }
        ::close(fd);
#endif
    }

    freeaddrinfo(res);
    if (sock_fd == kInvalidWgSock && err.empty()) {
        err = "Failed to connect to " + host + ":" + port_str;
    }
    return sock_fd;
}

wg_sock_t connect_unix_with_timeout(const std::string& sock_path, int timeout_ms, std::string& err) {
#ifdef _WIN32
    (void)sock_path;
    (void)timeout_ms;
    err = "AF_UNIX sockets are not supported on Windows";
    return kInvalidWgSock;
#else
    if (sock_path.size() >= sizeof(sockaddr_un::sun_path)) {
        err = "AF_UNIX socket path too long";
        return -1;
    }

    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        err = std::string("AF_UNIX socket() failed: ") + std::strerror(errno);
        return -1;
    }

    set_nonblocking(fd, true);
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);

    int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    if (rc < 0) {
        if (errno == EINPROGRESS || errno == EAGAIN) {
            struct pollfd pfd{};
            pfd.fd     = fd;
            pfd.events = POLLOUT;
            const int prc = ::poll(&pfd, 1, timeout_ms);
            int so_err = 0;
            socklen_t len = sizeof(so_err);
            if (prc <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) != 0 || so_err != 0) {
                err = (prc == 0) ? "AF_UNIX connect timed out"
                                 : (std::string("AF_UNIX connect failed: ") + std::strerror(so_err ? so_err : errno));
                ::close(fd);
                return -1;
            }
        } else {
            err = std::string("AF_UNIX connect failed: ") + std::strerror(errno);
            ::close(fd);
            return -1;
        }
    }

#ifdef SO_PEERCRED
    struct ucred cred{};
    socklen_t cred_len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) == 0) {
        if (cred.uid != geteuid()) {
            err = "AF_UNIX peer UID mismatch (expected current user UID)";
            ::close(fd);
            return -1;
        }
    }
#endif

    return fd;
#endif
}

bool send_all_timeout(wg_sock_t fd, std::string_view data, int timeout_ms, std::string& err) {
    const int64_t deadline = steady_now_ms() + timeout_ms;
    size_t sent = 0;
    while (sent < data.size()) {
        const int64_t rem = deadline - steady_now_ms();
        if (rem <= 0) {
            err = "Socket write timed out";
            return false;
        }
#ifdef _WIN32
        WSAPOLLFD pfd{};
        pfd.fd     = fd;
        pfd.events = POLLWRNORM;
        const int prc = ::WSAPoll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 1000)));
        if (prc < 0) {
            err = "WSAPoll() write error (WSA " + std::to_string(::WSAGetLastError()) + ")";
            return false;
        }
        if (prc == 0) continue;

        const int chunk = static_cast<int>(std::min<size_t>(data.size() - sent, 65536u));
        const int n = ::send(fd, data.data() + sent, chunk, 0);
        if (n == SOCKET_ERROR) {
            const int werr = ::WSAGetLastError();
            if (werr == WSAEINTR || werr == WSAEWOULDBLOCK) continue;
            err = "send() failed (WSA " + std::to_string(werr) + ")";
            return false;
        }
        if (n == 0) {
            err = "Peer closed connection during send";
            return false;
        }
        sent += static_cast<size_t>(n);
#else
        struct pollfd pfd{};
        pfd.fd     = fd;
        pfd.events = POLLOUT;
        const int prc = ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 1000)));
        if (prc < 0) {
            if (errno == EINTR) continue;
            err = std::string("poll() write error: ") + std::strerror(errno);
            return false;
        }
        if (prc == 0) continue;

        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            err = std::string("send() failed: ") + std::strerror(errno);
            return false;
        }
        if (n == 0) {
            err = "Peer closed connection during send";
            return false;
        }
        sent += static_cast<size_t>(n);
#endif
    }
    return true;
}

std::string to_lower_ascii(std::string_view sv) {
    std::string s(sv);
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trim_ascii(std::string_view sv) {
    size_t a = 0;
    while (a < sv.size() && std::isspace(static_cast<unsigned char>(sv[a]))) ++a;
    size_t b = sv.size();
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1]))) --b;
    return std::string(sv.substr(a, b - a));
}

struct HttpHeaderInfo {
    int     status_code    = 0;
    int64_t content_length = -1;
    bool    chunked        = false;
};

bool parse_http_headers(std::string_view hdr_block, HttpHeaderInfo& out, std::string& err) {
    const size_t first_eol = hdr_block.find("\r\n");
    const std::string_view status_line =
        (first_eol == std::string_view::npos) ? hdr_block : hdr_block.substr(0, first_eol);

    const size_t sp1 = status_line.find(' ');
    if (sp1 == std::string_view::npos) {
        err = "Malformed HTTP status line";
        return false;
    }
    out.status_code = std::atoi(std::string(status_line.substr(sp1 + 1)).c_str());
    if (out.status_code <= 0) {
        err = "Invalid HTTP status code";
        return false;
    }

    size_t pos = (first_eol == std::string_view::npos) ? hdr_block.size() : first_eol + 2;
    while (pos < hdr_block.size()) {
        size_t eol = hdr_block.find("\r\n", pos);
        if (eol == std::string_view::npos) eol = hdr_block.size();
        const std::string_view line = hdr_block.substr(pos, eol - pos);
        pos = (eol + 2 <= hdr_block.size()) ? eol + 2 : hdr_block.size();

        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        const std::string key = to_lower_ascii(trim_ascii(line.substr(0, colon)));
        const std::string val = trim_ascii(line.substr(colon + 1));

        if (key == "content-length") {
            out.content_length = std::strtoll(val.c_str(), nullptr, 10);
        } else if (key == "transfer-encoding") {
            if (to_lower_ascii(val).find("chunked") != std::string::npos) {
                out.chunked = true;
            }
        }
    }
    return true;
}

// Incremental HTTP chunked transfer decoder.
class ChunkedDecoder {
public:
    // Feeds encoded chunk bytes; appends decoded payload to `out`.
    // Returns true once final zero-size chunk has been consumed.
    bool feed(std::string_view in, std::string& out, bool& error) {
        buf_.append(in.data(), in.size());
        while (true) {
            if (state_ == State::SizeLine) {
                const size_t eol = buf_.find("\r\n");
                if (eol == std::string::npos) return false;
                std::string size_str = buf_.substr(0, eol);
                const size_t semi = size_str.find(';');
                if (semi != std::string::npos) size_str.resize(semi);
                size_str = trim_ascii(size_str);
                char* endp = nullptr;
                const unsigned long long sz = std::strtoull(size_str.c_str(), &endp, 16);
                if (size_str.empty() || !endp || *endp != '\0') {
                    error = true;
                    return false;
                }
                buf_.erase(0, eol + 2);
                remaining_ = static_cast<size_t>(sz);
                if (remaining_ == 0) {
                    state_ = State::Done;
                    return true;
                }
                state_ = State::Payload;
            } else if (state_ == State::Payload) {
                if (buf_.empty()) return false;
                const size_t take = std::min(remaining_, buf_.size());
                out.append(buf_.data(), take);
                buf_.erase(0, take);
                remaining_ -= take;
                if (remaining_ == 0) {
                    state_ = State::PayloadCrlf;
                }
            } else if (state_ == State::PayloadCrlf) {
                if (buf_.size() < 2) return false;
                if (buf_[0] == '\r' && buf_[1] == '\n') {
                    buf_.erase(0, 2);
                    state_ = State::SizeLine;
                } else {
                    error = true;
                    return false;
                }
            } else {
                return true;
            }
        }
    }

private:
    enum class State : uint8_t { SizeLine, Payload, PayloadCrlf, Done };
    State       state_     = State::SizeLine;
    size_t      remaining_ = 0;
    std::string buf_;
};

struct RawHttpReply {
    int         status_code = 0;
    std::string body;
};

bool read_http_reply(wg_sock_t fd, int timeout_ms, RawHttpReply& out, std::string& err) {
    const int64_t deadline = steady_now_ms() + timeout_ms;
    std::string raw;
    raw.reserve(2048);

    bool headers_done = false;
    HttpHeaderInfo hdr{};
    ChunkedDecoder chunker;
    std::string decoded_body;

    char tmp[4096];
    while (true) {
        const int64_t rem = deadline - steady_now_ms();
        if (rem <= 0) {
            err = "HTTP response timed out";
            return false;
        }
#ifdef _WIN32
        WSAPOLLFD pfd{};
        pfd.fd     = fd;
        pfd.events = POLLRDNORM;
        const int prc = ::WSAPoll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 1000)));
        if (prc < 0) {
            err = "WSAPoll() read error (WSA " + std::to_string(::WSAGetLastError()) + ")";
            return false;
        }
        if (prc == 0) continue;

        const int nr = ::recv(fd, tmp, static_cast<int>(sizeof(tmp)), 0);
        if (nr == SOCKET_ERROR) {
            const int werr = ::WSAGetLastError();
            if (werr == WSAEINTR || werr == WSAEWOULDBLOCK) continue;
            err = "recv() failed (WSA " + std::to_string(werr) + ")";
            return false;
        }
        const ssize_t n = static_cast<ssize_t>(nr);
#else
        struct pollfd pfd{};
        pfd.fd     = fd;
        pfd.events = POLLIN;
        const int prc = ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 1000)));
        if (prc < 0) {
            if (errno == EINTR) continue;
            err = std::string("poll() read error: ") + std::strerror(errno);
            return false;
        }
        if (prc == 0) continue;

        const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            err = std::string("recv() failed: ") + std::strerror(errno);
            return false;
        }
#endif

        if (n == 0) {
            if (!headers_done) {
                err = "Connection closed before HTTP headers completed";
                return false;
            }
            if (!hdr.chunked) {
                out.status_code = hdr.status_code;
                out.body = std::move(raw);
                return true;
            }
            out.status_code = hdr.status_code;
            out.body = std::move(decoded_body);
            return true;
        }

        if (!headers_done) {
            raw.append(tmp, static_cast<size_t>(n));
            const size_t sep = raw.find("\r\n\r\n");
            if (sep != std::string::npos) {
                if (!parse_http_headers(std::string_view(raw).substr(0, sep), hdr, err)) {
                    return false;
                }
                headers_done = true;
                std::string leftover = raw.substr(sep + 4);
                raw.clear();

                if (hdr.chunked) {
                    bool cerr = false;
                    const bool done = chunker.feed(leftover, decoded_body, cerr);
                    if (cerr) {
                        err = "Malformed chunked HTTP response";
                        return false;
                    }
                    if (done) {
                        out.status_code = hdr.status_code;
                        out.body = std::move(decoded_body);
                        return true;
                    }
                } else {
                    raw = std::move(leftover);
                    if (hdr.content_length >= 0 &&
                        static_cast<int64_t>(raw.size()) >= hdr.content_length) {
                        raw.resize(static_cast<size_t>(hdr.content_length));
                        out.status_code = hdr.status_code;
                        out.body = std::move(raw);
                        return true;
                    }
                }
            }
        } else {
            if (hdr.chunked) {
                bool cerr = false;
                const bool done = chunker.feed(std::string_view(tmp, static_cast<size_t>(n)),
                                               decoded_body, cerr);
                if (cerr) {
                    err = "Malformed chunked HTTP response";
                    return false;
                }
                if (done) {
                    out.status_code = hdr.status_code;
                    out.body = std::move(decoded_body);
                    return true;
                }
            } else {
                raw.append(tmp, static_cast<size_t>(n));
                if (hdr.content_length >= 0 &&
                    static_cast<int64_t>(raw.size()) >= hdr.content_length) {
                    raw.resize(static_cast<size_t>(hdr.content_length));
                    out.status_code = hdr.status_code;
                    out.body = std::move(raw);
                    return true;
                }
            }
        }
    }
}

bool is_safe_job_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 128) return false;
    for (char ch : id) {
        const bool ok = std::isalnum(static_cast<unsigned char>(ch)) ||
                        ch == '-' || ch == '_' || ch == '.';
        if (!ok) return false;
    }
    return true;
}

bool is_safe_event_id(std::string_view id) noexcept {
    for (char ch : id) {
        if (ch == '\r' || ch == '\n' || ch == '\0') return false;
    }
    return true;
}

bool is_loopback_host(std::string_view host_in) noexcept {
    std::string h;
    h.reserve(host_in.size());
    for (char c : host_in) {
        if (c == '[' || c == ']') continue;
        h.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (h.empty()) return false;
    if (h == "localhost") return true;
    struct in_addr v4{};
    if (::inet_pton(AF_INET, h.c_str(), &v4) == 1) {
        return (ntohl(v4.s_addr) & 0xFF000000u) == 0x7F000000u;
    }
    struct in6_addr v6{};
    if (::inet_pton(AF_INET6, h.c_str(), &v6) == 1) {
        if (IN6_IS_ADDR_LOOPBACK(&v6)) return true;
        if (IN6_IS_ADDR_V4MAPPED(&v6) && v6.s6_addr[12] == 127) return true;
    }
    return false;
}

bool is_nonempty_token(std::string_view token) noexcept {
    if (token.empty()) return false;
    bool has_visible = false;
    for (char ch : token) {
        if (ch == '\r' || ch == '\n') return false;
        if (!std::isspace(static_cast<unsigned char>(ch))) {
            has_visible = true;
        }
    }
    return has_visible;
}

uint64_t json_u64(const wh::Json& j, const char* key, uint64_t def = 0) {
    if (!j.has(key)) return def;
    const wh::Json& v = j.get(key);
    if (!v.is_number()) return def;
    const double d = v.as_num(0.0);
    return (d < 0.0) ? 0u : static_cast<uint64_t>(d);
}

float json_f32(const wh::Json& j, const char* key, float def = 0.0f) {
    if (!j.has(key)) return def;
    const wh::Json& v = j.get(key);
    return v.is_number() ? static_cast<float>(v.as_num(def)) : def;
}

} // namespace

// ---------------------------------------------------------------------------
// WarpGrid v1 Snapshot Parser
// ---------------------------------------------------------------------------

bool parse_warpgrid_snapshot(const wh::Json& j, WarpGridSnapshot& out, std::string* err) {
    if (!j.is_object()) {
        if (err) *err = "WarpGrid snapshot payload must be a JSON object";
        return false;
    }

    const bool has_nested_spec15a =
        (j.has("kv_cache") && j.get("kv_cache").is_object()) ||
        (j.has("latency") && j.get("latency").is_object()) ||
        (j.has("runtime_profile") && j.get("runtime_profile").is_object());

    int ver = kWarpGridSchemaVersion;
    if (j.has("schema_version")) {
        if (!j.get("schema_version").is_number()) {
            if (err) *err = "Invalid WarpGrid field 'schema_version' (expected integer)";
            return false;
        }
        ver = static_cast<int>(j.get("schema_version").as_int(-1));
        if (ver != kWarpGridSchemaVersion) {
            if (err) {
                *err = "Unsupported WarpGrid schema_version " + std::to_string(ver) +
                       " (expected " + std::to_string(kWarpGridSchemaVersion) + ")";
            }
            return false;
        }
    } else if (!has_nested_spec15a) {
        if (err) *err = "Missing required WarpGrid field 'schema_version'";
        return false;
    }

    WarpGridSnapshot s{};
    s.schema_version        = ver;
    s.event_id              = j.has("event_id") ? j.get("event_id").as_str("") : "";
    if (!is_safe_event_id(s.event_id)) {
        if (err) *err = "Invalid WarpGrid event_id containing CR/LF/NUL";
        return false;
    }

    // Flat WarpGrid v1 keys
    s.model_name             = j.has("model") ? j.get("model").as_str("")
                                              : (j.has("model_name") ? j.get("model_name").as_str("") : "");
    s.backend                = j.has("backend") ? j.get("backend").as_str("") : "";
    s.uptime_s               = (j.has("uptime_s") && j.get("uptime_s").is_number())
                                   ? std::max(0.0, j.get("uptime_s").as_num(0.0))
                                   : 0.0;
    s.max_slots              = static_cast<uint32_t>(json_u64(j, "max_slots", 0));
    s.max_seq_len            = json_u64(j, "max_seq_len", 0);
    s.kv_blocks_used         = json_u64(j, "kv_blocks_used", 0);
    s.kv_blocks_total        = json_u64(j, "kv_blocks_total", 0);
    s.prefix_cache_hit_rate  = json_f32(j, "prefix_cache_hit_rate", 0.0f);
    s.has_vram_tier_hit_rate = j.has("vram_tier_hit_rate");
    s.vram_tier_hit_rate     = json_f32(j, "vram_tier_hit_rate", 0.0f);
    s.ram_tier_hit_rate      = json_f32(j, "ram_tier_hit_rate", 0.0f);
    s.nvme_reads             = json_u64(j, "nvme_reads", 0);
    s.ttft_ms_p50            = json_f32(j, "ttft_ms_p50", 0.0f);
    s.ttft_ms_p95            = json_f32(j, "ttft_ms_p95", 0.0f);
    s.decode_tps             = json_f32(j, "decode_tps", 0.0f);
    s.avg_decode_tps         = s.decode_tps;
    s.prefill_tps            = json_f32(j, "prefill_tps", 0.0f);
    s.prompt_tokens_total    = json_u64(j, "prompt_tokens_total", 0);
    s.generated_tokens_total = json_u64(j, "generated_tokens_total", 0);
    s.cached_tokens_total    = json_u64(j, "cached_tokens_total", 0);
    s.spec_accept_rate       = json_f32(j, "spec_accept_rate", 0.0f);
    s.loop_stop_events       = json_u64(j, "loop_stop_events", 0);
    s.gpu_temp_c             = json_f32(j, "gpu_temp_c", 0.0f);
    s.has_separate_vram_used = j.has("vram_used_mib");
    s.vram_used_mib          = json_u64(j, "vram_used_mib", 0);
    s.vram_total_mib         = json_u64(j, "vram_total_mib", 0);
    s.tc_dtype               = j.has("tc_dtype") ? j.get("tc_dtype").as_str("") : "";
    s.moe_tc_dtype           = j.has("moe_tc_dtype") ? j.get("moe_tc_dtype").as_str("") : "";
    s.online                 = j.has("online") ? j.get("online").as_bool(true) : true;

    // Nested WarpGrid SPEC-15A live /status keys
    if (j.has("kv_cache") && j.get("kv_cache").is_object()) {
        const wh::Json& kv = j.get("kv_cache");
        if (kv.has("blocks_used"))        s.kv_blocks_used     = json_u64(kv, "blocks_used", s.kv_blocks_used);
        if (kv.has("blocks_total"))       s.kv_blocks_total    = json_u64(kv, "blocks_total", s.kv_blocks_total);
        if (kv.has("utilization_pct") && kv.get("utilization_pct").is_number()) {
            s.kv_utilization_pct = static_cast<float>(std::clamp(kv.get("utilization_pct").as_num(0.0), 0.0, 100.0));
        }
        if (kv.has("vram_tier_hit_rate")) {
            s.has_vram_tier_hit_rate = true;
            s.vram_tier_hit_rate = json_f32(kv, "vram_tier_hit_rate", s.vram_tier_hit_rate);
        }
        if (kv.has("ram_tier_hit_rate"))  s.ram_tier_hit_rate  = json_f32(kv, "ram_tier_hit_rate", s.ram_tier_hit_rate);
        if (kv.has("nvme_reads"))         s.nvme_reads         = json_u64(kv, "nvme_reads", s.nvme_reads);
    }

    if (j.has("latency") && j.get("latency").is_object()) {
        const wh::Json& lat = j.get("latency");
        const float live_tps = json_f32(lat, "live_tok_per_sec", 0.0f);
        s.live_decode_tps    = live_tps;
        const float dec_tps  = lat.has("decode_tok_per_sec")
                                   ? json_f32(lat, "decode_tok_per_sec", 0.0f)
                                   : json_f32(lat, "decode_tok_s", 0.0f);
        if (dec_tps > 0.0f) {
            s.avg_decode_tps = dec_tps;
        }
        if (live_tps > 0.0f) {
            s.decode_tps = live_tps;
        } else if (dec_tps > 0.0f) {
            s.decode_tps = dec_tps;
        }
        if (lat.has("prefill_tok_per_sec")) {
            s.prefill_tps = json_f32(lat, "prefill_tok_per_sec", s.prefill_tps);
        } else if (lat.has("prefill_tok_s")) {
            s.prefill_tps = json_f32(lat, "prefill_tok_s", s.prefill_tps);
        }
        if (lat.has("ttft_p50_ms")) {
            s.ttft_ms_p50 = json_f32(lat, "ttft_p50_ms", s.ttft_ms_p50);
        } else if (lat.has("ttft_ms_p50")) {
            s.ttft_ms_p50 = json_f32(lat, "ttft_ms_p50", s.ttft_ms_p50);
        }
        if (lat.has("ttft_p95_ms")) {
            s.ttft_ms_p95 = json_f32(lat, "ttft_p95_ms", s.ttft_ms_p95);
        } else if (lat.has("ttft_ms_p95")) {
            s.ttft_ms_p95 = json_f32(lat, "ttft_ms_p95", s.ttft_ms_p95);
        }
    }

    if (j.has("tokens") && j.get("tokens").is_object()) {
        const wh::Json& tok = j.get("tokens");
        if (tok.has("prompt_total"))    s.prompt_tokens_total    = json_u64(tok, "prompt_total", s.prompt_tokens_total);
        if (tok.has("generated_total")) s.generated_tokens_total = json_u64(tok, "generated_total", s.generated_tokens_total);
        if (tok.has("cached_total"))    s.cached_tokens_total    = json_u64(tok, "cached_total", s.cached_tokens_total);
        if (tok.has("cache_hit_ratio")) {
            s.prefix_cache_hit_rate = json_f32(tok, "cache_hit_ratio", s.prefix_cache_hit_rate);
        } else if (tok.has("prefix_cache_hit_rate")) {
            s.prefix_cache_hit_rate = json_f32(tok, "prefix_cache_hit_rate", s.prefix_cache_hit_rate);
        } else if (s.prefix_cache_hit_rate == 0.0f && s.prompt_tokens_total > 0 && s.cached_tokens_total > 0) {
            s.prefix_cache_hit_rate = static_cast<float>(
                static_cast<double>(s.cached_tokens_total) / static_cast<double>(s.prompt_tokens_total));
        }
    }

    if (j.has("requests") && j.get("requests").is_object()) {
        const wh::Json& req = j.get("requests");
        s.requests_active    = json_u64(req, "active", s.requests_active);
        s.requests_pending   = json_u64(req, "pending", s.requests_pending);
        s.requests_total     = json_u64(req, "total", s.requests_total);
        s.requests_error     = json_u64(req, "error", s.requests_error);
        s.requests_cancelled = json_u64(req, "cancelled", s.requests_cancelled);
    }

    if (j.has("recent_requests") && j.get("recent_requests").is_array() &&
        !j.get("recent_requests").as_arr().empty() &&
        j.get("recent_requests").as_arr()[0].is_object()) {
        const wh::Json& r0 = j.get("recent_requests").as_arr()[0];
        s.last_prompt_tokens     = json_u64(r0, "prompt_tokens", 0);
        s.last_completion_tokens = json_u64(r0, "completion_tokens", 0);
        s.last_cached_tokens     = json_u64(r0, "cached_tokens", 0);
        s.last_ttft_ms           = json_f32(r0, "ttft_ms", 0.0f);
        if (s.prefill_tps <= 0.0f && s.last_ttft_ms > 0.0f && s.last_prompt_tokens > 0) {
            const uint64_t uncached = (s.last_prompt_tokens > s.last_cached_tokens)
                                          ? (s.last_prompt_tokens - s.last_cached_tokens)
                                          : s.last_prompt_tokens;
            s.prefill_tps = static_cast<float>(
                static_cast<double>(uncached) / (static_cast<double>(s.last_ttft_ms) / 1000.0));
        }
    }

    if (j.has("host_memory") && j.get("host_memory").is_object()) {
        const wh::Json& hm = j.get("host_memory");
        s.host_mem_avail_mib = json_u64(hm, "available_mib", s.host_mem_avail_mib);
        s.host_mem_total_mib = json_u64(hm, "total_mib", s.host_mem_total_mib);
    }

    if (j.has("runtime_profile") && j.get("runtime_profile").is_object()) {
        const wh::Json& rp = j.get("runtime_profile");
        if (rp.has("gpu_name") && rp.get("gpu_name").is_string()) {
            s.gpu_name = rp.get("gpu_name").as_str("");
        }
        if (rp.has("vram_total_mib")) {
            s.vram_total_mib = json_u64(rp, "vram_total_mib", s.vram_total_mib);
        }
        if (rp.has("vram_used_mib")) {
            s.has_separate_vram_used = true;
            s.vram_used_mib = json_u64(rp, "vram_used_mib", s.vram_used_mib);
        } else if (s.vram_used_mib == 0 && rp.has("vram_total_mib")) {
            s.vram_used_mib = json_u64(rp, "vram_total_mib", 0);
        }
        if (s.tc_dtype.empty() && rp.has("weight_format") && rp.get("weight_format").is_string()) {
            s.tc_dtype = rp.get("weight_format").as_str("");
        }
        if (s.moe_tc_dtype.empty() && rp.has("moe_tc_dtype") && rp.get("moe_tc_dtype").is_string()) {
            s.moe_tc_dtype = rp.get("moe_tc_dtype").as_str("");
        }
        if (rp.has("gpu_temp_c")) {
            s.gpu_temp_c = json_f32(rp, "gpu_temp_c", s.gpu_temp_c);
        }
        if (rp.has("kv_format") && rp.get("kv_format").is_string()) {
            s.kv_format = rp.get("kv_format").as_str("");
        }
        if (rp.has("kv_compression_ratio")) {
            s.kv_compression_ratio = json_f32(rp, "kv_compression_ratio", s.kv_compression_ratio);
        }
        if (rp.has("kv_bytes_per_token")) {
            s.kv_bytes_per_token = static_cast<uint32_t>(json_u64(rp, "kv_bytes_per_token", s.kv_bytes_per_token));
        }
        if (rp.has("kv_total_mib")) {
            s.kv_total_mib = static_cast<uint32_t>(json_u64(rp, "kv_total_mib", s.kv_total_mib));
        }
        if (rp.has("prefix_snapshots")) {
            s.prefix_snapshots = static_cast<uint32_t>(json_u64(rp, "prefix_snapshots", s.prefix_snapshots));
        }
        if (rp.has("ssd_cache_enabled") && rp.get("ssd_cache_enabled").is_bool()) {
            s.ssd_cache_enabled = rp.get("ssd_cache_enabled").as_bool(false);
        }
        if (rp.has("ssd_cache_dirs")) {
            s.ssd_cache_dirs = static_cast<uint32_t>(json_u64(rp, "ssd_cache_dirs", s.ssd_cache_dirs));
        }
        if (rp.has("low_mem") && rp.get("low_mem").is_bool()) {
            s.low_mem = rp.get("low_mem").as_bool(false);
        }
        if (rp.has("unified_memory") && rp.get("unified_memory").is_bool()) {
            s.unified_memory = rp.get("unified_memory").as_bool(false);
        }
    }

    if (j.has("slots") && j.get("slots").is_array() && !j.get("slots").as_arr().empty() &&
        j.get("slots").as_arr()[0].is_object()) {
        const wh::Json& sl0 = j.get("slots").as_arr()[0];
        s.slot_active    = sl0.get("active").as_bool(false);
        s.slot_pos       = json_u64(sl0, "pos", 0);
        s.slot_generated = json_u64(sl0, "generated", 0);
        s.slot_parse_mode     = sl0.get("parse_mode").as_str();
        s.slot_tool_buf_bytes = json_u64(sl0, "tool_buf_bytes", 0);
        s.slot_cached_tokens  = json_u64(sl0, "cached_tokens", 0);
        if (s.max_slots == 0) {
            s.max_slots = static_cast<uint32_t>(j.get("slots").as_arr().size());
        }
        if (s.requests_active == 0 && s.slot_active) {
            s.requests_active = 1;
        }
    }

    out = std::move(s);
    return true;
}

bool parse_warpgrid_snapshot_json(const std::string& json_text, WarpGridSnapshot& out,
                                  std::string* err) {
    wh::Json j;
    if (!wh::Json::try_parse(json_text, j)) {
        if (err) *err = "Invalid JSON in WarpGrid telemetry payload";
        return false;
    }
    return parse_warpgrid_snapshot(j, out, err);
}

// ---------------------------------------------------------------------------
// SseTelemetryParser
// ---------------------------------------------------------------------------

void SseTelemetryParser::feed(std::string_view chunk, const EventHandler& on_event) {
    for (char ch : chunk) {
        if (ch == '\n') {
            if (!line_buf_.empty() && line_buf_.back() == '\r') {
                line_buf_.pop_back();
            }
            process_line(line_buf_, on_event);
            line_buf_.clear();
        } else {
            line_buf_.push_back(ch);
        }
    }
}

void SseTelemetryParser::flush(const EventHandler& on_event) {
    if (!line_buf_.empty()) {
        if (line_buf_.back() == '\r') line_buf_.pop_back();
        process_line(line_buf_, on_event);
        line_buf_.clear();
    }
    if (has_data_) {
        dispatch_event(on_event);
    }
}

void SseTelemetryParser::reset() {
    line_buf_.clear();
    cur_event_.clear();
    cur_data_.clear();
    cur_id_.clear();
    has_id_       = false;
    has_data_     = false;
    cur_retry_ms_ = -1;
}

void SseTelemetryParser::process_line(std::string_view line, const EventHandler& on_event) {
    if (line.empty()) {
        dispatch_event(on_event);
        return;
    }
    if (line[0] == ':') {
        // SSE comment / heartbeat
        return;
    }

    std::string_view field;
    std::string_view value;
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) {
        field = line;
        value = {};
    } else {
        field = line.substr(0, colon);
        value = line.substr(colon + 1);
        if (!value.empty() && value[0] == ' ') {
            value.remove_prefix(1);
        }
    }

    if (field == "data") {
        if (has_data_) cur_data_.push_back('\n');
        cur_data_.append(value.data(), value.size());
        has_data_ = true;
    } else if (field == "event") {
        cur_event_.assign(value.data(), value.size());
    } else if (field == "id") {
        if (is_safe_event_id(value)) {
            cur_id_.assign(value.data(), value.size());
            has_id_ = true;
        }
    } else if (field == "retry") {
        if (!value.empty()) {
            bool all_digits = true;
            for (char c : value) {
                if (!std::isdigit(static_cast<unsigned char>(c))) {
                    all_digits = false;
                    break;
                }
            }
            if (all_digits) {
                cur_retry_ms_ = std::atoi(std::string(value).c_str());
            }
        }
    }
}

void SseTelemetryParser::dispatch_event(const EventHandler& on_event) {
    if (has_id_) {
        last_event_id_ = cur_id_;
    }
    if (!has_data_) {
        cur_event_.clear();
        cur_id_.clear();
        has_id_       = false;
        cur_retry_ms_ = -1;
        return;
    }

    SseEvent ev;
    ev.id       = last_event_id_;
    ev.event    = cur_event_.empty() ? "message" : std::move(cur_event_);
    ev.data     = std::move(cur_data_);
    ev.retry_ms = cur_retry_ms_;

    cur_event_.clear();
    cur_data_.clear();
    cur_id_.clear();
    has_id_       = false;
    has_data_     = false;
    cur_retry_ms_ = -1;

    if (on_event) {
        on_event(std::move(ev));
    }
}

// ---------------------------------------------------------------------------
// TelemetryDropBuffer
// ---------------------------------------------------------------------------

TelemetryDropBuffer::TelemetryDropBuffer(size_t capacity)
    : capacity_(std::max<size_t>(1, capacity))
    , ring_(capacity_) {}

bool TelemetryDropBuffer::push(WarpGridSnapshot snap) {
    std::lock_guard<std::mutex> lk(mu_);
    latest_     = snap;
    has_latest_ = true;
    ++total_pushed_;

    bool dropped_old = false;
    if (count_ == capacity_) {
        // Overwrite oldest slot and advance head_ (never blocks!)
        ring_[head_] = std::move(snap);
        head_        = (head_ + 1) % capacity_;
        ++dropped_;
        dropped_old  = true;
    } else {
        const size_t tail = (head_ + count_) % capacity_;
        ring_[tail] = std::move(snap);
        ++count_;
    }
    return dropped_old;
}

bool TelemetryDropBuffer::try_pop(WarpGridSnapshot& out) {
    std::lock_guard<std::mutex> lk(mu_);
    if (count_ == 0) return false;
    out   = std::move(ring_[head_]);
    head_ = (head_ + 1) % capacity_;
    --count_;
    return true;
}

bool TelemetryDropBuffer::latest(WarpGridSnapshot& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!has_latest_) return false;
    out = latest_;
    return true;
}

size_t TelemetryDropBuffer::size() const {
    std::lock_guard<std::mutex> lk(mu_);
    return count_;
}

size_t TelemetryDropBuffer::capacity() const {
    std::lock_guard<std::mutex> lk(mu_);
    return capacity_;
}

uint64_t TelemetryDropBuffer::dropped_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return dropped_;
}

uint64_t TelemetryDropBuffer::total_pushed() const {
    std::lock_guard<std::mutex> lk(mu_);
    return total_pushed_;
}

void TelemetryDropBuffer::clear() {
    std::lock_guard<std::mutex> lk(mu_);
    head_  = 0;
    count_ = 0;
}

void TelemetryDropBuffer::reset_capacity(size_t new_capacity) {
    std::lock_guard<std::mutex> lk(mu_);
    capacity_     = std::max<size_t>(1, new_capacity);
    ring_.assign(capacity_, WarpGridSnapshot{});
    head_         = 0;
    count_        = 0;
    dropped_      = 0;
    total_pushed_ = 0;
    has_latest_   = false;
}

// ---------------------------------------------------------------------------
// WarpGridTelemetryClient
// ---------------------------------------------------------------------------

WarpGridTelemetryClient::WarpGridTelemetryClient(size_t buffer_capacity)
    : buffer_(buffer_capacity) {}

WarpGridTelemetryClient::~WarpGridTelemetryClient() {
    stop_stream();
}

bool WarpGridTelemetryClient::fetch_status(const std::string& base_url,
                                           WarpGridSnapshot& out_snap,
                                           std::string& err,
                                           int timeout_ms,
                                           const std::string& bearer_token) const {
    out_snap        = WarpGridSnapshot{};
    out_snap.online = false;
    err.clear();

    ParsedHttpUrl url;
    if (!parse_http_url(base_url, url, err)) {
        return false;
    }
    if (is_nonempty_token(bearer_token) && !is_loopback_host(url.host)) {
        err = "Refused sending Bearer token over plaintext http:// to non-loopback host: " + url.host;
        return false;
    }

    wg_sock_t fd = connect_tcp_with_timeout(url.host, url.port, timeout_ms, err);
    if (fd == kInvalidWgSock) {
        return false;
    }

    const std::string path = url.base_path + "/status";
    std::string req;
    req.reserve(256);
    req += "GET " + path + " HTTP/1.1\r\n";
    req += "Host: " + url.host + ":" + std::to_string(url.port) + "\r\n";
    req += "Accept: application/json\r\n";
    if (is_nonempty_token(bearer_token)) {
        req += "Authorization: Bearer " + bearer_token + "\r\n";
    }
    req += "Connection: close\r\n\r\n";

    if (!send_all_timeout(fd, req, timeout_ms, err)) {
        close_wg_sock(fd);
        return false;
    }

    RawHttpReply reply;
    const bool ok_read = read_http_reply(fd, timeout_ms, reply, err);
    close_wg_sock(fd);
    if (!ok_read) {
        return false;
    }

    if (reply.status_code < 200 || reply.status_code >= 300) {
        err = "WarpGrid /status returned HTTP " + std::to_string(reply.status_code);
        return false;
    }

    return parse_warpgrid_snapshot_json(reply.body, out_snap, &err);
}

bool WarpGridTelemetryClient::start_stream(const std::string& base_url,
                                           TelemetryStreamOptions opts) {
    stop_stream();

    ParsedHttpUrl check_url;
    std::string url_err;
    if (!parse_http_url(base_url, check_url, url_err)) {
        std::lock_guard<std::mutex> lk(state_mu_);
        last_error_ = url_err;
        return false;
    }
    if (!is_safe_event_id(opts.initial_last_event_id)) {
        std::lock_guard<std::mutex> lk(state_mu_);
        last_error_ = "Invalid initial_last_event_id containing CR/LF/NUL";
        return false;
    }
    if (is_nonempty_token(opts.bearer_token) && !is_loopback_host(check_url.host)) {
        std::lock_guard<std::mutex> lk(state_mu_);
        last_error_ = "Refused sending Bearer token over plaintext http:// to non-loopback host: " + check_url.host;
        return false;
    }

    if (opts.buffer_capacity > 0 && opts.buffer_capacity != buffer_.capacity()) {
        buffer_.reset_capacity(opts.buffer_capacity);
    }

    {
        std::lock_guard<std::mutex> lk(state_mu_);
        last_event_id_ = opts.initial_last_event_id;
        last_error_.clear();
    }

    stop_requested_.store(false);
    running_.store(true);
    online_.store(false);
    reconnects_.store(0);

    worker_ = std::thread(&WarpGridTelemetryClient::stream_loop, this, base_url, std::move(opts));
    return true;
}

void WarpGridTelemetryClient::stop_stream() {
    stop_requested_.store(true);
    const intptr_t raw_fd = active_fd_.load();
    if (raw_fd >= 0) {
#ifdef _WIN32
        ::shutdown(static_cast<SOCKET>(raw_fd), SD_BOTH);
#else
        ::shutdown(static_cast<int>(raw_fd), SHUT_RDWR);
#endif
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    running_.store(false);
    online_.store(false);
}

WarpGridSnapshot WarpGridTelemetryClient::latest_snapshot() const {
    WarpGridSnapshot snap{};
    if (buffer_.latest(snap)) {
        snap.online = online_.load() && snap.online;
    } else {
        snap.online = false;
    }
    return snap;
}

std::string WarpGridTelemetryClient::last_event_id() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return last_event_id_;
}

std::string WarpGridTelemetryClient::last_error() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return last_error_;
}

void WarpGridTelemetryClient::stream_loop(std::string base_url, TelemetryStreamOptions opts) {
    std::string cur_last_id = opts.initial_last_event_id;
    bool had_first_attempt = false;

    while (!stop_requested_.load()) {
        if (had_first_attempt) {
            reconnects_.fetch_add(1);
            const int delay = std::max(10, opts.reconnect_delay_ms);
            const int64_t wake_at = steady_now_ms() + delay;
            while (!stop_requested_.load() && steady_now_ms() < wake_at) {
                const int64_t step = std::min<int64_t>(20, wake_at - steady_now_ms());
                if (step > 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(step));
                }
            }
            if (stop_requested_.load()) break;
        }
        had_first_attempt = true;

        std::string err;
        (void)consume_sse_connection(base_url, opts, cur_last_id, err);
        online_.store(false);

        if (!err.empty()) {
            std::lock_guard<std::mutex> lk(state_mu_);
            last_error_ = err;
        }
    }
    running_.store(false);
}

bool WarpGridTelemetryClient::consume_sse_connection(const std::string& base_url,
                                                     const TelemetryStreamOptions& opts,
                                                     std::string& io_last_event_id,
                                                     std::string& out_err) {
    ParsedHttpUrl url;
    if (!parse_http_url(base_url, url, out_err)) {
        return false;
    }
    if (is_nonempty_token(opts.bearer_token) && !is_loopback_host(url.host)) {
        out_err = "Refused sending Bearer token over plaintext http:// to non-loopback host: " + url.host;
        return false;
    }

    const wg_sock_t fd = connect_tcp_with_timeout(url.host, url.port, opts.connect_timeout_ms, out_err);
    if (fd == kInvalidWgSock) {
        return false;
    }
    active_fd_.store(static_cast<intptr_t>(fd));

    const std::string path = url.base_path + "/v1/telemetry/stream";
    std::string req;
    req.reserve(320);
    req += "GET " + path + " HTTP/1.1\r\n";
    req += "Host: " + url.host + ":" + std::to_string(url.port) + "\r\n";
    req += "Accept: text/event-stream\r\n";
    req += "Cache-Control: no-cache\r\n";
    if (!io_last_event_id.empty() && is_safe_event_id(io_last_event_id)) {
        req += "Last-Event-ID: " + io_last_event_id + "\r\n";
    }
    if (is_nonempty_token(opts.bearer_token)) {
        req += "Authorization: Bearer " + opts.bearer_token + "\r\n";
    }
    req += "Connection: keep-alive\r\n\r\n";

    if (!send_all_timeout(fd, req, opts.connect_timeout_ms, out_err)) {
        active_fd_.store(-1);
        close_wg_sock(fd);
        return false;
    }

    SseTelemetryParser parser;
    parser.set_last_event_id(io_last_event_id);

    auto handle_event = [&](SseEvent&& ev) {
        if (!ev.id.empty() && is_safe_event_id(ev.id)) {
            io_last_event_id = ev.id;
            std::lock_guard<std::mutex> lk(state_mu_);
            last_event_id_ = ev.id;
        }
        WarpGridSnapshot snap{};
        std::string perr;
        if (parse_warpgrid_snapshot_json(ev.data, snap, &perr)) {
            if (snap.event_id.empty() && !ev.id.empty() && is_safe_event_id(ev.id)) {
                snap.event_id = ev.id;
            }
            if (!snap.event_id.empty() && is_safe_event_id(snap.event_id)) {
                io_last_event_id = snap.event_id;
                std::lock_guard<std::mutex> lk(state_mu_);
                last_event_id_ = snap.event_id;
            }
            // Non-blocking push to bounded drop-buffer (NEVER blocks WarpGrid)
            buffer_.push(std::move(snap));
        }
    };

    std::string hdr_buf;
    bool headers_done = false;
    HttpHeaderInfo hdr{};
    ChunkedDecoder chunker;
    std::string decoded_chunk;
    char rx[4096];

    while (!stop_requested_.load()) {
#ifdef _WIN32
        WSAPOLLFD pfd{};
        pfd.fd     = fd;
        pfd.events = POLLRDNORM;
        const int prc = ::WSAPoll(&pfd, 1, std::max(5, opts.read_poll_ms));
        if (prc < 0) {
            out_err = "SSE WSAPoll() error (WSA " + std::to_string(::WSAGetLastError()) + ")";
            break;
        }
        if (prc == 0) continue;

        const int nr = ::recv(fd, rx, static_cast<int>(sizeof(rx)), 0);
        if (nr == SOCKET_ERROR) {
            const int werr = ::WSAGetLastError();
            if (werr == WSAEINTR || werr == WSAEWOULDBLOCK) continue;
            out_err = "SSE recv() error (WSA " + std::to_string(werr) + ")";
            break;
        }
        const ssize_t n = static_cast<ssize_t>(nr);
#else
        struct pollfd pfd{};
        pfd.fd     = fd;
        pfd.events = POLLIN;
        const int prc = ::poll(&pfd, 1, std::max(5, opts.read_poll_ms));
        if (prc < 0) {
            if (errno == EINTR) continue;
            out_err = std::string("SSE poll() error: ") + std::strerror(errno);
            break;
        }
        if (prc == 0) continue;

        const ssize_t n = ::recv(fd, rx, sizeof(rx), 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            out_err = std::string("SSE recv() error: ") + std::strerror(errno);
            break;
        }
#endif
        if (n == 0) {
            // Stream closed by peer; flush any trailing buffered event and let loop reconnect
            parser.flush(handle_event);
            break;
        }

        if (!headers_done) {
            hdr_buf.append(rx, static_cast<size_t>(n));
            const size_t sep = hdr_buf.find("\r\n\r\n");
            if (sep == std::string::npos) {
                if (hdr_buf.size() > 16384) {
                    out_err = "SSE HTTP response headers too large";
                    break;
                }
                continue;
            }
            if (!parse_http_headers(std::string_view(hdr_buf).substr(0, sep), hdr, out_err)) {
                break;
            }
            if (hdr.status_code < 200 || hdr.status_code >= 300) {
                out_err = "WarpGrid SSE stream returned HTTP " + std::to_string(hdr.status_code);
                break;
            }
            headers_done = true;
            online_.store(true);

            const std::string leftover = hdr_buf.substr(sep + 4);
            hdr_buf.clear();
            if (!leftover.empty()) {
                if (hdr.chunked) {
                    decoded_chunk.clear();
                    bool cerr = false;
                    const bool done = chunker.feed(leftover, decoded_chunk, cerr);
                    if (cerr) {
                        out_err = "Malformed chunked SSE payload";
                        break;
                    }
                    if (!decoded_chunk.empty()) {
                        parser.feed(decoded_chunk, handle_event);
                    }
                    if (done) {
                        parser.flush(handle_event);
                        break;
                    }
                } else {
                    parser.feed(leftover, handle_event);
                }
            }
        } else {
            const std::string_view piece(rx, static_cast<size_t>(n));
            if (hdr.chunked) {
                decoded_chunk.clear();
                bool cerr = false;
                const bool done = chunker.feed(piece, decoded_chunk, cerr);
                if (cerr) {
                    out_err = "Malformed chunked SSE payload";
                    break;
                }
                if (!decoded_chunk.empty()) {
                    parser.feed(decoded_chunk, handle_event);
                }
                if (done) {
                    parser.flush(handle_event);
                    break;
                }
            } else {
                parser.feed(piece, handle_event);
            }
        }
    }

    active_fd_.store(-1);
    close_wg_sock(fd);
    return headers_done;
}

// ---------------------------------------------------------------------------
// WarpGridControlClient (AF_UNIX 0600 or Authenticated HTTP Bearer)
// ---------------------------------------------------------------------------

WarpGridControlClient::WarpGridControlClient(Transport t, std::string ep,
                                             std::string token, int timeout_ms)
    : transport_(t)
    , endpoint_(std::move(ep))
    , bearer_token_(std::move(token))
    , timeout_ms_(timeout_ms) {}

WarpGridControlClient WarpGridControlClient::via_unix_socket(std::string sock_path,
                                                             int timeout_ms) {
    return WarpGridControlClient(Transport::UnixSocket, std::move(sock_path), "", timeout_ms);
}

WarpGridControlClient WarpGridControlClient::via_http(std::string base_url,
                                                      std::string bearer_token,
                                                      int timeout_ms) {
    return WarpGridControlClient(Transport::HttpBearer, std::move(base_url),
                                 std::move(bearer_token), timeout_ms);
}

bool WarpGridControlClient::verify_unix_socket_security(const std::string& sock_path,
                                                        std::string& err) {
#ifdef _WIN32
    (void)sock_path;
    err = "AF_UNIX control sockets are not supported on Windows";
    return false;
#else
    if (sock_path.empty()) {
        err = "AF_UNIX control socket path is empty";
        return false;
    }
    struct stat st{};
    if (::lstat(sock_path.c_str(), &st) != 0) {
        err = std::string("Cannot stat AF_UNIX control socket '") + sock_path +
              "': " + std::strerror(errno);
        return false;
    }
    if (!S_ISSOCK(st.st_mode)) {
        err = "Control endpoint is not a UNIX domain socket: " + sock_path;
        return false;
    }
    if (st.st_uid != geteuid()) {
        err = "Refusing AF_UNIX control socket owned by different UID";
        return false;
    }
    if ((st.st_mode & 0077) != 0) {
        char perm_buf[16];
        std::snprintf(perm_buf, sizeof(perm_buf), "%04o",
                      static_cast<unsigned>(st.st_mode & 0777));
        err = std::string("Refusing insecure AF_UNIX control socket permissions ") +
              perm_buf + " (requires 0600 or stricter)";
        return false;
    }
    return true;
#endif
}

ControlResult WarpGridControlClient::send_control_request(const std::string& method,
                                                          const std::string& path,
                                                          const wh::Json* body_json) const {
    ControlResult res{};

    std::string host_header = "localhost";
    std::string full_path   = path;
    wg_sock_t fd = kInvalidWgSock;

    if (transport_ == Transport::HttpBearer) {
        // Blueprint §4.2 security: NEVER permit unauthenticated HTTP control calls
        // (protects against CSRF and DNS-rebinding attacks against localhost).
        if (!is_nonempty_token(bearer_token_)) {
            res.ok = false;
            res.rejected_unauthenticated = true;
            res.error = "Refused unauthenticated HTTP control call: non-empty Authorization Bearer token required (CSRF/DNS-rebinding protection)";
            return res;
        }

        ParsedHttpUrl url;
        if (!parse_http_url(endpoint_, url, res.error)) {
            return res;
        }
        if (!is_loopback_host(url.host)) {
            res.ok = false;
            res.rejected_unauthenticated = true;
            res.error = "Refused sending Bearer token over plaintext http:// to non-loopback host: " + url.host;
            return res;
        }
        host_header = url.host + ":" + std::to_string(url.port);
        full_path   = url.base_path + path;
        fd = connect_tcp_with_timeout(url.host, url.port, timeout_ms_, res.error);
        if (fd == kInvalidWgSock) return res;
    } else {
        if (!verify_unix_socket_security(endpoint_, res.error)) {
            res.rejected_unauthenticated = true;
            return res;
        }
        fd = connect_unix_with_timeout(endpoint_, timeout_ms_, res.error);
        if (fd == kInvalidWgSock) return res;
    }

    std::string body_str;
    if (body_json) {
        body_str = body_json->dump();
    }

    std::string req;
    req.reserve(256 + body_str.size());
    req += method + " " + full_path + " HTTP/1.1\r\n";
    req += "Host: " + host_header + "\r\n";
    req += "Accept: application/json\r\n";
    if (transport_ == Transport::HttpBearer) {
        req += "Authorization: Bearer " + bearer_token_ + "\r\n";
    }
    if (body_json) {
        req += "Content-Type: application/json\r\n";
        req += "Content-Length: " + std::to_string(body_str.size()) + "\r\n";
    }
    req += "Connection: close\r\n\r\n";
    req += body_str;

    if (!send_all_timeout(fd, req, timeout_ms_, res.error)) {
        close_wg_sock(fd);
        return res;
    }

    RawHttpReply reply;
    const bool ok_read = read_http_reply(fd, timeout_ms_, reply, res.error);
    close_wg_sock(fd);
    if (!ok_read) {
        return res;
    }

    res.http_status = reply.status_code;
    if (!reply.body.empty()) {
        wh::Json parsed;
        if (wh::Json::try_parse(reply.body, parsed)) {
            res.raw = std::move(parsed);
        }
    }

    if (reply.status_code == 401 || reply.status_code == 403) {
        res.rejected_unauthenticated = true;
        res.error = "Control call rejected by server with HTTP " + std::to_string(reply.status_code);
        return res;
    }

    if (reply.status_code < 200 || reply.status_code >= 300) {
        if (res.raw.is_object() && res.raw.has("error")) {
            res.error = res.raw.get("error").as_str("HTTP " + std::to_string(reply.status_code));
        } else {
            res.error = "Control call failed with HTTP " + std::to_string(reply.status_code);
        }
        return res;
    }

    if (res.raw.is_object() && res.raw.has("ok") && !res.raw.get("ok").as_bool(true)) {
        res.error = res.raw.has("error") ? res.raw.get("error").as_str("Control command returned ok=false")
                                         : "Control command returned ok=false";
        return res;
    }

    res.ok = true;
    return res;
}

ControlResult WarpGridControlClient::slot_pin_prefix(const std::string& slot_id,
                                                     const std::string& prefix_hash) const {
    if (slot_id.empty() || prefix_hash.empty()) {
        ControlResult r{};
        r.error = "slot_pin_prefix requires non-empty slot_id and prefix_hash";
        return r;
    }
    wh::Json body = wh::Json::object();
    body["schema_version"] = kWarpGridSchemaVersion;
    body["slot_id"]        = slot_id;
    body["prefix_hash"]    = prefix_hash;
    return send_control_request("POST", "/v1/slots/pin_prefix", &body);
}

ControlResult WarpGridControlClient::slot_evict(const std::string& slot_id) const {
    if (slot_id.empty()) {
        ControlResult r{};
        r.error = "slot_evict requires non-empty slot_id";
        return r;
    }
    wh::Json body = wh::Json::object();
    body["schema_version"] = kWarpGridSchemaVersion;
    body["slot_id"]        = slot_id;
    return send_control_request("POST", "/v1/slots/evict", &body);
}

JobSubmission WarpGridControlClient::submit_model_reload(const std::string& model_path,
                                                         const std::string& owner_id) const {
    JobSubmission out{};
    if (model_path.empty() || owner_id.empty()) {
        out.error = "submit_model_reload requires non-empty model_path and owner_id";
        return out;
    }
    wh::Json body = wh::Json::object();
    body["schema_version"] = kWarpGridSchemaVersion;
    body["model_path"]     = model_path;
    body["owner_id"]       = owner_id;

    ControlResult r = send_control_request("POST", "/v1/models/reload", &body);
    out.http_status              = r.http_status;
    out.rejected_unauthenticated = r.rejected_unauthenticated;
    out.error                    = std::move(r.error);
    out.raw                      = std::move(r.raw);
    if (!r.ok) return out;

    if (!out.raw.is_object() || !out.raw.has("job_id") || out.raw.get("job_id").as_str("").empty()) {
        out.error = "WarpGrid reload response missing required async 'job_id'";
        return out;
    }
    out.job_id   = out.raw.get("job_id").as_str("");
    out.owner_id = out.raw.has("owner_id") ? out.raw.get("owner_id").as_str(owner_id) : owner_id;
    out.state    = out.raw.has("state") ? out.raw.get("state").as_str("queued") : "queued";
    out.ok       = true;
    return out;
}

JobSubmission WarpGridControlClient::submit_quant_switch(const std::string& quant,
                                                         const std::string& owner_id) const {
    JobSubmission out{};
    if (quant.empty() || owner_id.empty()) {
        out.error = "submit_quant_switch requires non-empty quant and owner_id";
        return out;
    }
    wh::Json body = wh::Json::object();
    body["schema_version"] = kWarpGridSchemaVersion;
    body["quant"]          = quant;
    body["owner_id"]       = owner_id;

    ControlResult r = send_control_request("POST", "/v1/models/quant_switch", &body);
    out.http_status              = r.http_status;
    out.rejected_unauthenticated = r.rejected_unauthenticated;
    out.error                    = std::move(r.error);
    out.raw                      = std::move(r.raw);
    if (!r.ok) return out;

    if (!out.raw.is_object() || !out.raw.has("job_id") || out.raw.get("job_id").as_str("").empty()) {
        out.error = "WarpGrid quant_switch response missing required async 'job_id'";
        return out;
    }
    out.job_id   = out.raw.get("job_id").as_str("");
    out.owner_id = out.raw.has("owner_id") ? out.raw.get("owner_id").as_str(owner_id) : owner_id;
    out.state    = out.raw.has("state") ? out.raw.get("state").as_str("queued") : "queued";
    out.ok       = true;
    return out;
}

JobStatus WarpGridControlClient::query_job(const std::string& job_id) const {
    JobStatus out{};
    if (!is_safe_job_id(job_id)) {
        out.error = "Invalid job_id for query_job";
        return out;
    }

    ControlResult r = send_control_request("GET", "/v1/jobs/" + job_id, nullptr);
    out.http_status              = r.http_status;
    out.rejected_unauthenticated = r.rejected_unauthenticated;
    out.error                    = std::move(r.error);
    out.raw                      = std::move(r.raw);
    if (!r.ok) return out;

    out.job_id   = out.raw.has("job_id") ? out.raw.get("job_id").as_str(job_id) : job_id;
    out.owner_id = out.raw.has("owner_id") ? out.raw.get("owner_id").as_str("") : "";
    out.state    = out.raw.has("state") ? out.raw.get("state").as_str("unknown") : "unknown";
    out.detail   = out.raw.has("detail") ? out.raw.get("detail").as_str("") : "";
    out.ok       = true;
    return out;
}

// ---------------------------------------------------------------------------
// WarpGridAdvisor (< 0.1 ms, 0 tokens, graceful offline noop)
// ---------------------------------------------------------------------------

void WarpGridAdvisor::reset() noexcept {
    has_prev_              = false;
    prev_prefix_hit_pct_   = 0.0f;
    prev_loop_stop_events_ = 0;
}

AdvisorActions WarpGridAdvisor::evaluate(const WarpGridSnapshot& snap) {
    AdvisorActions actions{};
    if (!snap.online) {
        // Graceful degradation: WarpGrid not running -> complete noop.
        actions.online               = false;
        actions.max_concurrent_local = 0;
        return actions;
    }

    actions.online               = true;
    actions.kv_usage_pct         = snap.kv_usage_pct();
    actions.max_concurrent_local = cfg_.default_max_concurrent_local;

    // Normalize prefix_cache_hit_rate to percentage points [0, 100] whether passed as [0, 1] or [0, 100].
    const float curr_prefix_pct = (snap.prefix_cache_hit_rate <= 1.0f)
                                      ? (snap.prefix_cache_hit_rate * 100.0f)
                                      : snap.prefix_cache_hit_rate;
    const float curr_vram_rate  = (snap.vram_tier_hit_rate > 1.0f)
                                      ? (snap.vram_tier_hit_rate / 100.0f)
                                      : snap.vram_tier_hit_rate;

    // Rule 1: KV high-water (> 85%) OR prefix cache hit rate drop > 20 pts -> microcompact N0
    if (actions.kv_usage_pct > cfg_.kv_high_water_pct) {
        actions.trigger_microcompact_n0 = true;
        actions.reason += "kv_usage_pct>85;";
    }
    if (has_prev_) {
        const float drop = prev_prefix_hit_pct_ - curr_prefix_pct;
        if (drop > cfg_.prefix_hit_drop_pts) {
            actions.trigger_microcompact_n0 = true;
            actions.prefix_hit_drop_pts     = drop;
            actions.reason += "prefix_hit_drop>20pts;";
        }
    }

    // Rule 2: NVMe spill (nvme_reads > 0) OR reported VRAM tier hit rate < 0.70 -> serialize local concurrency to 1
    const bool low_vram_hit = snap.has_vram_tier_hit_rate && (curr_vram_rate < cfg_.vram_tier_hit_min);
    if (snap.nvme_reads > 0 || low_vram_hit) {
        actions.throttle_local_concurrency = true;
        actions.max_concurrent_local       = 1;
        if (snap.nvme_reads > 0) actions.reason += "nvme_spill;";
        if (low_vram_hit) actions.reason += "vram_tier_hit<0.70;";
    }

    // Rule 3: loop_stop_events incremented -> immediate L4 loop pause (only after baseline snapshot)
    if (has_prev_ && snap.loop_stop_events > prev_loop_stop_events_) {
        actions.immediate_l4_loop_pause = true;
        actions.loop_stop_delta         = snap.loop_stop_events - prev_loop_stop_events_;
        actions.reason += "loop_stop_increment;";
    }

    prev_prefix_hit_pct_   = curr_prefix_pct;
    prev_loop_stop_events_ = snap.loop_stop_events;
    has_prev_              = true;
    return actions;
}

} // namespace wh::warpgrid
