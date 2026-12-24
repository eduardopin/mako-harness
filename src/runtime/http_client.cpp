#include "harness/http_client.hpp"
#include "harness/json.hpp"
#include "harness/types.hpp"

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
#include <sys/types.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <thread>
#include <utility>
#include <vector>

namespace wh {

namespace detail {

int64_t steady_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool parse_http_response_headers(const std::string& raw_hdrs, ParsedHttpHeaders& out) {
    out = ParsedHttpHeaders{};
    size_t line_end = raw_hdrs.find("\r\n");
    std::string status_line = (line_end == std::string::npos) ? raw_hdrs : raw_hdrs.substr(0, line_end);
    auto sp1 = status_line.find(' ');
    if (sp1 == std::string::npos) return false;

    // Parse HTTP/M.m version prefix if present (defaults to 1.1)
    if (sp1 >= 7 && (status_line.rfind("HTTP/", 0) == 0 || status_line.rfind("http/", 0) == 0)) {
        auto dot = status_line.find('.', 5);
        if (dot != std::string::npos && dot < sp1 && dot > 5 && dot + 1 < sp1) {
            if (status_line[5] >= '0' && status_line[5] <= '9' &&
                status_line[dot + 1] >= '0' && status_line[dot + 1] <= '9') {
                out.http_major = status_line[5] - '0';
                out.http_minor = status_line[dot + 1] - '0';
            }
        }
    }

    while (sp1 < status_line.size() && status_line[sp1] == ' ') ++sp1;
    if (sp1 + 3 > status_line.size()) return false;
    int code = 0;
    for (int i = 0; i < 3; ++i) {
        char ch = status_line[sp1 + static_cast<size_t>(i)];
        if (ch < '0' || ch > '9') return false;
        code = code * 10 + (ch - '0');
    }
    out.status_code = code;

    auto lower_ascii = [](std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    auto trim_ws_local = [](const std::string& s) {
        size_t a = 0;
        while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
        size_t b = s.size();
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
        return s.substr(a, b - a);
    };

    if (line_end == std::string::npos) return true;
    size_t pos = line_end + 2;
    while (pos < raw_hdrs.size()) {
        size_t next = raw_hdrs.find("\r\n", pos);
        std::string line = (next == std::string::npos)
                               ? raw_hdrs.substr(pos)
                               : raw_hdrs.substr(pos, next - pos);
        pos = (next == std::string::npos) ? raw_hdrs.size() : next + 2;
        if (line.empty()) continue;
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = lower_ascii(trim_ws_local(line.substr(0, colon)));
        std::string val = trim_ws_local(line.substr(colon + 1));
        if (key == "transfer-encoding") {
            if (lower_ascii(val).find("chunked") != std::string::npos) {
                out.chunked = true;
            }
        } else if (key == "content-length") {
            try {
                out.content_length = static_cast<size_t>(std::stoull(val));
                out.has_content_length = true;
            } catch (...) {
                out.has_content_length = false;
            }
        } else if (key == "retry-after") {
            out.retry_after_sec = parse_retry_after_seconds(val);
        } else if (key == "connection") {
            std::string lv = lower_ascii(val);
            size_t tpos = 0;
            while (tpos <= lv.size()) {
                size_t comma = lv.find(',', tpos);
                std::string tok = trim_ws_local(
                    comma == std::string::npos ? lv.substr(tpos) : lv.substr(tpos, comma - tpos));
                if (tok == "close") out.connection_close = true;
                else if (tok == "keep-alive") out.connection_keep_alive = true;
                if (comma == std::string::npos) break;
                tpos = comma + 1;
            }
        }
    }
    return true;
}

bool ChunkedDecoder::feed(
    const char* data,
    size_t len,
    const std::function<bool(const char*, size_t)>& on_bytes) {
    if (data && len > 0) {
        buf_.append(data, len);
    }
    auto trim_ws_local = [](const std::string& s) {
        size_t a = 0;
        while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
        size_t b = s.size();
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
        return s.substr(a, b - a);
    };
    for (;;) {
        if (state_ == State::Done || state_ == State::Error) {
            return state_ == State::Done;
        }
        if (state_ == State::SizeLine) {
            auto crlf = buf_.find("\r\n");
            if (crlf == std::string::npos) return true;
            std::string size_str = buf_.substr(0, crlf);
            buf_.erase(0, crlf + 2);
            auto semi = size_str.find(';');
            if (semi != std::string::npos) size_str = size_str.substr(0, semi);
            size_str = trim_ws_local(size_str);
            if (size_str.empty()) { state_ = State::Error; return false; }
            size_t sz = 0;
            for (char c : size_str) {
                if (sz > (std::numeric_limits<size_t>::max() >> 4)) {
                    state_ = State::Error;
                    return false;
                }
                sz <<= 4;
                if (c >= '0' && c <= '9') sz |= static_cast<size_t>(c - '0');
                else if (c >= 'a' && c <= 'f') sz |= static_cast<size_t>(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') sz |= static_cast<size_t>(c - 'A' + 10);
                else { state_ = State::Error; return false; }
            }
            chunk_rem_ = sz;
            state_ = (sz == 0) ? State::Trailers : State::Data;
        } else if (state_ == State::Data) {
            if (buf_.empty()) return true;
            size_t take = buf_.size() < chunk_rem_ ? buf_.size() : chunk_rem_;
            bool keep_going = on_bytes ? on_bytes(buf_.data(), take) : true;
            buf_.erase(0, take);
            chunk_rem_ -= take;
            if (chunk_rem_ == 0) state_ = State::DataCrLf;
            if (!keep_going) return false;
        } else if (state_ == State::DataCrLf) {
            if (buf_.size() < 2) return true;
            if (buf_[0] == '\r' && buf_[1] == '\n') {
                buf_.erase(0, 2);
                state_ = State::SizeLine;
            } else if (buf_[0] == '\n') {
                buf_.erase(0, 1);
                state_ = State::SizeLine;
            } else {
                state_ = State::Error;
                return false;
            }
        } else if (state_ == State::Trailers) {
            if (buf_.size() >= 2 && buf_[0] == '\r' && buf_[1] == '\n') {
                buf_.erase(0, 2);
                state_ = State::Done;
                return true;
            }
            auto end_trailers = buf_.find("\r\n\r\n");
            if (end_trailers != std::string::npos) {
                buf_.erase(0, end_trailers + 4);
                state_ = State::Done;
                return true;
            }
            return true;
        }
    }
}

bool is_loopback_host_http(const std::string& host_in) {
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

} // namespace detail

namespace {

struct ParsedUrl {
    std::string scheme;
    std::string host;
    std::string port;
    std::string path;
    bool        valid = false;
};

ParsedUrl parse_http_url(const std::string& url) {
    ParsedUrl out;
    auto scheme_pos = url.find("://");
    if (scheme_pos == std::string::npos) return out;
    out.scheme = url.substr(0, scheme_pos);
    for (char& c : out.scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (out.scheme != "http") return out;

    size_t host_start = scheme_pos + 3;
    size_t path_start = url.find('/', host_start);
    std::string authority;
    if (path_start == std::string::npos) {
        authority = url.substr(host_start);
        out.path = "/";
    } else {
        authority = url.substr(host_start, path_start - host_start);
        out.path = url.substr(path_start);
    }
    if (authority.empty()) return out;

    if (authority.front() == '[') {
        auto close_bracket = authority.find(']');
        if (close_bracket == std::string::npos) return out;
        out.host = authority.substr(1, close_bracket - 1);
        if (close_bracket + 1 < authority.size() && authority[close_bracket + 1] == ':') {
            out.port = authority.substr(close_bracket + 2);
        } else {
            out.port = "80";
        }
    } else {
        auto colon = authority.rfind(':');
        if (colon != std::string::npos) {
            out.host = authority.substr(0, colon);
            out.port = authority.substr(colon + 1);
        } else {
            out.host = authority;
            out.port = "80";
        }
    }
    if (out.host.empty() || out.port.empty()) return out;
    out.valid = true;
    return out;
}

#ifdef _WIN32
using sock_t = SOCKET;
constexpr sock_t kInvalidSock = INVALID_SOCKET;

void ensure_winsock_ready() {
    static std::once_flag once;
    std::call_once(once, [] {
        WSADATA wsa{};
        (void)::WSAStartup(MAKEWORD(2, 2), &wsa);
    });
}

inline void close_sock(sock_t s) {
    if (s != INVALID_SOCKET) ::closesocket(s);
}

inline std::string sock_err_str(int code) {
    return "WSA error " + std::to_string(code);
}
#else
using sock_t = int;
constexpr sock_t kInvalidSock = -1;

inline void ensure_winsock_ready() {}

inline void close_sock(sock_t s) {
    if (s >= 0) ::close(s);
}

inline std::string sock_err_str(int code) {
    return std::strerror(code);
}
#endif

class ScopedFd {
    sock_t fd_ = kInvalidSock;
public:
    ScopedFd() = default;
    explicit ScopedFd(sock_t fd) : fd_(fd) {}
    ~ScopedFd() { reset(); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& o) noexcept : fd_(o.fd_) { o.fd_ = kInvalidSock; }
    ScopedFd& operator=(ScopedFd&& o) noexcept {
        if (this != &o) { reset(); fd_ = o.fd_; o.fd_ = kInvalidSock; }
        return *this;
    }
    void reset(sock_t fd = kInvalidSock) {
        if (fd_ != kInvalidSock) close_sock(fd_);
        fd_ = fd;
    }
    sock_t get() const { return fd_; }
    explicit operator bool() const { return fd_ != kInvalidSock; }
};

int remaining_ms(int64_t deadline_ms) {
    int64_t rem = deadline_ms - detail::steady_now_ms();
    if (rem <= 0) return 0;
    return rem > 600000 ? 600000 : static_cast<int>(rem);
}

sock_t connect_tcp(const std::string& host, const std::string& port, int timeout_ms, std::string& err_out) {
    ensure_winsock_ready();
    struct addrinfo hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = nullptr;
    int gai = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
    if (gai != 0 || !res) {
#ifdef _WIN32
        err_out = "getaddrinfo failed (code " + std::to_string(gai) + ")";
#else
        err_out = std::string("getaddrinfo failed: ") + ::gai_strerror(gai);
#endif
        return kInvalidSock;
    }

    int64_t deadline = detail::steady_now_ms() + (timeout_ms > 0 ? timeout_ms : 3000);
    sock_t connected_fd = kInvalidSock;
    std::string last_err = "connect failed";

    for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        sock_t fd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd == kInvalidSock) {
#ifdef _WIN32
            last_err = "socket failed: " + sock_err_str(::WSAGetLastError());
#else
            last_err = std::string("socket failed: ") + std::strerror(errno);
#endif
            continue;
        }
#ifdef _WIN32
        u_long nb = 1;
        ::ioctlsocket(fd, FIONBIO, &nb);
        int rc = ::connect(fd, rp->ai_addr, static_cast<int>(rp->ai_addrlen));
        if (rc == 0) {
            connected_fd = fd;
            break;
        }
        const int werr = ::WSAGetLastError();
        if (werr == WSAEWOULDBLOCK || werr == WSAEINPROGRESS) {
            int rem = remaining_ms(deadline);
            if (rem <= 0) {
                last_err = "connect timed out";
                close_sock(fd);
                break;
            }
            WSAPOLLFD pfd{};
            pfd.fd = fd;
            pfd.events = POLLWRNORM;
            int prc = ::WSAPoll(&pfd, 1, rem);
            if (prc > 0 && (pfd.revents & (POLLWRNORM | POLLERR | POLLHUP))) {
                int so_err = 0;
                int len = sizeof(so_err);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &len) == 0 && so_err == 0 &&
                    !(pfd.revents & POLLERR)) {
                    connected_fd = fd;
                    break;
                }
                last_err = "connect failed: " + sock_err_str(so_err ? so_err : WSAECONNREFUSED);
            } else if (prc == 0) {
                last_err = "connect timed out";
            } else {
                last_err = "WSAPoll failed: " + sock_err_str(::WSAGetLastError());
            }
        } else {
            last_err = "connect failed: " + sock_err_str(werr);
        }
        close_sock(fd);
#else
        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        int rc = ::connect(fd, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0) {
            connected_fd = fd;
            break;
        }
        if (errno == EINPROGRESS) {
            int rem = remaining_ms(deadline);
            if (rem <= 0) {
                last_err = "connect timed out";
                ::close(fd);
                break;
            }
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            int prc = ::poll(&pfd, 1, rem);
            if (prc > 0 && (pfd.revents & (POLLOUT | POLLERR | POLLHUP))) {
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                    connected_fd = fd;
                    break;
                }
                last_err = std::string("connect failed: ") + std::strerror(so_err ? so_err : ECONNREFUSED);
            } else if (prc == 0) {
                last_err = "connect timed out";
            } else {
                last_err = std::string("poll failed: ") + std::strerror(errno);
            }
        } else {
            last_err = std::string("connect failed: ") + std::strerror(errno);
        }
        ::close(fd);
#endif
    }

