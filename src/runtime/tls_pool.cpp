#include "harness/tls_pool.hpp"
#include "harness/types.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <utility>

#ifndef _WIN32
#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace wh {

namespace {

// OpenSSL 3.x stable ABI constants (verified against libssl.so.3).
constexpr int  kSslVerifyPeer                = 0x01;
constexpr long kTls12Version                 = 0x0303L;
constexpr long kTls13Version                 = 0x0304L;
constexpr int  kSslCtrlMode                  = 33;
constexpr int  kSslCtrlSetTlsextHostname     = 55;
constexpr long kTlsextNametypeHostName       = 0L;
constexpr int  kSslCtrlSetMinProtoVersion    = 123;
constexpr long kSslModeEnablePartialWrite    = 0x00000001L;
constexpr long kSslModeAcceptMovingWriteBuf  = 0x00000002L;
constexpr long kSslModeAutoRetry             = 0x00000004L;
constexpr int  kSslErrorWantRead             = 2;
constexpr int  kSslErrorWantWrite            = 3;
constexpr int  kSslErrorSyscall              = 5;
constexpr int  kSslErrorZeroReturn           = 6;
constexpr long kX509VOk                      = 0L;

bool iequals_ascii(const std::string& a, const char* b) {
    size_t i = 0;
    for (; i < a.size() && b[i] != '\0'; ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != b[i]) return false;
    }
    return i == a.size() && b[i] == '\0';
}

std::string trim_ws_ascii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool has_ctl_or_crlf(const std::string& s) {
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == '\0') return true;
    }
    return false;
}

struct ParsedHttpsUrl {
    std::string host;
    std::string port;
    std::string path;
    std::string host_key;
    bool        is_ipv6 = false;
    bool        valid   = false;
};

