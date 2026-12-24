#include "harness/cli_providers.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace wh {

std::vector<std::string> split_cli_args(const std::string& args_str) {
    std::vector<std::string> out;
    std::string cur;
    bool in_single = false;
    bool in_double = false;
    bool has_token = false;

    for (size_t i = 0; i < args_str.size(); ++i) {
        char c = args_str[i];
        if (in_single) {
            if (c == '\'') {
                in_single = false;
            } else {
                cur.push_back(c);
            }
            has_token = true;
        } else if (in_double) {
            if (c == '"') {
                in_double = false;
            } else if (c == '\\' && i + 1 < args_str.size()) {
                char next = args_str[i + 1];
                if (next == '"' || next == '\\' || next == '$' || next == '`') {
                    cur.push_back(next);
                    ++i;
                } else {
                    cur.push_back(c);
                }
            } else {
                cur.push_back(c);
            }
            has_token = true;
        } else {
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (has_token) {
                    out.push_back(std::move(cur));
                    cur.clear();
                    has_token = false;
                }
            } else if (c == '\'') {
                in_single = true;
                has_token = true;
            } else if (c == '"') {
                in_double = true;
                has_token = true;
            } else if (c == '\\' && i + 1 < args_str.size()) {
                cur.push_back(args_str[++i]);
                has_token = true;
            } else {
                cur.push_back(c);
                has_token = true;
            }
        }
    }
    if (has_token) {
        out.push_back(std::move(cur));
    }
    return out;
}