    ::freeaddrinfo(res);
    if (connected_fd == kInvalidSock) err_out = last_err;
    return connected_fd;
}

bool send_all(sock_t fd, const std::string& data, int64_t deadline_ms, std::string& err_out) {
    size_t sent = 0;
    while (sent < data.size()) {
        int rem = remaining_ms(deadline_ms);
        if (rem <= 0) {
            err_out = "send timed out";
            return false;
        }
#ifdef _WIN32
        WSAPOLLFD pfd{};
        pfd.fd = fd;
        pfd.events = POLLWRNORM;
        int prc = ::WSAPoll(&pfd, 1, rem);
        if (prc < 0) {
            err_out = "poll send failed: " + sock_err_str(::WSAGetLastError());
            return false;
        }
        if (prc == 0) {
            err_out = "send timed out";
            return false;
        }
        int chunk = static_cast<int>(std::min<size_t>(data.size() - sent, 65536u));
        int n = ::send(fd, data.data() + sent, chunk, 0);
        if (n == SOCKET_ERROR) {
            int werr = ::WSAGetLastError();
            if (werr == WSAEWOULDBLOCK || werr == WSAEINTR) continue;
            err_out = "send failed: " + sock_err_str(werr);
            return false;
        }
        if (n == 0) {
            err_out = "connection closed during send";
            return false;
        }
        sent += static_cast<size_t>(n);
#else
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        int prc = ::poll(&pfd, 1, rem);
        if (prc < 0) {
            if (errno == EINTR) continue;
            err_out = std::string("poll send failed: ") + std::strerror(errno);
            return false;
        }
        if (prc == 0) {
            err_out = "send timed out";
            return false;
        }
#ifdef MSG_NOSIGNAL
        int flags = MSG_NOSIGNAL;
#else
        int flags = 0;
#endif
        ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, flags);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            err_out = std::string("send failed: ") + std::strerror(errno);
            return false;
        }
        if (n == 0) {
            err_out = "connection closed during send";
            return false;
        }
        sent += static_cast<size_t>(n);
#endif
    }
    return true;
}