ParsedHttpsUrl parse_https_url(const std::string& url) {
    ParsedHttpsUrl out;
    if (url.size() < 9) return out;
    auto scheme_pos = url.find("://");
    if (scheme_pos != 5) return out;
    static constexpr char kHttps[6] = "https";
    for (size_t i = 0; i < 5; ++i) {
        if (std::tolower(static_cast<unsigned char>(url[i])) != kHttps[i]) return out;
    }

    size_t host_start = 8;
    size_t path_start = url.find('/', host_start);
    size_t auth_end   = (path_start == std::string::npos) ? url.size() : path_start;
    if (auth_end <= host_start) return out;

    out.path = (path_start == std::string::npos) ? "/" : url.substr(path_start);

    if (url[host_start] == '[') {
        auto close_br = url.find(']', host_start + 1);
        if (close_br == std::string::npos || close_br >= auth_end) return out;
        out.host.assign(url, host_start + 1, close_br - host_start - 1);
        out.is_ipv6 = true;
        if (close_br + 1 < auth_end) {
            if (url[close_br + 1] != ':') return out;
            out.port.assign(url, close_br + 2, auth_end - (close_br + 2));
        } else {
            out.port = "443";
        }
    } else {
        auto colon = url.rfind(':', auth_end - 1);
        if (colon != std::string::npos && colon >= host_start) {
            out.host.assign(url, host_start, colon - host_start);
            out.port.assign(url, colon + 1, auth_end - (colon + 1));
        } else {
            out.host.assign(url, host_start, auth_end - host_start);
            out.port = "443";
        }
    }

    if (out.host.empty() || out.port.empty()) return out;
    if (has_ctl_or_crlf(out.host) || has_ctl_or_crlf(out.port) || has_ctl_or_crlf(out.path)) {
        return out;
    }
    for (char c : out.port) {
        if (c < '0' || c > '9') return out;
    }

    out.host_key.reserve(out.host.size() + 1 + out.port.size());
    for (char c : out.host) {
        out.host_key.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    out.host_key.push_back(':');
    out.host_key.append(out.port);
    out.valid = true;
    return out;
}

std::string build_https_post_request(
    const ParsedHttpsUrl& u,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& body,
    const char* default_accept) {
    bool has_accept       = false;
    bool has_content_type = false;
    bool has_user_agent   = false;
    for (const auto& kv : headers) {
        if (iequals_ascii(kv.first, "accept")) has_accept = true;
        else if (iequals_ascii(kv.first, "content-type")) has_content_type = true;
        else if (iequals_ascii(kv.first, "user-agent")) has_user_agent = true;
    }

    std::string req;
    req.reserve(384 + body.size());
    req.append("POST ");
    req.append(u.path);
    req.append(" HTTP/1.1\r\nHost: ");
    if (u.is_ipv6) req.push_back('[');
    req.append(u.host);
    if (u.is_ipv6) req.push_back(']');
    if (u.port != "443") {
        req.push_back(':');
        req.append(u.port);
    }
    req.append("\r\n");
    if (!has_user_agent) req.append("User-Agent: mako-harness/4.0\r\n");
    if (!has_accept && default_accept && *default_accept) {
        req.append("Accept: ");
        req.append(default_accept);
        req.append("\r\n");
    }
    if (!has_content_type) req.append("Content-Type: application/json\r\n");
    req.append("Accept-Encoding: identity\r\nConnection: keep-alive\r\n");

    for (const auto& kv : headers) {
        const std::string& hk = kv.first;
        const std::string& hv = kv.second;
        if (hk.empty() || has_ctl_or_crlf(hk) || has_ctl_or_crlf(hv)) continue;
        if (iequals_ascii(hk, "host") || iequals_ascii(hk, "content-length") ||
            iequals_ascii(hk, "connection") || iequals_ascii(hk, "transfer-encoding")) {
            continue;
        }
        req.append(hk);
        req.append(": ");
        req.append(hv);
        req.append("\r\n");
    }

    char cl_buf[48];
    int cl_n = std::snprintf(cl_buf, sizeof(cl_buf), "Content-Length: %zu\r\n\r\n", body.size());
    if (cl_n > 0) req.append(cl_buf, static_cast<size_t>(cl_n));
    req.append(body);
    return req;
}

#ifndef _WIN32

void ensure_sigpipe_ignored_tls() {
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

int remaining_ms_tls(int64_t deadline_ms) {
    int64_t rem = deadline_ms - detail::steady_now_ms();
    if (rem <= 0) return 0;
    return rem > 600000 ? 600000 : static_cast<int>(rem);
}

bool is_ip_literal(const std::string& host) {
    struct in_addr v4{};
    if (::inet_pton(AF_INET, host.c_str(), &v4) == 1) return true;
    struct in6_addr v6{};
    return ::inet_pton(AF_INET6, host.c_str(), &v6) == 1;
}

void set_err_prefix(std::string& err_out, const char* prefix, const char* detail) {
    err_out.assign(prefix);
    if (detail && *detail) err_out.append(detail);
}

void set_openssl_err(const OpenSslDynLib& lib, std::string& err_out,
                     const char* prefix, const char* fallback) {
    unsigned long code = lib.ERR_get_error ? lib.ERR_get_error() : 0UL;
    if (code != 0UL && lib.ERR_error_string_n) {
        char buf[256];
        buf[0] = '\0';
        lib.ERR_error_string_n(code, buf, sizeof(buf));
        if (buf[0] != '\0') {
            set_err_prefix(err_out, prefix, buf);
            return;
        }
    }
    set_err_prefix(err_out, prefix, fallback ? fallback : "OpenSSL error");
}

void set_verify_err(const OpenSslDynLib& lib, long vr, std::string& err_out) {
    const char* vmsg = lib.X509_verify_cert_error_string
                           ? lib.X509_verify_cert_error_string(vr)
                           : nullptr;
    if (vmsg && *vmsg) {
        set_err_prefix(err_out, "TLS verification failed: ", vmsg);
        return;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "verify code %ld", vr);
    set_err_prefix(err_out, "TLS verification failed: ", buf);
}

bool poll_fd_cancellable(int fd, short events, int64_t deadline_ms,
                         std::string& err_out, const char* timeout_msg,
                         bool* timed_out_out = nullptr) {
    if (timed_out_out) *timed_out_out = false;
    for (;;) {
        if (StreamCancelScope::is_cancelled()) {
            err_out.assign("Cancelled by user");
            return false;
        }
        int rem = remaining_ms_tls(deadline_ms);
        if (rem <= 0) {
            if (timed_out_out) *timed_out_out = true;
            err_out.assign(timeout_msg ? timeout_msg : "TLS I/O timed out");
            return false;
        }
        struct pollfd pfd{};
        pfd.fd     = fd;
        pfd.events = events;
        int prc = ::poll(&pfd, 1, rem < 50 ? rem : 50);
        if (prc < 0) {
            if (errno == EINTR) continue;
            set_err_prefix(err_out, "poll failed: ", std::strerror(errno));
            return false;
        }
        if (prc > 0) return true;
    }
}

int connect_tcp_nonblock_tls(const std::string& host, const std::string& port,
                             int64_t deadline_ms, std::string& err_out) {
    struct addrinfo hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = nullptr;
    int gai = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
    if (gai != 0 || !res) {
        set_err_prefix(err_out, "getaddrinfo failed: ", ::gai_strerror(gai));
        return -1;
    }

    int connected_fd = -1;
    std::string last_err = "connect failed";

    for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        if (StreamCancelScope::is_cancelled()) {
            last_err.assign("Cancelled by user");
            break;
        }
        int socktype = rp->ai_socktype;
#ifdef SOCK_CLOEXEC
        socktype |= SOCK_CLOEXEC;
#endif
#ifdef SOCK_NONBLOCK
        socktype |= SOCK_NONBLOCK;
#endif
        int fd = ::socket(rp->ai_family, socktype, rp->ai_protocol);
        if (fd < 0) {
            set_err_prefix(last_err, "socket failed: ", std::strerror(errno));
            continue;
        }
#ifndef SOCK_CLOEXEC
        int fd_flags = ::fcntl(fd, F_GETFD, 0);
        if (fd_flags >= 0) (void)::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
#endif
#ifndef SOCK_NONBLOCK
        int fl = ::fcntl(fd, F_GETFL, 0);
        if (fl >= 0) (void)::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
        int nodelay = 1;
        (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        if (::connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) {
            connected_fd = fd;
            break;
        }
        if (errno == EINPROGRESS) {
            if (!poll_fd_cancellable(fd, POLLOUT, deadline_ms, last_err, "connect timed out")) {
                ::close(fd);
                if (StreamCancelScope::is_cancelled() || remaining_ms_tls(deadline_ms) <= 0) break;
                continue;
            }
            int so_err = 0;
            socklen_t len = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                connected_fd = fd;
                break;
            }
            set_err_prefix(last_err, "connect failed: ", std::strerror(so_err ? so_err : ECONNREFUSED));
        } else {
            set_err_prefix(last_err, "connect failed: ", std::strerror(errno));
        }
        ::close(fd);
    }

    ::freeaddrinfo(res);
    if (connected_fd < 0) err_out = std::move(last_err);
    return connected_fd;
}

struct SslWriteStatus {
    bool ok                  = false;
    bool any_bytes_written   = false;
    bool pre_write_conn_dead = false;
    bool timed_out           = false;
};

SslWriteStatus ssl_write_all(const OpenSslDynLib& lib, int fd, void* ssl,
                             const std::string& data, int64_t deadline_ms,
                             std::string& err_out) {
    SslWriteStatus st;
    size_t sent = 0;
    bool attempted_write = false;
    while (sent < data.size()) {
        if (StreamCancelScope::is_cancelled()) {
            err_out.assign("Cancelled by user");
            return st;
        }
        lib.ERR_clear_error();
        int chunk = static_cast<int>(std::min<size_t>(data.size() - sent, 65536u));
        int n = lib.SSL_write(ssl, data.data() + sent, chunk);
        if (n > 0) {
            st.any_bytes_written = true;
            sent += static_cast<size_t>(n);
            continue;
        }
        int se = lib.SSL_get_error(ssl, n);
        if (se == kSslErrorWantRead || se == kSslErrorWantWrite) {
            attempted_write = true;
            short ev = (se == kSslErrorWantRead) ? POLLIN : POLLOUT;
            if (!poll_fd_cancellable(fd, ev, deadline_ms, err_out, "send timed out", &st.timed_out)) {
                return st;
            }
            continue;
        }
        if (se == kSslErrorZeroReturn || (se == kSslErrorSyscall && errno == 0)) {
            if (!st.any_bytes_written && !attempted_write) {
                st.pre_write_conn_dead = true;
                err_out.assign("connection closed before send");
            } else {
                err_out.assign("Connection closed after request was sent (not retried to avoid duplicate POST)");
            }
            return st;
        }
        if (se == kSslErrorSyscall) {
            int saved_errno = errno;
            if (!st.any_bytes_written && !attempted_write &&
                (saved_errno == EPIPE || saved_errno == ECONNRESET || saved_errno == ENOTCONN)) {
                st.pre_write_conn_dead = true;
                set_err_prefix(err_out, "send failed before write: ", std::strerror(saved_errno));
            } else if (st.any_bytes_written || attempted_write) {
                set_err_prefix(err_out,
                               "Connection closed after request was sent (not retried to avoid duplicate POST): ",
                               std::strerror(saved_errno));
            } else {
                set_err_prefix(err_out, "send failed: ", std::strerror(saved_errno));
            }
            return st;
        }
        if (st.any_bytes_written || attempted_write) {
            set_openssl_err(lib, err_out,
                            "Connection closed after request was sent (not retried to avoid duplicate POST): ",
                            "write error");
        } else {
            set_openssl_err(lib, err_out, "SSL_write failed: ", "write error");
        }
        return st;
    }
    st.ok = true;
    return st;
}

ssize_t ssl_read_some(const OpenSslDynLib& lib, int fd, void* ssl,
                      char* buf, size_t cap, int64_t deadline_ms,
                      std::string& err_out, bool* timed_out_out = nullptr) {
    if (timed_out_out) *timed_out_out = false;
    for (;;) {
        if (StreamCancelScope::is_cancelled()) {
            err_out.assign("Cancelled by user");
            return -1;
        }
        if (lib.SSL_pending(ssl) <= 0) {
            if (!poll_fd_cancellable(fd, POLLIN, deadline_ms, err_out, "recv timed out", timed_out_out)) {
                return -1;
            }
        }
        lib.ERR_clear_error();
        int ask = static_cast<int>(std::min<size_t>(cap, 65536u));
        int n = lib.SSL_read(ssl, buf, ask);
        if (n > 0) return static_cast<ssize_t>(n);

        int se = lib.SSL_get_error(ssl, n);
        if (se == kSslErrorWantRead || se == kSslErrorWantWrite) {
            short ev = (se == kSslErrorWantRead) ? POLLIN : POLLOUT;
            if (!poll_fd_cancellable(fd, ev, deadline_ms, err_out, "recv timed out", timed_out_out)) {
                return -1;
            }
            continue;
        }
        if (se == kSslErrorZeroReturn || (se == kSslErrorSyscall && n == 0 && errno == 0)) {
            return 0;
        }
        if (se == kSslErrorSyscall) {
            if (errno != 0) set_err_prefix(err_out, "recv failed: ", std::strerror(errno));
            else err_out.assign("connection closed unexpectedly");
            return -1;
        }
        set_openssl_err(lib, err_out, "SSL_read failed: ", "read error");
        return -1;
    }
}

bool read_headers_tls(const OpenSslDynLib& lib, int fd, void* ssl,
                      int64_t deadline_ms,
                      detail::ParsedHttpHeaders& hdrs,
                      std::string& leftover,
                      std::string& err_out,
                      bool* timed_out_out = nullptr) {
    if (timed_out_out) *timed_out_out = false;
    std::string raw;
    char tmp[4096];
    constexpr size_t kMaxHeaderBytes = 65536;

    for (;;) {
        auto hdr_end = raw.find("\r\n\r\n");
        if (hdr_end != std::string::npos) {
            detail::ParsedHttpHeaders parsed;
            if (!detail::parse_http_response_headers(raw.substr(0, hdr_end), parsed)) {
                err_out.assign("malformed HTTP response headers");
                return false;
            }
            if (parsed.status_code >= 100 && parsed.status_code < 200) {
                raw.erase(0, hdr_end + 4);
                continue;
            }
            hdrs = parsed;
            leftover.assign(raw, hdr_end + 4, std::string::npos);
            return true;
        }
        if (raw.size() >= kMaxHeaderBytes) {
            err_out.assign("HTTP response headers too large");
            return false;
        }
        ssize_t n = ssl_read_some(lib, fd, ssl, tmp, sizeof(tmp), deadline_ms, err_out, timed_out_out);
        if (n < 0) return false;
        if (n == 0) {
            err_out.assign("Connection closed after request was sent (not retried to avoid duplicate POST)");
            return false;
        }
        raw.append(tmp, static_cast<size_t>(n));
    }
}

// Reads a complete (or max_bytes-capped) HTTP/1.1 body into `body_out`.
// Sets `fully_consumed_out` true iff the HTTP/1.1 framing boundary was cleanly reached.
bool read_buffered_body_tls(const OpenSslDynLib& lib, int fd, void* ssl,
                            const detail::ParsedHttpHeaders& hdrs,
                            const std::string& leftover,
                            int64_t deadline_ms,
                            size_t max_bytes,
                            std::string& body_out,
                            bool& fully_consumed_out,
                            std::string& err_out) {
    fully_consumed_out = false;
    char tmp[8192];

    if (hdrs.chunked) {
        detail::ChunkedDecoder dec;
        auto append_cb = [&](const char* p, size_t n) -> bool {
            if (max_bytes > 0) {
                if (body_out.size() < max_bytes) {
                    body_out.append(p, std::min(n, max_bytes - body_out.size()));
                }
                return body_out.size() < max_bytes;
            }
            body_out.append(p, n);
            return true;
        };
        if (!leftover.empty() && !dec.feed(leftover.data(), leftover.size(), append_cb)) {
            if (max_bytes > 0 && body_out.size() >= max_bytes) return true;
            err_out.assign("chunked decode error");
            return false;
        }
        while (!dec.done() && (max_bytes == 0 || body_out.size() < max_bytes)) {
            ssize_t n = ssl_read_some(lib, fd, ssl, tmp, sizeof(tmp), deadline_ms, err_out);
            if (n < 0) return false;
            if (n == 0) break;
            if (!dec.feed(tmp, static_cast<size_t>(n), append_cb)) {
                if (max_bytes > 0 && body_out.size() >= max_bytes) return true;
                err_out.assign("chunked decode error");
                return false;
            }
        }
        fully_consumed_out = dec.done() && !dec.has_trailing_bytes();
        return true;
    }

    if (hdrs.has_content_length) {
        size_t target = (max_bytes > 0) ? std::min(hdrs.content_length, max_bytes) : hdrs.content_length;
        body_out.reserve(std::min<size_t>(target, 4u * 1024u * 1024u));
        if (!leftover.empty()) {
            body_out.append(leftover.data(), std::min(leftover.size(), target));
        }
        while (body_out.size() < target) {
            size_t ask = std::min(target - body_out.size(), sizeof(tmp));
            ssize_t n = ssl_read_some(lib, fd, ssl, tmp, ask, deadline_ms, err_out);
            if (n < 0) return false;
            if (n == 0) break;
            body_out.append(tmp, static_cast<size_t>(n));
        }
        fully_consumed_out = (body_out.size() == hdrs.content_length) &&
                             (leftover.size() <= hdrs.content_length);
        return true;
    }

    // EOF-delimited body (never reusable on Keep-Alive).
    if (!leftover.empty()) {
        size_t take = (max_bytes > 0) ? std::min(leftover.size(), max_bytes) : leftover.size();
        body_out.append(leftover.data(), take);
    }
    while (max_bytes == 0 || body_out.size() < max_bytes) {
        size_t ask = (max_bytes > 0) ? std::min(max_bytes - body_out.size(), sizeof(tmp)) : sizeof(tmp);
        ssize_t n = ssl_read_some(lib, fd, ssl, tmp, ask, deadline_ms, err_out);
        if (n < 0) return false;
        if (n == 0) break;
        body_out.append(tmp, static_cast<size_t>(n));
    }
    return true;
}

#endif // !_WIN32

} // namespace