namespace {

uint32_t clamp_u32(int64_t v) {
    return v <= 0 ? 0u : static_cast<uint32_t>(v);
}

int64_t now_steady_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int remaining_ms(int64_t deadline_ms) {
    int64_t rem = deadline_ms - now_steady_ms();
    if (rem <= 0) return 0;
    return rem > 600000 ? 600000 : static_cast<int>(rem);
}

#ifndef _WIN32
void ensure_sigpipe_ignored() {
    static std::once_flag once;
    std::call_once(once, []() {
        struct sigaction sa{};
        if (::sigaction(SIGPIPE, nullptr, &sa) == 0 && sa.sa_handler == SIG_DFL) {
            sa.sa_handler = SIG_IGN;
            sigemptyset(&sa.sa_mask);
            sa.sa_flags = 0;
            ::sigaction(SIGPIPE, &sa, nullptr);
        }
    });
}

void set_nonblock(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

void set_cloexec(int fd) {
    int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

struct ParsedHttpUrl {
    std::string host;
    std::string port;
    std::string path;
    bool        valid = false;
};

ParsedHttpUrl parse_plain_http_url(const std::string& url) {
    ParsedHttpUrl out;
    auto scheme_pos = url.find("://");
    if (scheme_pos == std::string::npos) return out;
    std::string scheme = url.substr(0, scheme_pos);
    for (char& c : scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (scheme != "http") return out;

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

class ScopedSocketFd {
    int fd_ = -1;
public:
    explicit ScopedSocketFd(int fd = -1) : fd_(fd) {}
    ~ScopedSocketFd() { if (fd_ >= 0) ::close(fd_); }
    ScopedSocketFd(const ScopedSocketFd&) = delete;
    ScopedSocketFd& operator=(const ScopedSocketFd&) = delete;
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }
};

int connect_tcp_nonblock(const std::string& host, const std::string& port,
                         int timeout_ms, std::string& err_out) {
    struct addrinfo hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = nullptr;
    int gai = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
    if (gai != 0 || !res) {
        err_out = std::string("getaddrinfo failed: ") + ::gai_strerror(gai);
        return -1;
    }

    int64_t deadline = now_steady_ms() + (timeout_ms > 0 ? timeout_ms : 3000);
    int connected_fd = -1;
    std::string last_err = "connect failed";

    for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        int fd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) {
            last_err = std::string("socket failed: ") + std::strerror(errno);
            continue;
        }
        set_nonblock(fd);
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
            struct pollfd pfd{fd, POLLOUT, 0};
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
    }

    ::freeaddrinfo(res);
    if (connected_fd < 0) err_out = last_err;
    return connected_fd;
}

bool send_all_nb(int fd, const std::string& data, int64_t deadline_ms, std::string& err_out) {
    size_t sent = 0;
    while (sent < data.size()) {
        int rem = remaining_ms(deadline_ms);
        if (rem <= 0) {
            err_out = "send timed out";
            return false;
        }
        struct pollfd pfd{fd, POLLOUT, 0};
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
    }
    return true;
}

ssize_t recv_some_nb(int fd, char* buf, size_t cap, int64_t deadline_ms, std::string& err_out) {
    for (;;) {
        int rem = remaining_ms(deadline_ms);
        if (rem <= 0) {
            err_out = "recv timed out";
            return -1;
        }
        struct pollfd pfd{fd, POLLIN, 0};
        int prc = ::poll(&pfd, 1, rem);
        if (prc < 0) {
            if (errno == EINTR) continue;
            err_out = std::string("poll recv failed: ") + std::strerror(errno);
            return -1;
        }
        if (prc == 0) {
            err_out = "recv timed out";
            return -1;
        }
        ssize_t n = ::recv(fd, buf, cap, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            err_out = std::string("recv failed: ") + std::strerror(errno);
            return -1;
        }
        return n;
    }
}

struct RespHeaders {
    int    status_code = 0;
    bool   chunked = false;
    bool   has_content_length = false;
    size_t content_length = 0;
};

std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim_hdr_ws(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool parse_http_resp_headers(const std::string& raw, RespHeaders& out) {
    size_t line_end = raw.find("\r\n");
    std::string status_line = (line_end == std::string::npos) ? raw : raw.substr(0, line_end);
    auto sp1 = status_line.find(' ');
    if (sp1 == std::string::npos) return false;
    while (sp1 < status_line.size() && status_line[sp1] == ' ') ++sp1;
    if (sp1 + 3 > status_line.size()) return false;
    int code = 0;
    for (int i = 0; i < 3; ++i) {
        char ch = status_line[sp1 + static_cast<size_t>(i)];
        if (ch < '0' || ch > '9') return false;
        code = code * 10 + (ch - '0');
    }
    out.status_code = code;

    if (line_end == std::string::npos) return true;
    size_t pos = line_end + 2;
    while (pos < raw.size()) {
        size_t next = raw.find("\r\n", pos);
        std::string line = (next == std::string::npos) ? raw.substr(pos) : raw.substr(pos, next - pos);
        pos = (next == std::string::npos) ? raw.size() : next + 2;
        if (line.empty()) continue;
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = lower_ascii(trim_hdr_ws(line.substr(0, colon)));
        std::string val = trim_hdr_ws(line.substr(colon + 1));
        if (key == "transfer-encoding" && lower_ascii(val).find("chunked") != std::string::npos) {
            out.chunked = true;
        } else if (key == "content-length") {
            try {
                out.content_length = static_cast<size_t>(std::stoull(val));
                out.has_content_length = true;
            } catch (...) {
                out.has_content_length = false;
            }
        }
    }
    return true;
}

bool read_http_resp_headers(int fd, int64_t deadline_ms, RespHeaders& hdrs,
                            std::string& leftover, std::string& err_out) {
    std::string raw;
    char tmp[4096];
    constexpr size_t kMaxHdrBytes = 65536;
    for (;;) {
        auto end_pos = raw.find("\r\n\r\n");
        if (end_pos != std::string::npos) {
            leftover = raw.substr(end_pos + 4);
            if (!parse_http_resp_headers(raw.substr(0, end_pos), hdrs)) {
                err_out = "malformed HTTP response headers";
                return false;
            }
            return true;
        }
        if (raw.size() >= kMaxHdrBytes) {
            err_out = "HTTP response headers too large";
            return false;
        }
        ssize_t n = recv_some_nb(fd, tmp, sizeof(tmp), deadline_ms, err_out);
        if (n < 0) return false;
        if (n == 0) {
            err_out = "connection closed before HTTP headers complete";
            return false;
        }
        raw.append(tmp, static_cast<size_t>(n));
    }
}

class LocalChunkedDecoder {
    enum class State { SizeLine, Data, DataCrLf, Trailers, Done, Error };
    State       state_ = State::SizeLine;
    std::string buf_;
    size_t      rem_ = 0;

public:
    bool done() const { return state_ == State::Done; }

    bool feed(const char* data, size_t len, const std::function<bool(const char*, size_t)>& on_bytes) {
        buf_.append(data, len);
        for (;;) {
            if (state_ == State::Done || state_ == State::Error) return state_ == State::Done;
            if (state_ == State::SizeLine) {
                auto crlf = buf_.find("\r\n");
                if (crlf == std::string::npos) return true;
                std::string sz_s = buf_.substr(0, crlf);
                buf_.erase(0, crlf + 2);
                auto semi = sz_s.find(';');
                if (semi != std::string::npos) sz_s.resize(semi);
                sz_s = trim_hdr_ws(sz_s);
                if (sz_s.empty()) { state_ = State::Error; return false; }
                size_t sz = 0;
                for (char c : sz_s) {
                    sz <<= 4;
                    if (c >= '0' && c <= '9') sz |= static_cast<size_t>(c - '0');
                    else if (c >= 'a' && c <= 'f') sz |= static_cast<size_t>(c - 'a' + 10);
                    else if (c >= 'A' && c <= 'F') sz |= static_cast<size_t>(c - 'A' + 10);
                    else { state_ = State::Error; return false; }
                }
                rem_ = sz;
                state_ = (sz == 0) ? State::Trailers : State::Data;
            } else if (state_ == State::Data) {
                if (buf_.empty()) return true;
                size_t take = std::min(buf_.size(), rem_);
                if (!on_bytes(buf_.data(), take)) return false;
                buf_.erase(0, take);
                rem_ -= take;
                if (rem_ == 0) state_ = State::DataCrLf;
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
                auto end_tr = buf_.find("\r\n\r\n");
                if (end_tr != std::string::npos) {
                    buf_.erase(0, end_tr + 4);
                    state_ = State::Done;
                    return true;
                }
                return true;
            }
        }
    }
};

std::string build_post_request_with_headers(
    const ParsedHttpUrl& u,
    const std::string& body,
    const std::string& accept,
    const std::vector<std::pair<std::string, std::string>>& headers) {
    std::string req;
    req.reserve(384 + body.size());
    req += "POST " + u.path + " HTTP/1.1\r\n";
    req += "Host: " + u.host;
    if (u.port != "80") req += ":" + u.port;
    req += "\r\n";
    req += "User-Agent: mako-harness/4.0\r\n";
    if (!accept.empty()) req += "Accept: " + accept + "\r\n";
    req += "Content-Type: application/json\r\n";
    for (const auto& [hk, hv] : headers) {
        if (!hk.empty()) {
            req += hk + ": " + hv + "\r\n";
        }
    }
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    req += "Connection: close\r\n\r\n";
    req += body;
    return req;
}
#endif

} // namespace

namespace cli_detail {

std::string escape_curl_config_value(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:   out.push_back(c); break;
        }
    }
    return out;
}

std::string build_native_curl_config(
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& json_body,
    bool sse) {
    std::string cfg;
    cfg.reserve(256 + json_body.size());
    cfg += "url = \"" + escape_curl_config_value(url) + "\"\n";
    cfg += "request = \"POST\"\n";
    cfg += "header = \"Content-Type: application/json\"\n";
    if (sse) {
        cfg += "header = \"Accept: text/event-stream\"\n";
    }
    for (const auto& [hk, hv] : headers) {
        if (!hk.empty()) {
            cfg += "header = \"" + escape_curl_config_value(hk + ": " + hv) + "\"\n";
        }
    }
    cfg += "data-raw = \"" + escape_curl_config_value(json_body) + "\"\n";
    return cfg;
}

HttpResponse http_post_json_with_headers(
    const std::string& url,
    const std::string& json_body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    int timeout_ms) {
    HttpResponse resp;
#ifdef _WIN32
    (void)url;
    (void)json_body;
    (void)headers;
    (void)timeout_ms;
    resp.error = "POSIX HTTP helper is stubbed on _WIN32";
    return resp;
#else
    ParsedHttpUrl u = parse_plain_http_url(url);
    if (!u.valid) {
        resp.error = "unsupported or malformed HTTP URL: " + url;
        return resp;
    }

    int64_t deadline = now_steady_ms() + (timeout_ms > 0 ? timeout_ms : 60000);
    ScopedSocketFd sock(connect_tcp_nonblock(u.host, u.port, remaining_ms(deadline), resp.error));
    if (!sock) return resp;

    std::string req = build_post_request_with_headers(u, json_body, "*/*", headers);
    if (!send_all_nb(sock.get(), req, deadline, resp.error)) return resp;

    RespHeaders hdrs;
    std::string leftover;
    if (!read_http_resp_headers(sock.get(), deadline, hdrs, leftover, resp.error)) return resp;
    resp.status_code = hdrs.status_code;

    char tmp[8192];
    if (hdrs.chunked) {
        LocalChunkedDecoder dec;
        auto append_cb = [&](const char* p, size_t n) -> bool {
            resp.body.append(p, n);
            return true;
        };
        if (!leftover.empty() && !dec.feed(leftover.data(), leftover.size(), append_cb)) {
            resp.error = "chunked decode error";
            return resp;
        }
        while (!dec.done()) {
            ssize_t n = recv_some_nb(sock.get(), tmp, sizeof(tmp), deadline, resp.error);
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
            size_t take = std::min(leftover.size(), hdrs.content_length);
            resp.body.append(leftover.data(), take);
        }
        while (resp.body.size() < hdrs.content_length) {
            size_t need = hdrs.content_length - resp.body.size();
            ssize_t n = recv_some_nb(sock.get(), tmp, std::min(need, sizeof(tmp)), deadline, resp.error);
            if (n < 0) return resp;
            if (n == 0) break;
            resp.body.append(tmp, static_cast<size_t>(n));
        }
    } else {
        resp.body = std::move(leftover);
        for (;;) {
            ssize_t n = recv_some_nb(sock.get(), tmp, sizeof(tmp), deadline, resp.error);
            if (n < 0) return resp;
            if (n == 0) break;
            resp.body.append(tmp, static_cast<size_t>(n));
        }
    }
    return resp;
#endif
}

bool http_post_sse_with_headers(
    const std::string& url,
    const std::string& json_body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::function<bool(const std::string& event_name, const std::string& data_line)>& on_event,
    std::string& err_out,
    int timeout_ms) {
    err_out.clear();
#ifdef _WIN32
    (void)url;
    (void)json_body;
    (void)headers;
    (void)on_event;
    (void)timeout_ms;
    err_out = "POSIX HTTP SSE helper is stubbed on _WIN32";
    return false;
#else
    ParsedHttpUrl u = parse_plain_http_url(url);
    if (!u.valid) {
        err_out = "unsupported or malformed HTTP URL: " + url;
        return false;
    }

    const int64_t inactivity_ms = (timeout_ms > 0 ? timeout_ms : 120000);
    const int64_t total_cap_ms  = std::max<int64_t>(1800000, inactivity_ms * 15);
    const int64_t hard_deadline = now_steady_ms() + total_cap_ms;
    auto next_step_deadline = [&]() -> int64_t {
        return std::min(hard_deadline, now_steady_ms() + inactivity_ms);
    };

    int64_t deadline = next_step_deadline();
    ScopedSocketFd sock(connect_tcp_nonblock(u.host, u.port, remaining_ms(deadline), err_out));
    if (!sock) return false;

    std::string req = build_post_request_with_headers(u, json_body, "text/event-stream", headers);
    deadline = next_step_deadline();
    if (!send_all_nb(sock.get(), req, deadline, err_out)) return false;

    RespHeaders hdrs;
    std::string leftover;
    deadline = next_step_deadline();
    if (!read_http_resp_headers(sock.get(), deadline, hdrs, leftover, err_out)) return false;

    if (hdrs.status_code < 200 || hdrs.status_code >= 300) {
        std::string err_body = leftover;
        char tmp[2048];
        while (err_body.size() < 4096) {
            std::string dummy_err;
            ssize_t n = recv_some_nb(sock.get(), tmp, sizeof(tmp), now_steady_ms() + 1000, dummy_err);
            if (n <= 0) break;
            err_body.append(tmp, static_cast<size_t>(n));
        }
        err_out = "HTTP " + std::to_string(hdrs.status_code) +
                  (err_body.empty() ? "" : (": " + err_body.substr(0, 512)));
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
            cur_event = trim_hdr_ws(line.substr(6));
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

    auto feed_bytes = [&](const char* p, size_t n) -> bool {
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
        LocalChunkedDecoder dec;
        if (!leftover.empty() && !dec.feed(leftover.data(), leftover.size(), feed_bytes)) {
            if (stopped_by_cb) return true;
            err_out = "chunked SSE decode error";
            return false;
        }
        while (!dec.done() && !stopped_by_cb) {
            ssize_t n = recv_some_nb(sock.get(), tmp, sizeof(tmp), next_step_deadline(), err_out);
            if (n < 0) return false;
            if (n == 0) break;
            if (!dec.feed(tmp, static_cast<size_t>(n), feed_bytes)) {
                if (stopped_by_cb) return true;
                err_out = "chunked SSE decode error";
                return false;
            }
        }
    } else if (hdrs.has_content_length) {
        size_t consumed = 0;
        if (!leftover.empty()) {
            size_t take = std::min(leftover.size(), hdrs.content_length);
            consumed += take;
            if (!feed_bytes(leftover.data(), take)) return stopped_by_cb;
        }
        while (consumed < hdrs.content_length && !stopped_by_cb) {
            size_t need = hdrs.content_length - consumed;
            ssize_t n = recv_some_nb(sock.get(), tmp, std::min(need, sizeof(tmp)), next_step_deadline(), err_out);
            if (n < 0) return false;
            if (n == 0) break;
            consumed += static_cast<size_t>(n);
            if (!feed_bytes(tmp, static_cast<size_t>(n))) return stopped_by_cb;
        }
    } else {
        if (!leftover.empty() && !feed_bytes(leftover.data(), leftover.size())) {
            return stopped_by_cb;
        }
        while (!stopped_by_cb) {
            ssize_t n = recv_some_nb(sock.get(), tmp, sizeof(tmp), next_step_deadline(), err_out);
            if (n < 0) return false;
            if (n == 0) break;
            if (!feed_bytes(tmp, static_cast<size_t>(n))) return stopped_by_cb;
        }
    }

    if (!stopped_by_cb && !line_buf.empty()) {
        process_line(std::move(line_buf));
    }
    return true;
#endif
}

bool parse_usage_json(const Json& u, UsageStats& out, bool anthropic_additive) {
    if (!u.is_object()) return false;
    bool found = false;

    uint32_t prompt = 0;
    uint32_t cached = 0;
    uint32_t completion = 0;

    if (anthropic_additive && (u.has("input_tokens") || u.has("cache_read_input_tokens") ||
                               u.has("cache_creation_input_tokens") || u.has("output_tokens"))) {
        uint32_t inp   = clamp_u32(u.get("input_tokens").as_int(0));
        uint32_t cread = clamp_u32(u.get("cache_read_input_tokens").as_int(0));
        uint32_t cwrit = clamp_u32(u.get("cache_creation_input_tokens").as_int(0));
        prompt     = inp + cread + cwrit;
        cached     = cread;
        completion = clamp_u32(u.get("output_tokens").as_int(0));
        found = true;
    } else if (u.has("prompt_tokens") || u.has("completion_tokens")) {
        prompt     = clamp_u32(u.get("prompt_tokens").as_int(0));
        completion = clamp_u32(u.get("completion_tokens").as_int(0));
        if (u.has("prompt_tokens_details") && u.get("prompt_tokens_details").is_object()) {
            cached = clamp_u32(u.get("prompt_tokens_details").get("cached_tokens").as_int(0));
        } else if (u.has("cached_tokens")) {
            cached = clamp_u32(u.get("cached_tokens").as_int(0));
        } else if (u.has("cached_input_tokens")) {
            cached = clamp_u32(u.get("cached_input_tokens").as_int(0));
        }
        prompt = std::max(prompt, cached);
        found = true;
    } else if (u.has("input_tokens") || u.has("output_tokens")) {
        uint32_t inp = clamp_u32(u.get("input_tokens").as_int(0));
        completion   = clamp_u32(u.get("output_tokens").as_int(0));
        if (u.has("input_tokens_details") && u.get("input_tokens_details").is_object()) {
            cached = clamp_u32(u.get("input_tokens_details").get("cached_tokens").as_int(0));
            prompt = std::max(inp, cached);
        } else if (u.has("cached_input_tokens")) {
            cached = clamp_u32(u.get("cached_input_tokens").as_int(0));
            prompt = std::max(inp, cached);
        } else if (u.has("cache_read_input_tokens")) {
            uint32_t cread = clamp_u32(u.get("cache_read_input_tokens").as_int(0));
            uint32_t cwrit = clamp_u32(u.get("cache_creation_input_tokens").as_int(0));
            cached = cread;
            prompt = inp + cread + cwrit;
        } else if (u.has("cache_read_tokens")) {
            uint32_t cread = clamp_u32(u.get("cache_read_tokens").as_int(0));
            cached = cread;
            prompt = std::max(inp, cread);
        } else if (u.has("cached_tokens")) {
            cached = clamp_u32(u.get("cached_tokens").as_int(0));
            prompt = std::max(inp, cached);
        } else {
            prompt = inp;
        }
        found = true;
    } else if (u.has("promptTokenCount") || u.has("candidatesTokenCount")) {
        prompt     = clamp_u32(u.get("promptTokenCount").as_int(0));
        completion = clamp_u32(u.get("candidatesTokenCount").as_int(0));
        cached     = clamp_u32(u.get("cachedContentTokenCount").as_int(0));
        prompt     = std::max(prompt, cached);
        found = true;
    }

    if (found) {
        out.prompt_tokens     = prompt;
        out.cached_tokens     = cached;
        out.completion_tokens = completion;
    }
    out.billed_usd = provider_billed_usd(u);
    out.measured = found;
    return found || out.billed_usd.has_value();
}

struct OpenAISseToolReassemblyState {
    std::unordered_map<std::string, int> id_to_slot;
    std::map<int, int>                   wire_index_to_slot;
    std::map<std::pair<int, int>, int>   wire_ordinal_to_slot;
    int                                  next_slot = 0;
};

static std::mutex g_sse_reasm_mu;
static std::unordered_map<const void*, OpenAISseToolReassemblyState> g_sse_reasm_states;

static void clear_sse_reasm_state(const std::map<int, ToolCall>& pending_calls) {
    std::lock_guard<std::mutex> lk(g_sse_reasm_mu);
    g_sse_reasm_states.erase(&pending_calls);
}

bool parse_openai_sse_data_line(
    const std::string& data_line,
    std::map<int, ToolCall>& pending_calls,
    bool& emitted_done,
    const std::function<void(const ProviderChunk&)>& on_chunk) {
    if (pending_calls.empty()) {
        clear_sse_reasm_state(pending_calls);
    }

    auto is_valid_tool_call = [](const ToolCall& tc) -> bool {
        if (tc.name.empty()) return false;
        if (tc.arguments_json.empty()) return true;
        Json parsed;
        return Json::try_parse(tc.arguments_json, parsed) && parsed.is_object();
    };

    auto flush_tool_calls = [&](ProviderChunk& chunk, bool is_truncated) {
        if (!pending_calls.empty()) {
            for (auto& [idx, tc] : pending_calls) {
                if (tc.id.empty()) {
                    tc.id = "call_" + std::to_string(idx);
                }
                if (tc.name.empty()) {
                    if (tc.arguments_json.empty()) continue;
                    tc.name = "unknown_tool";
                }
                const bool valid_json = is_valid_tool_call(tc);
                if ((is_truncated || !valid_json) &&
                    tc.arguments_json.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) != 0) {
                    tc.arguments_json = "__MAKO_TRUNCATED_TOOL_CALL__:" + tc.arguments_json;
                }
                chunk.tool_calls.push_back(std::move(tc));
            }
            pending_calls.clear();
        }
        clear_sse_reasm_state(pending_calls);
    };

    if (data_line.empty()) return true;
    if (data_line == "[DONE]") {
        ProviderChunk done_chunk;
        flush_tool_calls(done_chunk, false);
        done_chunk.done = true;
        emitted_done = true;
        if (on_chunk) on_chunk(done_chunk);
        return false;
    }

    Json obj;
    if (!Json::try_parse(data_line, obj) || !obj.is_object()) {
        return true;
    }

    ProviderChunk chunk;
    bool should_emit = false;

    if (obj.has("choices") && obj.get("choices").is_array() && !obj.get("choices").as_arr().empty()) {
        const Json& choice = obj.get("choices").as_arr()[0];
        if (choice.has("delta") && choice.get("delta").is_object()) {
            const Json& delta = choice.get("delta");
            if (delta.get("content").is_string()) {
                chunk.content_delta = delta.get("content").as_str();
                if (!chunk.content_delta.empty()) should_emit = true;
            }
            if (delta.get("reasoning_content").is_string()) {
                chunk.reasoning_delta = delta.get("reasoning_content").as_str();
                if (!chunk.reasoning_delta.empty()) should_emit = true;
            } else if (delta.get("reasoning").is_string()) {
                chunk.reasoning_delta = delta.get("reasoning").as_str();
                if (!chunk.reasoning_delta.empty()) should_emit = true;
            }
            if (delta.has("tool_calls") && delta.get("tool_calls").is_array()) {
                const auto& tc_arr = delta.get("tool_calls").as_arr();
                std::lock_guard<std::mutex> lk(g_sse_reasm_mu);
                if (g_sse_reasm_states.size() > 64 &&
                    g_sse_reasm_states.find(&pending_calls) == g_sse_reasm_states.end()) {
                    g_sse_reasm_states.clear();
                }
                OpenAISseToolReassemblyState& reasm = g_sse_reasm_states[&pending_calls];
                std::map<int, int> event_idx_count;
                int fallback_idx = 0;

                auto alloc_fresh_slot = [&](int preferred) -> int {
                    int slot = preferred;
                    if (slot < 0 || pending_calls.find(slot) != pending_calls.end()) {
                        slot = reasm.next_slot;
                        if (!pending_calls.empty() && pending_calls.rbegin()->first >= slot) {
                            slot = pending_calls.rbegin()->first + 1;
                        }
                    }
                    if (slot >= reasm.next_slot) {
                        reasm.next_slot = slot + 1;
                    }
                    return slot;
                };

                for (const auto& jtc : tc_arr) {
                    const int raw_idx =
                        jtc.has("index")
                            ? static_cast<int>(jtc.get("index").as_int(fallback_idx))
                            : fallback_idx;
                    ++fallback_idx;
                    const int ordinal = event_idx_count[raw_idx]++;
                    const std::string jtc_id =
                        (jtc.get("id").is_string() && !jtc.get("id").as_str().empty())
                            ? jtc.get("id").as_str()
                            : std::string();
                    const bool has_fn_name =
                        (jtc.has("function") && jtc.get("function").is_object() &&
                         jtc.get("function").get("name").is_string() &&
                         !jtc.get("function").get("name").as_str().empty());

                    int slot = -1;
                    if (!jtc_id.empty()) {
                        auto id_it = reasm.id_to_slot.find(jtc_id);
                        if (id_it != reasm.id_to_slot.end()) {
                            slot = id_it->second;
                        } else {
                            auto ex_it = pending_calls.find(raw_idx);
                            const bool occupied =
                                (ex_it != pending_calls.end() &&
                                 (!ex_it->second.id.empty() || !ex_it->second.name.empty() ||
                                  !ex_it->second.arguments_json.empty()));
                            slot = occupied ? alloc_fresh_slot(-1) : alloc_fresh_slot(raw_idx);
                            reasm.id_to_slot[jtc_id] = slot;
                        }
                        reasm.wire_index_to_slot[raw_idx] = slot;
                        reasm.wire_ordinal_to_slot[{raw_idx, ordinal}] = slot;
                    } else if (has_fn_name) {
                        bool need_new = false;
                        if (tc_arr.size() > 1) {
                            auto ord_it = reasm.wire_ordinal_to_slot.find({raw_idx, ordinal});
                            if (ord_it != reasm.wire_ordinal_to_slot.end()) {
                                auto pc_it = pending_calls.find(ord_it->second);
                                if (pc_it != pending_calls.end() && !pc_it->second.name.empty()) {
                                    need_new = true;
                                } else {
                                    slot = ord_it->second;
                                }
                            }
                        }
                        if (!need_new && slot < 0) {
                            auto idx_it = reasm.wire_index_to_slot.find(raw_idx);
                            if (idx_it != reasm.wire_index_to_slot.end()) {
                                auto pc_it = pending_calls.find(idx_it->second);
                                if (pc_it != pending_calls.end() && !pc_it->second.name.empty()) {
                                    need_new = true;
                                } else {
                                    slot = idx_it->second;
                                }
                            }
                        }
                        if (need_new || slot < 0) {
                            slot = need_new ? alloc_fresh_slot(-1) : alloc_fresh_slot(raw_idx);
                        }
                        reasm.wire_index_to_slot[raw_idx] = slot;
                        reasm.wire_ordinal_to_slot[{raw_idx, ordinal}] = slot;
                    } else {
                        if (tc_arr.size() > 1) {
                            auto ord_it = reasm.wire_ordinal_to_slot.find({raw_idx, ordinal});
                            if (ord_it != reasm.wire_ordinal_to_slot.end()) {
                                slot = ord_it->second;
                            }
                        }
                        if (slot < 0) {
                            auto idx_it = reasm.wire_index_to_slot.find(raw_idx);
                            if (idx_it != reasm.wire_index_to_slot.end()) {
                                slot = idx_it->second;
                            }
                        }
                        if (slot < 0) {
                            slot = alloc_fresh_slot(raw_idx);
                            reasm.wire_index_to_slot[raw_idx] = slot;
                            reasm.wire_ordinal_to_slot[{raw_idx, ordinal}] = slot;
                        }
                    }

                    ToolCall& acc = pending_calls[slot];
                    if (!jtc_id.empty()) {
                        acc.id = jtc_id;
                    }
                    if (jtc.has("extra_content") && jtc.get("extra_content").is_object()) {
                        const Json& ec = jtc.get("extra_content");
                        if (ec.has("google") && ec.get("google").is_object()) {
                            const Json& g = ec.get("google");
                            if (g.get("thought_signature").is_string() &&
                                !g.get("thought_signature").as_str().empty()) {
                                acc.thought_signature = g.get("thought_signature").as_str();
                            } else if (g.get("thoughtSignature").is_string() &&
                                       !g.get("thoughtSignature").as_str().empty()) {
                                acc.thought_signature = g.get("thoughtSignature").as_str();
                            }
                        }
                    }
                    if (acc.thought_signature.empty()) {
                        if (jtc.get("thought_signature").is_string() &&
                            !jtc.get("thought_signature").as_str().empty()) {
                            acc.thought_signature = jtc.get("thought_signature").as_str();
                        } else if (jtc.get("thoughtSignature").is_string() &&
                                   !jtc.get("thoughtSignature").as_str().empty()) {
                            acc.thought_signature = jtc.get("thoughtSignature").as_str();
                        }
                    }
                    if (jtc.has("function") && jtc.get("function").is_object()) {
                        const Json& fn = jtc.get("function");
                        if (fn.get("name").is_string() && !fn.get("name").as_str().empty()) {
                            acc.name += fn.get("name").as_str();
                        }
                        if (fn.get("arguments").is_string()) {
                            acc.arguments_json += fn.get("arguments").as_str();
                        } else if (fn.has("arguments") && fn.get("arguments").is_object()) {
                            acc.arguments_json = fn.get("arguments").dump();
                        }
                    }
                }
            }
        }
        if (choice.get("finish_reason").is_string() && !choice.get("finish_reason").as_str().empty()) {
            chunk.finish_reason = choice.get("finish_reason").as_str();
            const bool is_trunc =
                (chunk.finish_reason == "length" || chunk.finish_reason == "max_tokens");
            flush_tool_calls(chunk, is_trunc);
            should_emit = true;
        }
    }

    if (obj.has("usage") && obj.get("usage").is_object()) {
        if (parse_usage_json(obj.get("usage"), chunk.usage, false)) {
            chunk.has_usage = true;
            should_emit = true;
        }
    }

    if (should_emit && on_chunk) {
        on_chunk(chunk);
    }
    return true;
}

} // namespace cli_detail