ssize_t recv_some(sock_t fd, char* buf, size_t cap, int64_t deadline_ms, std::string& err_out) {
    for (;;) {
        if (StreamCancelScope::is_cancelled()) {
            err_out = "Cancelled by user";
            return -1;
        }
        int rem = remaining_ms(deadline_ms);
        if (rem <= 0) {
            err_out = "recv timed out";
            return -1;
        }
        int wait_ms = rem < 50 ? rem : 50;
#ifdef _WIN32
        WSAPOLLFD pfd{};
        pfd.fd = fd;
        pfd.events = POLLRDNORM;
        int prc = ::WSAPoll(&pfd, 1, wait_ms);
        if (prc < 0) {
            err_out = "poll recv failed: " + sock_err_str(::WSAGetLastError());
            return -1;
        }
        if (prc == 0) {
            if (remaining_ms(deadline_ms) <= 0) {
                err_out = "recv timed out";
                return -1;
            }
            continue;
        }
        int chunk = static_cast<int>(std::min<size_t>(cap, 65536u));
        int n = ::recv(fd, buf, chunk, 0);
        if (n == SOCKET_ERROR) {
            int werr = ::WSAGetLastError();
            if (werr == WSAEWOULDBLOCK || werr == WSAEINTR) continue;
            err_out = "recv failed: " + sock_err_str(werr);
            return -1;
        }
        return static_cast<ssize_t>(n);
#else
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int prc = ::poll(&pfd, 1, wait_ms);
        if (prc < 0) {
            if (errno == EINTR) continue;
            err_out = std::string("poll recv failed: ") + std::strerror(errno);
            return -1;
        }
        if (prc == 0) {
            if (remaining_ms(deadline_ms) <= 0) {
                err_out = "recv timed out";
                return -1;
            }
            continue;
        }
        ssize_t n = ::recv(fd, buf, cap, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            err_out = std::string("recv failed: ") + std::strerror(errno);
            return -1;
        }
        return n;
#endif
    }
}