// =============================================================================
// OpenSslDynLib::instance()
// =============================================================================
const OpenSslDynLib& OpenSslDynLib::instance() {
    static OpenSslDynLib lib = []() {
        OpenSslDynLib d;
#ifndef _WIN32
        void* crypto_h = ::dlopen("libcrypto.so.3", RTLD_LAZY | RTLD_LOCAL);
        void* ssl_h    = ::dlopen("libssl.so.3", RTLD_LAZY | RTLD_LOCAL);
        if (!ssl_h) return d;
        if (!crypto_h) crypto_h = ssl_h;

        struct SymSpec { void* handle; const char* name; void* dst; bool required; };
        const SymSpec specs[] = {
            {ssl_h,    "TLS_client_method",                &d.TLS_client_method,              true},
            {ssl_h,    "SSL_CTX_new",                      &d.SSL_CTX_new,                    true},
            {ssl_h,    "SSL_CTX_free",                     &d.SSL_CTX_free,                   true},
            {ssl_h,    "SSL_CTX_set_default_verify_paths", &d.SSL_CTX_set_default_verify_paths, true},
            {ssl_h,    "SSL_CTX_load_verify_locations",    &d.SSL_CTX_load_verify_locations,  true},
            {ssl_h,    "SSL_CTX_set_verify",               &d.SSL_CTX_set_verify,             true},
            {ssl_h,    "SSL_CTX_ctrl",                     &d.SSL_CTX_ctrl,                   true},
            {ssl_h,    "SSL_new",                          &d.SSL_new,                        true},
            {ssl_h,    "SSL_free",                         &d.SSL_free,                       true},
            {ssl_h,    "SSL_set_fd",                       &d.SSL_set_fd,                     true},
            {ssl_h,    "SSL_ctrl",                         &d.SSL_ctrl,                       true},
            {ssl_h,    "SSL_set1_host",                    &d.SSL_set1_host,                  true},
            {ssl_h,    "SSL_get0_param",                   &d.SSL_get0_param,                 true},
            {ssl_h,    "SSL_connect",                      &d.SSL_connect,                    true},
            {ssl_h,    "SSL_read",                         &d.SSL_read,                       true},
            {ssl_h,    "SSL_peek",                         &d.SSL_peek,                       true},
            {ssl_h,    "SSL_write",                        &d.SSL_write,                      true},
            {ssl_h,    "SSL_shutdown",                     &d.SSL_shutdown,                   true},
            {ssl_h,    "SSL_get_error",                    &d.SSL_get_error,                  true},
            {ssl_h,    "SSL_get_verify_result",            &d.SSL_get_verify_result,          true},
            {ssl_h,    "SSL_pending",                      &d.SSL_pending,                    true},
            {ssl_h,    "SSL_version",                      &d.SSL_version,                    true},
            {crypto_h, "ERR_get_error",                    &d.ERR_get_error,                  true},
            {crypto_h, "ERR_clear_error",                  &d.ERR_clear_error,                true},
            {crypto_h, "ERR_error_string_n",               &d.ERR_error_string_n,             true},
            {crypto_h, "X509_VERIFY_PARAM_set1_ip_asc",    &d.X509_VERIFY_PARAM_set1_ip_asc,  true},
            {ssl_h,    "SSL_get_version",                  &d.SSL_get_version,                false},
            {crypto_h, "X509_verify_cert_error_string",    &d.X509_verify_cert_error_string,  false},
        };
        bool ok = true;
        for (const auto& s : specs) {
            void* sym = ::dlsym(s.handle, s.name);
            if (!sym) {
                if (s.required) { ok = false; break; }
            } else {
                std::memcpy(s.dst, &sym, sizeof(void*));
            }
        }
        d.loaded = ok;
#endif
        return d;
    }();
    return lib;
}