SubprocessResult run_subprocess_streaming(
    const std::string& executable,
    const std::vector<std::string>& args,
    const IsolatedEnv& env,
    const std::string& stdin_data,
    const std::function<bool(const std::string& line)>& on_stdout_line,
    int timeout_ms) {
    SubprocessResult res;
    if (executable.empty()) {
        res.error = "empty executable path";
        return res;
    }

#ifdef _WIN32
    (void)args;
    (void)env;
    (void)stdin_data;
    (void)on_stdout_line;
    (void)timeout_ms;
    res.error = "POSIX streaming subprocess helper is stubbed on _WIN32";
    return res;
#else
    ensure_sigpipe_ignored();

    int stdin_pipe[2]  = {-1, -1};
    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};

    auto close_fd = [](int& fd) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    };

    if (::pipe(stdin_pipe) != 0 || ::pipe(stdout_pipe) != 0 || ::pipe(stderr_pipe) != 0) {
        res.error = std::string("pipe failed: ") + std::strerror(errno);
        close_fd(stdin_pipe[0]);  close_fd(stdin_pipe[1]);
        close_fd(stdout_pipe[0]); close_fd(stdout_pipe[1]);
        close_fd(stderr_pipe[0]); close_fd(stderr_pipe[1]);
        return res;
    }

    set_cloexec(stdin_pipe[1]);
    set_cloexec(stdout_pipe[0]);
    set_cloexec(stderr_pipe[0]);

    std::vector<std::string> argv_storage;
    argv_storage.reserve(args.size() + 1);
    argv_storage.push_back(executable);
    for (const auto& a : args) argv_storage.push_back(a);

    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(argv_storage.size() + 1);
    for (auto& s : argv_storage) argv_ptrs.push_back(s.data());
    argv_ptrs.push_back(nullptr);

    // H2: Filter dangerous env override keys in parent before fork() (defense-in-depth + async-signal-safe).
    std::vector<std::pair<const char*, const char*>> safe_set_vars;
    safe_set_vars.reserve(env.set_vars.size());
    for (const auto& [k, v] : env.set_vars) {
        if (!is_dangerous_env_override_key(k)) {
            safe_set_vars.emplace_back(k.c_str(), v.c_str());
        }
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        res.error = std::string("fork failed: ") + std::strerror(errno);
        close_fd(stdin_pipe[0]);  close_fd(stdin_pipe[1]);
        close_fd(stdout_pipe[0]); close_fd(stdout_pipe[1]);
        close_fd(stderr_pipe[0]); close_fd(stderr_pipe[1]);
        return res;
    }

    if (pid == 0) {
        if (::dup2(stdin_pipe[0], STDIN_FILENO) < 0) ::_exit(126);
        if (::dup2(stdout_pipe[1], STDOUT_FILENO) < 0) ::_exit(126);
        if (::dup2(stderr_pipe[1], STDERR_FILENO) < 0) ::_exit(126);

        ::close(stdin_pipe[0]);  ::close(stdin_pipe[1]);
        ::close(stdout_pipe[0]); ::close(stdout_pipe[1]);
        ::close(stderr_pipe[0]); ::close(stderr_pipe[1]);

        for (const auto& var : env.unset_vars) {
            ::unsetenv(var.c_str());
        }
        for (const auto& [k, v] : safe_set_vars) {
            ::setenv(k, v, 1);
        }

        ::execvp(executable.c_str(), argv_ptrs.data());
        const char* err_s = std::strerror(errno);
        std::string msg = "execvp(" + executable + ") failed: " + (err_s ? err_s : "unknown") + "\n";
        ssize_t ignored = ::write(STDERR_FILENO, msg.data(), msg.size());
        (void)ignored;
        ::_exit(127);
    }

    res.spawned = true;
    close_fd(stdin_pipe[0]);
    close_fd(stdout_pipe[1]);
    close_fd(stderr_pipe[1]);

    int in_fd  = stdin_pipe[1];
    int out_fd = stdout_pipe[0];
    int err_fd = stderr_pipe[0];

    size_t stdin_offset = 0;
    if (stdin_data.empty()) {
        close_fd(in_fd);
    } else {
        set_nonblock(in_fd);
    }
    set_nonblock(out_fd);
    set_nonblock(err_fd);

    std::string stdout_buf;
    bool stopped_by_cb = false;
    constexpr size_t kMaxStderrBytes = 16384;

    const int64_t deadline = (timeout_ms > 0)
                                 ? (now_steady_ms() + timeout_ms)
                                 : (now_steady_ms() + 300000);

    auto emit_line = [&](std::string line) -> bool {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (on_stdout_line && !on_stdout_line(line)) {
            stopped_by_cb = true;
            return false;
        }
        return true;
    };

    char tmp[4096];
    while ((in_fd >= 0 || out_fd >= 0 || err_fd >= 0) && !stopped_by_cb) {
        int64_t rem = deadline - now_steady_ms();
        if (rem <= 0) {
            res.timed_out = true;
            res.error = "subprocess timed out";
            ::kill(pid, SIGTERM);
            break;
        }

        struct pollfd pfds[3];
        nfds_t nfds = 0;
        int idx_in = -1, idx_out = -1, idx_err = -1;
        if (in_fd >= 0) {
            idx_in = static_cast<int>(nfds);
            pfds[nfds++] = {in_fd, POLLOUT, 0};
        }
        if (out_fd >= 0) {
            idx_out = static_cast<int>(nfds);
            pfds[nfds++] = {out_fd, POLLIN, 0};
        }
        if (err_fd >= 0) {
            idx_err = static_cast<int>(nfds);
            pfds[nfds++] = {err_fd, POLLIN, 0};
        }

        int wait_ms = static_cast<int>(std::min<int64_t>(rem, 250));
        int prc = ::poll(pfds, nfds, wait_ms);
        if (prc < 0) {
            if (errno == EINTR) continue;
            res.error = std::string("poll failed: ") + std::strerror(errno);
            break;
        }
        if (prc == 0) continue;

        if (idx_in >= 0 && (pfds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP))) {
            if (pfds[idx_in].revents & (POLLERR | POLLHUP)) {
                close_fd(in_fd);
            } else {
                ssize_t n = ::write(in_fd, stdin_data.data() + stdin_offset, stdin_data.size() - stdin_offset);
                if (n > 0) {
                    stdin_offset += static_cast<size_t>(n);
                    if (stdin_offset >= stdin_data.size()) {
                        close_fd(in_fd);
                    }
                } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    close_fd(in_fd);
                }
            }
        }

        if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLHUP | POLLERR))) {
            for (;;) {
                ssize_t n = ::read(out_fd, tmp, sizeof(tmp));
                if (n > 0) {
                    stdout_buf.append(tmp, static_cast<size_t>(n));
                    for (;;) {
                        auto nl = stdout_buf.find('\n');
                        if (nl == std::string::npos) break;
                        std::string line = stdout_buf.substr(0, nl);
                        stdout_buf.erase(0, nl + 1);
                        if (!emit_line(std::move(line))) break;
                    }
                    if (stopped_by_cb) break;
                } else if (n == 0) {
                    close_fd(out_fd);
                    break;
                } else {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    close_fd(out_fd);
                    break;
                }
            }
        }

        if (idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP | POLLERR))) {
            for (;;) {
                ssize_t n = ::read(err_fd, tmp, sizeof(tmp));
                if (n > 0) {
                    if (res.stderr_output.size() < kMaxStderrBytes) {
                        size_t take = std::min<size_t>(static_cast<size_t>(n),
                                                       kMaxStderrBytes - res.stderr_output.size());
                        res.stderr_output.append(tmp, take);
                    }
                } else if (n == 0) {
                    close_fd(err_fd);
                    break;
                } else {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    close_fd(err_fd);
                    break;
                }
            }
        }
    }

    if (!stopped_by_cb && !stdout_buf.empty()) {
        emit_line(std::move(stdout_buf));
    }

    close_fd(in_fd);
    close_fd(out_fd);
    close_fd(err_fd);

    if (stopped_by_cb) {
        ::kill(pid, SIGTERM);
    }

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) break;
    }

    if (WIFEXITED(status)) {
        res.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        res.exit_code = 128 + WTERMSIG(status);
    }

    if (stopped_by_cb) {
        res.exit_code = 0;
        res.error.clear();
    } else if (!res.timed_out && res.exit_code != 0 && res.error.empty()) {
        res.error = executable + " exited with code " + std::to_string(res.exit_code);
        if (!res.stderr_output.empty()) {
            res.error += ": " + trim_ws(res.stderr_output).substr(0, 512);
        }
    }
    return res;