using ParsedHeaders  = detail::ParsedHttpHeaders;
using ChunkedDecoder = detail::ChunkedDecoder;

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim_http_ws(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool parse_response_headers(const std::string& raw_hdrs, ParsedHeaders& out) {
    return detail::parse_http_response_headers(raw_hdrs, out);
}

bool read_headers_from_socket(sock_t fd, int64_t deadline_ms, ParsedHeaders& hdrs,
                              std::string& leftover, std::string& err_out) {
    std::string raw;
    char tmp[4096];
    constexpr size_t kMaxHeaderBytes = 65536;
    for (;;) {
        auto hdr_end = raw.find("\r\n\r\n");
        if (hdr_end != std::string::npos) {
            std::string hdr_block = raw.substr(0, hdr_end);
            leftover = raw.substr(hdr_end + 4);
            if (!parse_response_headers(hdr_block, hdrs)) {
                err_out = "malformed HTTP response headers";
                return false;
            }
            return true;
        }
        if (raw.size() >= kMaxHeaderBytes) {
            err_out = "HTTP response headers too large";
            return false;
        }
        ssize_t n = recv_some(fd, tmp, sizeof(tmp), deadline_ms, err_out);
        if (n < 0) return false;
        if (n == 0) {
            err_out = "connection closed before HTTP headers complete";
            return false;
        }
        raw.append(tmp, static_cast<size_t>(n));
    }
}

std::string build_request(
    const std::string& method,
    const ParsedUrl& u,
    const std::string& body,
    const std::string& content_type,
    const std::string& accept,
    const std::string& bearer_key,
    const std::vector<std::pair<std::string, std::string>>& extra_headers = {}) {
    std::string req;
    req.reserve(256 + body.size());
    req += method + " " + u.path + " HTTP/1.1\r\n";
    req += "Host: " + u.host;
    if (u.port != "80") req += ":" + u.port;
    req += "\r\n";
    req += "User-Agent: warp-harness/0.1\r\n";
    if (!accept.empty()) req += "Accept: " + accept + "\r\n";
    if (!bearer_key.empty()) req += "Authorization: Bearer " + bearer_key + "\r\n";
    if (!content_type.empty()) req += "Content-Type: " + content_type + "\r\n";
    for (const auto& [hk, hv] : extra_headers) {
        if (!hk.empty()) req += hk + ": " + hv + "\r\n";
    }
    if (!body.empty() || method == "POST" || method == "PUT") {
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "Connection: close\r\n\r\n";
    req += body;
    return req;
}

bool has_credential_headers_http(const std::vector<std::pair<std::string, std::string>>& headers) {
    for (const auto& [k, v] : headers) {
        if (v.empty()) continue;
        std::string lk = to_lower_ascii(k);
        if (lk == "authorization" || lk == "x-api-key" || lk == "x-goog-api-key") {
            return true;
        }
    }
    return false;
}

bool is_transient_socket_error(const std::string& err) {
    return err.find("timed out") != std::string::npos ||
           err.find("connection closed before HTTP headers complete") != std::string::npos ||
           err.find("connection closed during send") != std::string::npos ||
           err.find("recv failed") != std::string::npos ||
           err.find("send failed") != std::string::npos;
}

std::string read_error_body_from_socket(sock_t fd, const ParsedHeaders& hdrs,
                                        const std::string& leftover, int64_t deadline_ms) {
    constexpr size_t kMaxErrBody = 16384;
    const int64_t err_deadline = std::min(deadline_ms, detail::steady_now_ms() + 2000);
    std::string out;
    char tmp[2048];
    std::string dummy_err;

    if (hdrs.chunked) {
        ChunkedDecoder dec;
        auto append_cb = [&](const char* p, size_t n) -> bool {
            if (out.size() < kMaxErrBody) {
                size_t take = std::min(n, kMaxErrBody - out.size());
                out.append(p, take);
            }
            return out.size() < kMaxErrBody;
        };
        if (!leftover.empty()) {
            dec.feed(leftover.data(), leftover.size(), append_cb);
        }
        while (!dec.done() && out.size() < kMaxErrBody) {
            ssize_t n = recv_some(fd, tmp, sizeof(tmp), err_deadline, dummy_err);
            if (n <= 0) break;
            if (!dec.feed(tmp, static_cast<size_t>(n), append_cb)) break;
        }
    } else if (hdrs.has_content_length) {
        size_t target = std::min(hdrs.content_length, kMaxErrBody);
        if (!leftover.empty()) {
            size_t take = std::min(leftover.size(), target);
            out.append(leftover.data(), take);
        }
        while (out.size() < target) {
            size_t ask = std::min(target - out.size(), sizeof(tmp));
            ssize_t n = recv_some(fd, tmp, ask, err_deadline, dummy_err);
            if (n <= 0) break;
            out.append(tmp, static_cast<size_t>(n));
        }
    } else {
        if (!leftover.empty()) {
            out.append(leftover.data(), std::min(leftover.size(), kMaxErrBody));
        }
        while (out.size() < kMaxErrBody) {
            size_t ask = std::min(kMaxErrBody - out.size(), sizeof(tmp));
            ssize_t n = recv_some(fd, tmp, ask, err_deadline, dummy_err);
            if (n <= 0) break;
            out.append(tmp, static_cast<size_t>(n));
        }
    }
    return out;
}

HttpResponse http_request_buffered_once(
    const std::string& method,
    const std::string& url,
    const std::string& body,
    const std::string& content_type,
    int timeout_ms,
    const std::string& bearer_key,
    const std::vector<std::pair<std::string, std::string>>& extra_headers) {
    HttpResponse resp;
    ParsedUrl u = parse_http_url(url);
    if (!u.valid) {
        resp.error = "unsupported or malformed HTTP URL: " + url;
        return resp;
    }
    if ((!bearer_key.empty() || has_credential_headers_http(extra_headers)) &&
        !detail::is_loopback_host_http(u.host)) {
        resp.error = "Refusing to send API credentials over non-loopback plaintext http:// URL: " + url;
        return resp;
    }

    int64_t deadline = detail::steady_now_ms() + (timeout_ms > 0 ? timeout_ms : 3000);
    ScopedFd sock(connect_tcp(u.host, u.port, remaining_ms(deadline), resp.error));
    if (!sock) return resp;

    std::string req = build_request(method, u, body, content_type, "*/*", bearer_key, extra_headers);
    if (!send_all(sock.get(), req, deadline, resp.error)) return resp;

    ParsedHeaders hdrs;
    std::string leftover;
    if (!read_headers_from_socket(sock.get(), deadline, hdrs, leftover, resp.error)) return resp;
    resp.status_code = hdrs.status_code;
    resp.retry_after_sec = hdrs.retry_after_sec;

    char tmp[8192];
    if (hdrs.chunked) {
        ChunkedDecoder dec;
        auto append_cb = [&](const char* p, size_t n) -> bool {
            resp.body.append(p, n);
            return true;
        };
        if (!leftover.empty()) {
            if (!dec.feed(leftover.data(), leftover.size(), append_cb)) {
                resp.error = "chunked decode error";
                return resp;
            }
        }
        while (!dec.done()) {
            ssize_t n = recv_some(sock.get(), tmp, sizeof(tmp), deadline, resp.error);
            if (n < 0) return resp;
            if (n == 0) break;
            if (!dec.feed(tmp, static_cast<size_t>(n), append_cb)) {
                resp.error = "chunked decode error";
                return resp;
            }
        }
    } else if (hdrs.has_content_length) {
        resp.body.reserve(hdrs.content_length);
        if (!leftover.empty()) {
            size_t take = leftover.size() < hdrs.content_length ? leftover.size() : hdrs.content_length;
            resp.body.append(leftover.data(), take);
        }
        while (resp.body.size() < hdrs.content_length) {
            size_t need = hdrs.content_length - resp.body.size();
            size_t ask = need < sizeof(tmp) ? need : sizeof(tmp);
            ssize_t n = recv_some(sock.get(), tmp, ask, deadline, resp.error);
            if (n < 0) return resp;
            if (n == 0) break;
            resp.body.append(tmp, static_cast<size_t>(n));
        }
    } else {
        resp.body = std::move(leftover);
        for (;;) {
            ssize_t n = recv_some(sock.get(), tmp, sizeof(tmp), deadline, resp.error);
            if (n < 0) return resp;
            if (n == 0) break;
            resp.body.append(tmp, static_cast<size_t>(n));
        }
    }
    return resp;
}

HttpResponse http_request_buffered_retry(
    const std::string& method,
    const std::string& url,
    const std::string& body,
    const std::string& content_type,
    int timeout_ms,
    const std::string& bearer_key,
    const std::vector<std::pair<std::string, std::string>>& extra_headers) {
    constexpr int kMaxRetries = 3; // 4 total attempts
    HttpResponse resp;
    for (int attempt = 0; attempt <= kMaxRetries; ++attempt) {
        if (StreamCancelScope::is_cancelled()) {
            resp = HttpResponse{};
            resp.error = "Cancelled by user";
            return resp;
        }
        resp = http_request_buffered_once(method, url, body, content_type, timeout_ms, bearer_key, extra_headers);
        bool retryable_status = resp.error.empty() && is_retryable_http_status(resp.status_code);
        bool retryable_net = (resp.status_code == 0 && !resp.error.empty() && is_transient_socket_error(resp.error));
        if ((retryable_status || retryable_net) && attempt < kMaxRetries && !StreamCancelScope::is_cancelled()) {
            sleep_retry_backoff_ms(compute_retry_backoff_ms(attempt, retryable_status ? resp.retry_after_sec : -1));
            continue;
        }
        return resp;
    }
    return resp;
}

std::string extract_json_error_detail(const Json& err_obj) {
    if (!err_obj.is_object()) return {};
    std::string msg;
    if (err_obj.get("message").is_string()) {
        msg = trim_http_ws(err_obj.get("message").as_str());
    }
    std::string tag;
    if (err_obj.get("type").is_string() && !err_obj.get("type").as_str().empty()) {
        tag = trim_http_ws(err_obj.get("type").as_str());
    } else if (err_obj.get("status").is_string() && !err_obj.get("status").as_str().empty()) {
        tag = trim_http_ws(err_obj.get("status").as_str());
    }
    if (err_obj.get("code").is_string() && !err_obj.get("code").as_str().empty()) {
        std::string code_s = trim_http_ws(err_obj.get("code").as_str());
        if (tag.empty()) {
            tag = code_s;
        } else if (code_s != tag) {
            tag += "/" + code_s;
        }
    }
    std::string detail;
    if (!tag.empty() && !msg.empty()) {
        if (msg.find(tag) == std::string::npos) {
            detail = "(" + tag + ") " + msg;
        } else {
            detail = msg;
        }
    } else if (!msg.empty()) {
        detail = msg;
    } else if (!tag.empty()) {
        detail = tag;
    }
    if (detail.size() > 512) detail.resize(512);
    return detail;
}

bool http_post_sse_impl(
    const std::string& url,
    const std::string& json_body,
    const std::string& bearer_key,
    const std::vector<std::pair<std::string, std::string>>& extra_headers,
    const std::function<bool(const std::string& event_name, const std::string& data_line)>& on_event,
    std::string& err_out,
    int timeout_ms) {
    err_out.clear();
    ParsedUrl u = parse_http_url(url);
    if (!u.valid) {
        err_out = "unsupported or malformed HTTP URL: " + url;
        return false;
    }
    if ((!bearer_key.empty() || has_credential_headers_http(extra_headers)) &&
        !detail::is_loopback_host_http(u.host)) {
        err_out = "Refusing to send API credentials over non-loopback plaintext http:// URL: " + url;
        return false;
    }

    const int kMaxRetries = detail::SingleAttemptScope::active() ? 0 : 3;

    for (int attempt = 0; attempt <= kMaxRetries; ++attempt) {
        if (StreamCancelScope::is_cancelled()) {
            err_out = "Cancelled by user";
            return false;
        }

        err_out.clear();
        const int64_t inactivity_ms = (timeout_ms > 0 ? timeout_ms : 120000);
        const int64_t total_cap_ms  = std::max<int64_t>(1800000, inactivity_ms * 15);
        const int64_t attempt_start = detail::steady_now_ms();
        const int64_t hard_deadline = detail::SingleAttemptScope::limit(attempt_start + total_cap_ms);
        if (hard_deadline <= attempt_start) {
            err_out = "wall_exceeded";
            return false;
        }
        auto next_step_deadline = [&]() -> int64_t {
            return std::min(hard_deadline, detail::steady_now_ms() + inactivity_ms);
        };
        int64_t deadline = next_step_deadline();
        ScopedFd sock(connect_tcp(u.host, u.port, remaining_ms(deadline), err_out));
        if (!sock) {
            if (is_transient_socket_error(err_out) && attempt < kMaxRetries && !StreamCancelScope::is_cancelled()) {
                sleep_retry_backoff_ms(compute_retry_backoff_ms(attempt, -1));
                continue;
            }
            return false;
        }

        std::string req = build_request("POST", u, json_body, "application/json", "text/event-stream",
                                        bearer_key, extra_headers);
        deadline = next_step_deadline();
        if (!send_all(sock.get(), req, deadline, err_out)) {
            if (is_transient_socket_error(err_out) && attempt < kMaxRetries && !StreamCancelScope::is_cancelled()) {
                sleep_retry_backoff_ms(compute_retry_backoff_ms(attempt, -1));
                continue;
            }
            return false;
        }

        ParsedHeaders hdrs;
        std::string leftover;
        deadline = next_step_deadline();
        if (!read_headers_from_socket(sock.get(), deadline, hdrs, leftover, err_out)) {
            if (is_transient_socket_error(err_out) && attempt < kMaxRetries && !StreamCancelScope::is_cancelled()) {
                sleep_retry_backoff_ms(compute_retry_backoff_ms(attempt, -1));
                continue;
            }
            return false;
        }

        if (hdrs.status_code < 200 || hdrs.status_code >= 300) {
            std::string err_body = read_error_body_from_socket(sock.get(), hdrs, leftover, next_step_deadline());
            if (is_retryable_http_status(hdrs.status_code) && attempt < kMaxRetries &&
                !StreamCancelScope::is_cancelled()) {
                sleep_retry_backoff_ms(compute_retry_backoff_ms(attempt, hdrs.retry_after_sec));
                continue;
            }
            err_out = extract_http_error_message(hdrs.status_code, err_body);
            return false;
        }

        std::string line_buf;
        std::string cur_event;
        bool stopped_by_cb = false;

        auto process_line = [&](std::string line) -> bool {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) {
                cur_event.clear();
                return true;
            }
            if (line.rfind("event:", 0) == 0) {
                cur_event = trim_http_ws(line.substr(6));
                return true;
            }
            if (line.rfind("data:", 0) == 0) {
                std::string payload = line.substr(5);
                if (!payload.empty() && payload[0] == ' ') payload.erase(0, 1);
                if (on_event && !on_event(cur_event, payload)) {
                    stopped_by_cb = true;
                    return false;
                }
            }
            return true;
        };

        auto feed_sse_bytes = [&](const char* p, size_t n) -> bool {
            line_buf.append(p, n);
            for (;;) {
                auto nl = line_buf.find('\n');
                if (nl == std::string::npos) break;
                std::string line = line_buf.substr(0, nl);
                line_buf.erase(0, nl + 1);
                if (!process_line(std::move(line))) return false;
            }
            return true;
        };

        char tmp[4096];
        if (hdrs.chunked) {
            ChunkedDecoder dec;
            if (!leftover.empty()) {
                if (!dec.feed(leftover.data(), leftover.size(), feed_sse_bytes)) {
                    if (stopped_by_cb) return true;
                    err_out = "chunked SSE decode error";
                    return false;
                }
            }
            while (!dec.done() && !stopped_by_cb) {
                // H12: Reset inactivity/stall deadline on every forward recv() progress,
                // capped by hard_deadline so healthy slow streams never abort at 120s.
                ssize_t n = recv_some(sock.get(), tmp, sizeof(tmp), next_step_deadline(), err_out);
                if (n < 0) return false;
                if (n == 0) {
                    err_out = "connection closed before SSE body complete";
                    return false;
                }
                if (!dec.feed(tmp, static_cast<size_t>(n), feed_sse_bytes)) {
                    if (stopped_by_cb) return true;
                    err_out = "chunked SSE decode error";
                    return false;
                }
            }
        } else if (hdrs.has_content_length) {
            size_t consumed = 0;
            if (!leftover.empty()) {
                size_t take = leftover.size() < hdrs.content_length ? leftover.size() : hdrs.content_length;
                consumed += take;
                if (!feed_sse_bytes(leftover.data(), take)) {
                    return stopped_by_cb;
                }
            }
            while (consumed < hdrs.content_length && !stopped_by_cb) {
                size_t need = hdrs.content_length - consumed;
                size_t ask = need < sizeof(tmp) ? need : sizeof(tmp);
                ssize_t n = recv_some(sock.get(), tmp, ask, next_step_deadline(), err_out);
                if (n < 0) return false;
                if (n == 0) {
                    err_out = "connection closed before SSE body complete";
                    return false;
                }
                consumed += static_cast<size_t>(n);
                if (!feed_sse_bytes(tmp, static_cast<size_t>(n))) {
                    return stopped_by_cb;
                }
            }
        } else {
            if (!leftover.empty()) {
                if (!feed_sse_bytes(leftover.data(), leftover.size())) {
                    return stopped_by_cb;
                }
            }
            while (!stopped_by_cb) {
                ssize_t n = recv_some(sock.get(), tmp, sizeof(tmp), next_step_deadline(), err_out);
                if (n < 0) return false;
                if (n == 0) break;
                if (!feed_sse_bytes(tmp, static_cast<size_t>(n))) {
                    return stopped_by_cb;
                }
            }
        }

        if (!stopped_by_cb && !line_buf.empty()) {
            process_line(std::move(line_buf));
        }
        return true;
    }
    return false;
}

} // namespace