// =============================================================================
// TlsHttpPool lifecycle & connection management
// =============================================================================
TlsHttpPool& TlsHttpPool::instance() {
    static TlsHttpPool g_pool;
    return g_pool;
}

TlsHttpPool::TlsHttpPool(const TlsPoolOptions& opts)
    : TlsHttpPool(opts.ca_bundle_path, opts.allow_tls12) {}

TlsHttpPool::TlsHttpPool(std::string ca_bundle_path, bool allow_tls12)
    : allow_tls12_(allow_tls12) {
#ifndef _WIN32
    ensure_sigpipe_ignored_tls();
    const OpenSslDynLib& lib = OpenSslDynLib::instance();
    if (!lib.loaded) return;

    const void* method = lib.TLS_client_method();
    if (!method) return;

    void* ctx = lib.SSL_CTX_new(method);
    if (!ctx) return;

    // P1-H9: Enforce strict TLS 1.3 (0x0304) minimum by default unless explicitly opted in to TLS 1.2.
    const long min_proto = allow_tls12_ ? kTls12Version : kTls13Version;
    if (lib.SSL_CTX_ctrl(ctx, kSslCtrlSetMinProtoVersion, min_proto, nullptr) != 1) {
        lib.SSL_CTX_free(ctx);
        return;
    }
    (void)lib.SSL_CTX_ctrl(ctx, kSslCtrlMode,
                           kSslModeEnablePartialWrite | kSslModeAcceptMovingWriteBuf | kSslModeAutoRetry,
                           nullptr);

    // Strict peer certificate verification is ALWAYS enforced.
    lib.SSL_CTX_set_verify(ctx, kSslVerifyPeer, nullptr);

    int ca_ok = ca_bundle_path.empty()
                    ? lib.SSL_CTX_set_default_verify_paths(ctx)
                    : lib.SSL_CTX_load_verify_locations(ctx, ca_bundle_path.c_str(), nullptr);
    if (ca_ok != 1) {
        lib.SSL_CTX_free(ctx);
        return;
    }

    ctx_ = ctx;
#else
    (void)ca_bundle_path;
#endif
}