#endif
}

// -----------------------------------------------------------------------------
// Decision 5B: Honest Rejection of Removed Hidden CLI Masquerade Providers
// -----------------------------------------------------------------------------
std::string legacy_cli_masquerade_error(const AccountProfile& profile) {
    const std::string kind_s = profile_kind_name(profile.kind);
    const std::string pid_s  = profile.id.empty() ? kind_s : profile.id;

    switch (profile.kind) {
        case ProfileKind::ClaudeCli:
            return "MAKO Nativo Puro (Decision 5B): hidden CLI provider '" + kind_s +
                   "' (profile '" + pid_s + "') has been removed. MAKO never spawns 'claude -p' "
                   "pretending to be its native harness. Configure Anthropic Native API "
                   "(endpoint=\"https://api.anthropic.com/v1/messages\", api_key_env=\"ANTHROPIC_API_KEY\"), "
                   "AWS Bedrock, OpenRouter, or local WarpGrid instead.";
        case ProfileKind::AgyCli:
            return "MAKO Nativo Puro (Decision 5B): hidden CLI provider '" + kind_s +
                   "' (profile '" + pid_s + "') has been removed. MAKO never spawns 'agy -p' "
                   "pretending to be its native harness. Configure Google Gemini API "
                   "(GEMINI_API_KEY), official Google Vertex AI ADC/SSO "
                   "(GOOGLE_APPLICATION_CREDENTIALS / gcloud auth application-default login), "
                   "OpenRouter, or local WarpGrid instead.";
        case ProfileKind::CodexCli:
            return "MAKO Nativo Puro (Decision 5B): hidden CLI provider '" + kind_s +
                   "' (profile '" + pid_s + "') has been removed. MAKO never spawns 'codex exec' "
                   "pretending to be its native harness. Configure OpenAI Responses Native API "
                   "(endpoint=\"https://api.openai.com/v1/responses\", api_key_env=\"OPENAI_API_KEY\"), "
                   "OpenRouter, or local WarpGrid instead.";
        default:
            return "MAKO Nativo Puro (Decision 5B): unsupported legacy CLI provider '" + kind_s +
                   "' (profile '" + pid_s + "'). Configure a native direct API, Vertex ADC, Bedrock, "
                   "or local WarpGrid endpoint.";
    }
}

RejectedLegacyCliProvider::RejectedLegacyCliProvider(AccountProfile profile)
    : profile_(std::move(profile)),
      diagnostic_error_(legacy_cli_masquerade_error(profile_)) {}

bool RejectedLegacyCliProvider::stream_chat(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    (void)messages;
    (void)tool_schemas_json;
    (void)cfg;
    (void)on_chunk;
    err_out = diagnostic_error_;
    return false;
}

std::string RejectedLegacyCliProvider::complete_smol(
    const std::string& prompt,
    const HarnessConfig& cfg,
    std::string& err_out) {
    (void)prompt;
    (void)cfg;
    err_out = diagnostic_error_;
    return "";
}

bool RejectedLegacyCliProvider::poll_status(const HarnessConfig& cfg, std::string& status_json_out) {
    (void)cfg;
    status_json_out.clear();
    return false;
}

} // namespace wh