bool is_retryable_http_status(int status_code) {
    return status_code == 429 || (status_code >= 500 && status_code <= 599);
}

namespace {

int64_t days_from_civil_utc(int y, unsigned m, unsigned d) {
    y -= (m <= 2);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

bool parse_imf_fixdate_utc(const std::string& s, int64_t& epoch_sec_out) {
    // RFC 9110 IMF-fixdate: "Sun, 13 Dec 2026 03:30:00 GMT" (locale-independent ASCII parser).
    static const char* kDays[7] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};
    static const char* kMonths[12] = {
        "jan", "feb", "mar", "apr", "may", "jun",
        "jul", "aug", "sep", "oct", "nov", "dec"
    };

    auto comma = s.find(',');
    if (comma == std::string::npos || comma < 3) return false;
    std::string dow = to_lower_ascii(trim_http_ws(s.substr(0, comma)));
    bool dow_ok = false;
    for (const char* d : kDays) {
        if (dow == d) { dow_ok = true; break; }
    }
    if (!dow_ok) return false;

    // Split remainder by whitespace: <day> <mon> <year> <HH:MM:SS> <GMT>
    std::vector<std::string> tok;
    size_t i = comma + 1;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
        if (i >= s.size()) break;
        size_t j = i;
        while (j < s.size() && s[j] != ' ' && s[j] != '\t') ++j;
        tok.push_back(s.substr(i, j - i));
        i = j;
    }
    if (tok.size() != 5) return false;