TlsHttpPool::~TlsHttpPool() {
    clear_idle();
#ifndef _WIN32
    const OpenSslDynLib& lib = OpenSslDynLib::instance();
    if (ctx_ && lib.loaded && lib.SSL_CTX_free) {
        lib.SSL_CTX_free(ctx_);
    }
    ctx_ = nullptr;
#endif
}

bool TlsHttpPool::available() const {
    return ctx_ != nullptr && OpenSslDynLib::instance().loaded;
}

void TlsHttpPool::close_conn(PooledConn& c) const {
#ifndef _WIN32
    const OpenSslDynLib& lib = OpenSslDynLib::instance();
    if (c.ssl && lib.loaded) {
        (void)lib.SSL_shutdown(c.ssl);
        lib.SSL_free(c.ssl);
    }
    c.ssl = nullptr;
    if (c.fd >= 0) {
        ::close(c.fd);
        c.fd = -1;
    }
#else
    (void)c;
#endif
}

bool TlsHttpPool::is_conn_alive(const PooledConn& c, int64_t now_ms) const {
#ifndef _WIN32
    if (c.fd < 0 || !c.ssl) return false;
    if (now_ms - c.idle_since_ms > kIdleTtlMs) return false;

    const OpenSslDynLib& lib = OpenSslDynLib::instance();
    if (lib.SSL_pending(c.ssl) > 0) return false;

    struct pollfd pfd{};
    pfd.fd     = c.fd;
    pfd.events = POLLIN;
    int prc = ::poll(&pfd, 1, 0);
    if (prc == 0) return true;
    if (prc < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;

    if (pfd.revents & POLLIN) {
        char peek_b = 0;
        ssize_t n = ::recv(c.fd, &peek_b, 1, MSG_PEEK | MSG_DONTWAIT);
        if (n == 0) return false;
        if (n < 0) return (errno == EAGAIN || errno == EWOULDBLOCK);

        // Distinguish TLS 1.3 NewSessionTicket (benign) from close_notify/garbage.
        lib.ERR_clear_error();
        char tls_b = 0;
        int sn = lib.SSL_peek(c.ssl, &tls_b, 1);
        if (sn > 0) return false;
        return lib.SSL_get_error(c.ssl, sn) == kSslErrorWantRead;
    }
    return true;
#else
    (void)c;
    (void)now_ms;
    return false;
#endif
}

bool TlsHttpPool::acquire_idle(const std::string& host_key, PooledConn& out) {
    std::vector<PooledConn> dead;
    bool found = false;
    const int64_t now_ms = detail::steady_now_ms();

    {
        std::lock_guard<std::mutex> lk(pool_mu_);
        for (auto it = idle_pool_.begin(); it != idle_pool_.end(); ++it) {
            if (it->host_key != host_key) continue;
            auto& vec = it->conns;
            while (!vec.empty()) {
                PooledConn cand = vec.back();
                vec.pop_back();
                if (is_conn_alive(cand, now_ms)) {
                    out = cand;
                    found = true;
                    break;
                }
                dead.push_back(cand);
            }
            if (vec.empty()) idle_pool_.erase(it);
            break;
        }
    }

    for (auto& d : dead) close_conn(d);
    return found;
}

void TlsHttpPool::release_idle(const std::string& host_key, PooledConn c) {
    if (c.fd < 0 || !c.ssl) return;
    c.idle_since_ms = detail::steady_now_ms();

    std::vector<PooledConn> to_close;
    {
        std::lock_guard<std::mutex> lk(pool_mu_);
        HostBucket* bucket = nullptr;
        for (auto& b : idle_pool_) {
            if (b.host_key == host_key) { bucket = &b; break; }
        }
        if (!bucket) {
            idle_pool_.push_back(HostBucket{host_key, {}});
            bucket = &idle_pool_.back();
        }
        auto& vec = bucket->conns;
        auto keep_it = vec.begin();
        for (auto it = vec.begin(); it != vec.end(); ++it) {
            if (c.idle_since_ms - it->idle_since_ms > kIdleTtlMs) {
                to_close.push_back(*it);
            } else {
                if (keep_it != it) *keep_it = *it;
                ++keep_it;
            }
        }
        vec.erase(keep_it, vec.end());

        if (vec.size() >= kMaxIdlePerHost) {
            to_close.push_back(vec.front());
            vec.erase(vec.begin());
        }
        vec.push_back(c);
    }

    for (auto& old : to_close) close_conn(old);
}

size_t TlsHttpPool::idle_count() const {
    std::lock_guard<std::mutex> lk(pool_mu_);
    size_t total = 0;
    for (const auto& b : idle_pool_) total += b.conns.size();
    return total;
}

void TlsHttpPool::clear_idle() {
    std::vector<PooledConn> all;
    {
        std::lock_guard<std::mutex> lk(pool_mu_);
        for (auto& b : idle_pool_) {
            all.insert(all.end(), b.conns.begin(), b.conns.end());
        }
        idle_pool_.clear();
    }
    for (auto& c : all) close_conn(c);
}

std::string TlsHttpPool::last_tls_version() const {
    std::lock_guard<std::mutex> lk(pool_mu_);
    return last_tls_version_;
}

bool TlsHttpPool::open_conn(const std::string& host, const std::string& port,
                            int64_t deadline_ms, PooledConn& out, std::string& err_out) {
#ifdef _WIN32
    (void)host; (void)port; (void)deadline_ms; (void)out;
    err_out.assign("Native TLS pool is not supported on _WIN32");
    return false;
#else
    out = PooledConn{};
    if (!available()) {
        err_out.assign("TLS pool unavailable (libssl.so.3 not loaded)");
        return false;
    }

    const OpenSslDynLib& lib = OpenSslDynLib::instance();
    int fd = connect_tcp_nonblock_tls(host, port, deadline_ms, err_out);
    if (fd < 0) return false;

    void* ssl = lib.SSL_new(ctx_);
    if (!ssl) {
        ::close(fd);
        set_openssl_err(lib, err_out, "SSL_new failed: ", "out of memory");
        return false;
    }

    PooledConn conn{fd, ssl, 0};

    if (lib.SSL_set_fd(ssl, fd) != 1) {
        set_openssl_err(lib, err_out, "SSL_set_fd failed: ", "fd bind error");
        close_conn(conn);
        return false;
    }

    // Strict RFC 6125 identity verification + RFC 6066 SNI (DNS hostnames only).
    if (is_ip_literal(host)) {
        void* param = lib.SSL_get0_param(ssl);
        if (!param || lib.X509_VERIFY_PARAM_set1_ip_asc(param, host.c_str()) != 1) {
            set_err_prefix(err_out, "TLS IP verification setup failed for host: ", host.c_str());
            close_conn(conn);
            return false;
        }
    } else {
        if (lib.SSL_ctrl(ssl, kSslCtrlSetTlsextHostname, kTlsextNametypeHostName,
                         const_cast<char*>(host.c_str())) != 1 ||
            lib.SSL_set1_host(ssl, host.c_str()) != 1) {
            set_err_prefix(err_out, "TLS SNI/hostname setup failed for host: ", host.c_str());
            close_conn(conn);
            return false;
        }
    }

    for (;;) {
        if (StreamCancelScope::is_cancelled()) {
            err_out.assign("Cancelled by user");
            close_conn(conn);
            return false;
        }
        lib.ERR_clear_error();
        int rc = lib.SSL_connect(ssl);
        if (rc == 1) break;

        int se = lib.SSL_get_error(ssl, rc);
        if (se == kSslErrorWantRead || se == kSslErrorWantWrite) {
            short ev = (se == kSslErrorWantRead) ? POLLIN : POLLOUT;
            if (!poll_fd_cancellable(fd, ev, deadline_ms, err_out, "TLS handshake timed out")) {
                close_conn(conn);
                return false;
            }
            continue;
        }

        long vr = lib.SSL_get_verify_result(ssl);
        if (vr != kX509VOk) {
            set_verify_err(lib, vr, err_out);
        } else {
            set_openssl_err(lib, err_out, "TLS handshake failed: ", "SSL_connect error");
        }
        close_conn(conn);
        return false;
    }

    long verify_res = lib.SSL_get_verify_result(ssl);
    if (verify_res != kX509VOk) {
        set_verify_err(lib, verify_res, err_out);
        close_conn(conn);
        return false;
    }

    // P1-H9: Defense-in-depth post-handshake protocol version verification (fail closed).
    const int negotiated_ver = lib.SSL_version ? lib.SSL_version(ssl) : 0;
    const int required_ver   = static_cast<int>(allow_tls12_ ? kTls12Version : kTls13Version);
    if (negotiated_ver < required_ver) {
        const char* ver_name = (lib.SSL_get_version && lib.SSL_get_version(ssl))
                                   ? lib.SSL_get_version(ssl)
                                   : "unknown";
        set_err_prefix(err_out,
                       allow_tls12_ ? "TLS protocol version below 1.2 rejected: "
                                    : "TLS protocol version below 1.3 rejected: ",
                       ver_name);
        close_conn(conn);
        return false;
    }

    if (lib.SSL_get_version) {
        const char* ver = lib.SSL_get_version(ssl);
        if (ver && *ver) {
            std::lock_guard<std::mutex> lk(pool_mu_);
            last_tls_version_.assign(ver);
        }
    }

    connections_opened_.fetch_add(1, std::memory_order_relaxed);
    out = conn;
    return true;
#endif
}

bool TlsHttpPool::send_request_and_read_headers(
    const std::string& host,
    const std::string& port,
    const std::string& host_key,
    const std::string& req_bytes,
    int64_t step_timeout_ms,
    int64_t hard_deadline_ms,
    PooledConn& conn_out,
    detail::ParsedHttpHeaders& hdrs_out,
    std::string& leftover_out,
    std::string& err_out) {
#ifdef _WIN32
    (void)host; (void)port; (void)host_key; (void)req_bytes;
    (void)step_timeout_ms; (void)hard_deadline_ms; (void)conn_out;
    (void)hdrs_out; (void)leftover_out;
    err_out.assign("Native TLS pool is not supported on _WIN32");
    return false;
#else
    const OpenSslDynLib& lib = OpenSslDynLib::instance();
    auto step_deadline = [&]() -> int64_t {
        return std::min(hard_deadline_ms, detail::steady_now_ms() + step_timeout_ms);
    };

    for (int try_conn = 0; try_conn < 2; ++try_conn) {
        PooledConn conn;
        bool was_reused = (try_conn == 0) && acquire_idle(host_key, conn);
        if (!was_reused) {
            if (!open_conn(host, port, step_deadline(), conn, err_out)) {
                return false;
            }
        } else if (!is_conn_alive(conn, detail::steady_now_ms())) {
            // Pre-write liveness check caught dead idle socket before writing any bytes.
            close_conn(conn);
            continue;
        }

        std::string io_err;
        SslWriteStatus wst = ssl_write_all(lib, conn.fd, conn.ssl, req_bytes, step_deadline(), io_err);
        if (!wst.ok) {
            close_conn(conn);
            // P1-H10: Transparently drop dead pooled socket and reconnect ONLY when:
            //   1. Connection came from idle pool (was_reused == true), AND
            //   2. ZERO request bytes were written (any_bytes_written == false && pre_write_conn_dead), AND
            //   3. NOT timed out and NOT cancelled!
            if (was_reused && !wst.any_bytes_written && wst.pre_write_conn_dead &&
                !wst.timed_out && !StreamCancelScope::is_cancelled() &&
                detail::steady_now_ms() < hard_deadline_ms) {
                continue;
            }
            err_out = io_err.empty() ? std::string("HTTPS request send failed") : std::move(io_err);
            return false;
        }

        // P1-H10: Request bytes have already been transmitted (any_bytes_written == true).
        // NEVER transparently reconnect or re-POST on a fresh connection from this point onward!
        bool hdr_timed_out = false;
        if (read_headers_tls(lib, conn.fd, conn.ssl, step_deadline(), hdrs_out, leftover_out,
                             io_err, &hdr_timed_out)) {
            if (was_reused) connections_reused_.fetch_add(1, std::memory_order_relaxed);
            conn_out = conn;
            return true;
        }

        close_conn(conn);
        if (StreamCancelScope::is_cancelled()) {
            err_out.assign("Cancelled by user");
        } else if (hdr_timed_out) {
            err_out = io_err.empty() ? std::string("recv timed out") : std::move(io_err);
        } else if (io_err.find("Connection closed after request was sent") != std::string::npos ||
                   io_err.find("malformed HTTP response headers") != std::string::npos ||
                   io_err.find("HTTP response headers too large") != std::string::npos) {
            err_out = std::move(io_err);
        } else {
            set_err_prefix(err_out,
                           "Connection closed after request was sent (not retried to avoid duplicate POST): ",
                           io_err.c_str());
        }
        return false;
    }
    return false;
#endif
}

// =============================================================================
// TlsHttpPool::post_json
// =============================================================================
bool TlsHttpPool::post_json(
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& body,
    HttpResponse& out,
    int timeout_ms) {
    out = HttpResponse{};
#ifdef _WIN32
    (void)url; (void)headers; (void)body; (void)timeout_ms;
    out.error.assign("Native TLS pool is not supported on _WIN32");
    return false;
#else
    if (!available()) {
        out.error.assign("TLS pool unavailable (libssl.so.3 not loaded)");
        return false;
    }

    ParsedHttpsUrl u = parse_https_url(url);
    if (!u.valid) {
        set_err_prefix(out.error, "unsupported or malformed HTTPS URL: ", url.c_str());
        return false;
    }

    const int64_t eff_ms   = (timeout_ms > 0 ? timeout_ms : 60000);
    const int64_t deadline = detail::steady_now_ms() + eff_ms;
    std::string req        = build_https_post_request(u, headers, body, "*/*");

    PooledConn conn;
    detail::ParsedHttpHeaders hdrs;
    std::string leftover;
    if (!send_request_and_read_headers(u.host, u.port, u.host_key, req, eff_ms, deadline,
                                       conn, hdrs, leftover, out.error)) {
        return false;
    }

    out.status_code     = hdrs.status_code;
    out.retry_after_sec = hdrs.retry_after_sec;

    bool fully_consumed = false;
    if (!read_buffered_body_tls(OpenSslDynLib::instance(), conn.fd, conn.ssl,
                                hdrs, leftover, deadline, 0, out.body, fully_consumed, out.error)) {
        close_conn(conn);
        return false;
    }

    if (hdrs.should_keep_alive() && fully_consumed) {
        release_idle(u.host_key, conn);
    } else {
        close_conn(conn);
    }
    return true;
#endif
}

// =============================================================================
// TlsHttpPool::post_sse
// =============================================================================
bool TlsHttpPool::post_sse(
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& body,
    const std::function<bool(const std::string& event_name, const std::string& data_line)>& on_event,
    int& http_status_out,
    int& retry_after_out,
    std::string& err_body_out,
    std::string& err_out,
    int inactivity_timeout_ms) {
    http_status_out = 0;
    retry_after_out = -1;
    err_body_out.clear();
    err_out.clear();

#ifdef _WIN32
    (void)url; (void)headers; (void)body; (void)on_event; (void)inactivity_timeout_ms;
    err_out.assign("Native TLS pool is not supported on _WIN32");
    return false;
#else
    if (!available()) {
        err_out.assign("TLS pool unavailable (libssl.so.3 not loaded)");
        return false;
    }

    ParsedHttpsUrl u = parse_https_url(url);
    if (!u.valid) {
        set_err_prefix(err_out, "unsupported or malformed HTTPS URL: ", url.c_str());
        return false;
    }

    const OpenSslDynLib& lib    = OpenSslDynLib::instance();
    const int64_t inactivity_ms = (inactivity_timeout_ms > 0 ? inactivity_timeout_ms : 120000);
    const int64_t total_cap_ms  = std::max<int64_t>(1800000, inactivity_ms * 15);
    const int64_t hard_deadline = detail::SingleAttemptScope::limit(detail::steady_now_ms() + total_cap_ms);
    auto next_step_deadline = [&]() -> int64_t {
        return std::min(hard_deadline, detail::steady_now_ms() + inactivity_ms);
    };

    std::string req = build_https_post_request(u, headers, body, "text/event-stream");
    PooledConn conn;
    detail::ParsedHttpHeaders hdrs;
    std::string leftover;
    if (!send_request_and_read_headers(u.host, u.port, u.host_key, req, inactivity_ms, hard_deadline,
                                       conn, hdrs, leftover, err_out)) {
        return false;
    }

    http_status_out = hdrs.status_code;
    retry_after_out = hdrs.retry_after_sec;
    bool can_reuse  = hdrs.should_keep_alive();

    if (hdrs.status_code < 200 || hdrs.status_code >= 300) {
        const int64_t err_deadline = std::min(hard_deadline, detail::steady_now_ms() + 2000);
        bool fully_consumed = false;
        std::string dummy_err;
        (void)read_buffered_body_tls(lib, conn.fd, conn.ssl, hdrs, leftover,
                                     err_deadline, 16384, err_body_out, fully_consumed, dummy_err);
        if (can_reuse && fully_consumed) release_idle(u.host_key, conn);
        else close_conn(conn);
        err_out = extract_http_error_message(hdrs.status_code, err_body_out);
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
            cur_event = trim_ws_ascii(line.substr(6));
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

    auto noop_sink = [](const char*, size_t) -> bool { return true; };

    char tmp[4096];
    if (hdrs.chunked) {
        detail::ChunkedDecoder dec;
        if (!leftover.empty() && !dec.feed(leftover.data(), leftover.size(), feed_sse_bytes) && !stopped_by_cb) {
            err_out.assign("chunked SSE decode error");
            close_conn(conn);
            return false;
        }
        while (!dec.done() && !stopped_by_cb) {
            ssize_t n = ssl_read_some(lib, conn.fd, conn.ssl, tmp, sizeof(tmp),
                                      next_step_deadline(), err_out);
            if (n < 0) { close_conn(conn); return false; }
            if (n == 0) {
                close_conn(conn);
                err_out = "connection closed before SSE body complete";
                return false;
            }
            if (!dec.feed(tmp, static_cast<size_t>(n), feed_sse_bytes) && !stopped_by_cb) {
                err_out.assign("chunked SSE decode error");
                close_conn(conn);
                return false;
            }
        }
        if (stopped_by_cb && can_reuse && !StreamCancelScope::is_cancelled() && !dec.done()) {
            (void)dec.feed(nullptr, 0, noop_sink);
            const int64_t drain_deadline = detail::steady_now_ms() + 50;
            size_t drained = 0;
            std::string drain_err;
            while (!dec.done() && drained < 4096 && detail::steady_now_ms() < drain_deadline) {
                ssize_t n = ssl_read_some(lib, conn.fd, conn.ssl, tmp, sizeof(tmp), drain_deadline, drain_err);
                if (n <= 0) break;
                drained += static_cast<size_t>(n);
                if (!dec.feed(tmp, static_cast<size_t>(n), noop_sink)) break;
            }
        }
        if (!dec.done() || dec.has_trailing_bytes()) can_reuse = false;
    } else if (hdrs.has_content_length) {
        size_t consumed = 0;
        if (!leftover.empty()) {
            size_t take = std::min(leftover.size(), hdrs.content_length);
            consumed += take;
            if (leftover.size() > hdrs.content_length) can_reuse = false;
            if (!feed_sse_bytes(leftover.data(), take) && !stopped_by_cb) { close_conn(conn); return false; }
        }
        while (consumed < hdrs.content_length && !stopped_by_cb) {
            size_t ask = std::min(hdrs.content_length - consumed, sizeof(tmp));
            ssize_t n = ssl_read_some(lib, conn.fd, conn.ssl, tmp, ask, next_step_deadline(), err_out);
            if (n < 0) { close_conn(conn); return false; }
            if (n == 0) {
                close_conn(conn);
                err_out = "connection closed before SSE body complete";
                return false;
            }
            consumed += static_cast<size_t>(n);
            if (!feed_sse_bytes(tmp, static_cast<size_t>(n)) && !stopped_by_cb) { close_conn(conn); return false; }
        }
        if (consumed != hdrs.content_length) can_reuse = false;
    } else {
        can_reuse = false;
        if (!leftover.empty() && !feed_sse_bytes(leftover.data(), leftover.size()) && !stopped_by_cb) {
            close_conn(conn);
            return false;
        }
        while (!stopped_by_cb) {
            ssize_t n = ssl_read_some(lib, conn.fd, conn.ssl, tmp, sizeof(tmp), next_step_deadline(), err_out);
            if (n < 0) { close_conn(conn); return false; }
            if (n == 0) break;
            if (!feed_sse_bytes(tmp, static_cast<size_t>(n)) && !stopped_by_cb) { close_conn(conn); return false; }
        }
    }

    if (!stopped_by_cb && !line_buf.empty()) process_line(std::move(line_buf));

    if (StreamCancelScope::is_cancelled()) {
        close_conn(conn);
        err_out.assign("Cancelled by user");
        return false;
    }
    if (can_reuse) release_idle(u.host_key, conn);
    else close_conn(conn);
    return true;
#endif
}

} // namespace wh