    auto parse_uint = [](const std::string& t, int min_v, int max_v, int& out) -> bool {
        if (t.empty() || t.size() > 4) return false;
        int v = 0;
        for (char c : t) {
            if (c < '0' || c > '9') return false;
            v = v * 10 + (c - '0');
        }
        if (v < min_v || v > max_v) return false;
        out = v;
        return true;
    };

    int day = 0, year = 0;
    if (!parse_uint(tok[0], 1, 31, day)) return false;
    std::string mon_s = to_lower_ascii(tok[1]);
    int month = 0;
    for (int m = 0; m < 12; ++m) {
        if (mon_s == kMonths[m]) { month = m + 1; break; }
    }
    if (month == 0) return false;
    if (!parse_uint(tok[2], 1970, 9999, year)) return false;

    const std::string& hms = tok[3];
    if (hms.size() != 8 || hms[2] != ':' || hms[5] != ':') return false;
    int hour = 0, minute = 0, second = 0;
    if (!parse_uint(hms.substr(0, 2), 0, 23, hour) ||
        !parse_uint(hms.substr(3, 2), 0, 59, minute) ||
        !parse_uint(hms.substr(6, 2), 0, 60, second)) {
        return false;
    }
    if (second == 60) second = 59; // clamp leap second

    std::string tz = to_lower_ascii(tok[4]);
    if (tz != "gmt" && tz != "utc") return false;

    static const int kDaysInMonth[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int max_day = kDaysInMonth[month - 1];
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || (year % 400 == 0))) {
        max_day = 29;
    }
    if (day > max_day) return false;

    const int64_t days = days_from_civil_utc(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
    epoch_sec_out = days * 86400 + static_cast<int64_t>(hour) * 3600 +
                    static_cast<int64_t>(minute) * 60 + static_cast<int64_t>(second);
    return true;
}

} // namespace

int parse_retry_after_seconds(const std::string& header_value) {
    std::string s = trim_http_ws(header_value);
    if (s.empty()) return -1;

    bool all_digits = true;
    for (char c : s) {
        if (c < '0' || c > '9') {
            all_digits = false;
            break;
        }
    }
    if (all_digits) {
        try {
            long long sec = std::stoll(s);
            if (sec < 0) return 0;
            if (sec > 60) return 60;
            return static_cast<int>(sec);
        } catch (...) {
            return -1;
        }
    }

    int64_t target_epoch = 0;
    if (parse_imf_fixdate_utc(s, target_epoch)) {
        const int64_t now_epoch = static_cast<int64_t>(std::time(nullptr));
        int64_t diff = target_epoch - now_epoch;
        if (diff <= 0) return 0;
        if (diff > 60) return 60;
        return static_cast<int>(diff);
    }

    return -1;
}

int compute_retry_backoff_ms(int attempt_index, int retry_after_sec) {
    int base_ms = 500;
    if (const char* env = std::getenv("MAKO_RETRY_BASE_MS"); env && *env) {
        try {
            int parsed = std::stoi(env);
            if (parsed >= 0) base_ms = std::min(parsed, 30000);
        } catch (...) {}
    }

    if (retry_after_sec >= 0) {
        const int clamped_sec = std::clamp(retry_after_sec, 0, 60);
        return clamped_sec * 1000;
    }

    const int shift = std::clamp(attempt_index, 0, 6);
    int exp_ms = base_ms * (1 << shift);
    if (exp_ms > 30000) exp_ms = 30000;

    int jitter = 0;
    const int jitter_range = base_ms > 1 ? (base_ms / 2) : 0;
    if (jitter_range > 0) {
        thread_local uint32_t rng = 0x9E3779B9u ^ static_cast<uint32_t>(detail::steady_now_ms());
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        jitter = static_cast<int>(rng % static_cast<uint32_t>(jitter_range + 1));
    }
    return std::min(30000, exp_ms + jitter);
}

void sleep_retry_backoff_ms(int delay_ms) {
    if (delay_ms <= 0) return;
    const int64_t end_ms = detail::steady_now_ms() + delay_ms;
    while (detail::steady_now_ms() < end_ms) {
        if (StreamCancelScope::is_cancelled()) return;
        int64_t rem = end_ms - detail::steady_now_ms();
        if (rem <= 0) break;
        int64_t slice = rem < 10 ? rem : 10;
        std::this_thread::sleep_for(std::chrono::milliseconds(slice));
    }
}

std::string extract_http_error_message(int status_code, const std::string& raw_body) {
    std::string trimmed = trim_http_ws(raw_body);
    std::string detail;

    if (!trimmed.empty()) {
        Json j;
        if (Json::try_parse(trimmed, j)) {
            if (j.is_object()) {
                if (j.get("error").is_object()) {
                    detail = extract_json_error_detail(j.get("error"));
                } else if (j.get("error").is_string() && !j.get("error").as_str().empty()) {
                    detail = trim_http_ws(j.get("error").as_str());
                } else if (j.get("message").is_string() && !j.get("message").as_str().empty()) {
                    detail = trim_http_ws(j.get("message").as_str());
                }
            } else if (j.is_array() && !j.as_arr().empty() && j.as_arr()[0].is_object() &&
                       j.as_arr()[0].get("error").is_object()) {
                detail = extract_json_error_detail(j.as_arr()[0].get("error"));
            }
        }
        if (detail.empty()) {
            detail = trimmed.substr(0, 512);
            for (char& c : detail) {
                if (c == '\r' || c == '\n') c = ' ';
            }
        }
        if (detail.size() > 512) detail.resize(512);
    }

    if (status_code > 0) {
        return "HTTP " + std::to_string(status_code) + (detail.empty() ? "" : (": " + detail));
    }
    return detail.empty() ? std::string("HTTP request failed") : detail;
}

HttpResponse http_get(const std::string& url,
                      int timeout_ms,
                      const std::string& bearer_key) {
    return http_request_buffered_once("GET", url, "", "", timeout_ms, bearer_key, {});
}

HttpResponse http_post_json(const std::string& url,
                            const std::string& json_body,
                            int timeout_ms,
                            const std::string& bearer_key) {
    return http_request_buffered_retry("POST", url, json_body, "application/json",
                                       timeout_ms, bearer_key, {});
}

HttpResponse http_post_json_headers(
    const std::string& url,
    const std::string& json_body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    int timeout_ms) {
    return http_request_buffered_retry("POST", url, json_body, "application/json",
                                       timeout_ms, "", headers);
}

bool http_post_sse(const std::string& url,
                   const std::string& json_body,
                   const std::function<bool(const std::string& data_line)>& on_data,
                   std::string& err_out,
                   int timeout_ms,
                   const std::string& bearer_key) {
    return http_post_sse_impl(
        url, json_body, bearer_key, {},
        [&](const std::string& /*event_name*/, const std::string& data_line) -> bool {
            return on_data ? on_data(data_line) : true;
        },
        err_out, timeout_ms);
}

bool http_post_sse_headers(
    const std::string& url,
    const std::string& json_body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::function<bool(const std::string& event_name, const std::string& data_line)>& on_event,
    std::string& err_out,
    int timeout_ms) {
    return http_post_sse_impl(url, json_body, "", headers, on_event, err_out, timeout_ms);
}

} // namespace wh
