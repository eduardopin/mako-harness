#include "harness/collie_bridge.hpp"

#ifdef _WIN32
namespace wh {

bool CollieDurableServer::start_unix(const std::string& /*socket_path*/, CollieAdapter /*adapter*/, std::string& err) {
    err = "Collie AF_UNIX server is not supported on Windows";
    return false;
}

bool CollieDurableServer::start_http(const std::string& /*host*/,
                                     int /*port*/,
                                     const std::string& /*bearer_token*/,
                                     CollieAdapter /*adapter*/,
                                     std::string& err) {
    err = "Collie durable server is not enabled on Windows";
    return false;
}

void CollieDurableServer::stop() {
    running_.store(false, std::memory_order_release);
    ready_.store(false, std::memory_order_release);
}

bool CollieDurableServer::is_phone_active() const {
    return false;
}

} // namespace wh
#else
#include "harness/sha256.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>

namespace wh {

bool CollieDurableServer::start_unix(const std::string& socket_path, CollieAdapter adapter, std::string& err) {
    stop();
    err.clear();

    if (socket_path.empty()) {
        err = "socket_path must not be empty";
        return false;
    }

    struct sockaddr_un addr{};
    if (socket_path.size() > 103u || socket_path.size() >= sizeof(addr.sun_path)) {
        err = "socket_path exceeds 103-byte sun_path limit";
        return false;
    }

    namespace fs = std::filesystem;
    fs::path sp(socket_path);
    fs::path parent = sp.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        struct stat pre_pst{};
        if (::lstat(parent.c_str(), &pre_pst) == 0) {
            if (S_ISLNK(pre_pst.st_mode)) {
                err = "refusing symlink socket parent dir: " + parent.string();
                return false;
            }
            if (!S_ISDIR(pre_pst.st_mode)) {
                err = "socket parent path is not a directory";
                return false;
            }
        }
        std::vector<fs::path> missing_dirs;
        fs::path cur = parent;
        while (!cur.empty() && !fs::exists(cur, ec)) {
            missing_dirs.push_back(cur);
            fs::path next = cur.parent_path();
            if (next == cur) break;
            cur = next;
        }
        if (!fs::exists(parent, ec)) {
            if (!fs::create_directories(parent, ec) && ec) {
                err = "failed to create socket parent dir: " + ec.message();
                return false;
            }
        }
        for (const auto& d : missing_dirs) {
            (void)::chmod(d.c_str(), 0700);
        }
        const int dfd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dfd < 0) {
            err = "refusing symlink or non-directory socket parent dir: " + std::string(std::strerror(errno));
            return false;
        }
        struct stat pst{};
        if (::fstat(dfd, &pst) != 0 || !S_ISDIR(pst.st_mode)) {
            ::close(dfd);
            err = "socket parent path is not a directory";
            return false;
        }
        if (pst.st_uid == ::geteuid()) {
            if (::fchmod(dfd, 0700) != 0) {
                ::close(dfd);
                err = "failed to chmod(0700) socket parent dir: " + std::string(std::strerror(errno));
                return false;
            }
        }
        ::close(dfd);
    }

    struct stat st{};
    if (::lstat(socket_path.c_str(), &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            err = "refusing to unlink non-socket path at socket_path";
            return false;
        }
        if (st.st_uid != ::geteuid()) {
            err = "refusing to unlink socket owned by another user";
            return false;
        }
        if (::unlink(socket_path.c_str()) != 0) {
            err = "failed to remove stale socket: " + std::string(std::strerror(errno));
            return false;
        }
    }

    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        err = "socket(AF_UNIX) failed: " + std::string(std::strerror(errno));
        return false;
    }
    set_cloexec(fd);
    set_nonblocking(fd);

    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, socket_path.c_str(), socket_path.size() + 1);

    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        err = "bind(AF_UNIX) failed: " + std::string(std::strerror(errno));
        ::close(fd);
        return false;
    }

    if (::chmod(socket_path.c_str(), 0600) != 0) {
        err = "chmod(0600) on unix socket failed: " + std::string(std::strerror(errno));
        ::close(fd);
        ::unlink(socket_path.c_str());
        return false;
    }

    if (::listen(fd, 64) != 0) {
        err = "listen(AF_UNIX) failed: " + std::string(std::strerror(errno));
        ::close(fd);
        ::unlink(socket_path.c_str());
        return false;
    }

    return finish_start(fd, true, socket_path, 0, false, "", std::move(adapter), err);
}

bool CollieDurableServer::start_http(const std::string& host,
                                     int port,
                                     const std::string& bearer_token,
                                     CollieAdapter adapter,
                                     std::string& err) {
    stop();
    err.clear();

    const std::string trimmed_tok = trim(bearer_token);
    if (trimmed_tok.size() < 32u || trimmed_tok != bearer_token) {
        err = "bearer_token must be at least 32 printable ASCII characters with no leading/trailing spaces";
        return false;
    }
    for (unsigned char c : trimmed_tok) {
        if (c < 0x21u || c > 0x7Eu) {
            err = "bearer_token must contain only printable ASCII characters with no spaces";
            return false;
        }
    }
    if (port < 0 || port > 65535) {
        err = "invalid TCP port";
        return false;
    }

    std::string bind_ip = (host.empty() || host == "localhost") ? "127.0.0.1" : host;

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(static_cast<uint16_t>(port));
    if (::inet_pton(AF_INET, bind_ip.c_str(), &addr.sin_addr) != 1) {
        err = "invalid IPv4 bind host: " + host;
        return false;
    }
    const uint32_t host_ip = ntohl(addr.sin_addr.s_addr);
    if ((host_ip & 0xFF000000u) != 0x7F000000u) {
        err = "HTTP bind host must be loopback IPv4 (127.0.0.0/8): " + host;
        return false;
    }

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        err = "socket(AF_INET) failed: " + std::string(std::strerror(errno));
        return false;
    }
    set_cloexec(fd);
    set_nonblocking(fd);

    int yes = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        err = "bind(AF_INET) failed: " + std::string(std::strerror(errno));
        ::close(fd);
        return false;
    }

    struct sockaddr_in actual{};
    socklen_t actual_len = sizeof(actual);
    if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&actual), &actual_len) != 0) {
        err = "getsockname failed: " + std::string(std::strerror(errno));
        ::close(fd);
        return false;
    }
    int resolved_port = static_cast<int>(ntohs(actual.sin_port));

    if (::listen(fd, 64) != 0) {
        err = "listen(AF_INET) failed: " + std::string(std::strerror(errno));
        ::close(fd);
        return false;
    }

    return finish_start(fd, false, "", resolved_port, true, bearer_token, std::move(adapter), err);
}

void CollieDurableServer::stop() {
    bool was_running = running_.exchange(false, std::memory_order_acq_rel);
    stop_requested_.store(true, std::memory_order_release);

    if (wakeup_pipe_[1] >= 0) {
        char b = 'x';
        ssize_t r = ::write(wakeup_pipe_[1], &b, 1);
        (void)r;
    }

    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }

    {
        std::lock_guard<std::mutex> lk(dedup_mu_);
        for (auto& [_, entry] : dedup_map_) {
            if (entry.cv) entry.cv->notify_all();
        }
    }

    {
        std::lock_guard<std::mutex> lk(queue_mu_);
        queue_cv_.notify_all();
    }
    for (auto& w : workers_) {
        if (w.joinable()) w.join();
    }
    workers_.clear();

    {
        std::lock_guard<std::mutex> lk(queue_mu_);
        while (!client_queue_.empty()) {
            ::close(client_queue_.front());
            client_queue_.pop_front();
        }
    }

    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (wakeup_pipe_[0] >= 0) {
        ::close(wakeup_pipe_[0]);
        wakeup_pipe_[0] = -1;
    }
    if (wakeup_pipe_[1] >= 0) {
        ::close(wakeup_pipe_[1]);
        wakeup_pipe_[1] = -1;
    }

    if (was_running && is_unix_ && !socket_path_.empty()) {
        ::unlink(socket_path_.c_str());
    }

    ready_.store(false, std::memory_order_release);
    has_polled_.store(false, std::memory_order_release);
    last_poll_ms_.store(0, std::memory_order_release);
    socket_path_.clear();
    bound_port_ = 0;
    is_unix_ = false;
    require_auth_ = false;
    bearer_token_.clear();
}

bool CollieDurableServer::is_phone_active() const {
    if (!has_polled_.load(std::memory_order_acquire)) return false;
    int64_t last = last_poll_ms_.load(std::memory_order_acquire);
    int64_t diff = steady_now_ms() - last;
    return diff >= 0 && diff <= kPhoneActiveMs;
}

int64_t CollieDurableServer::steady_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void CollieDurableServer::set_cloexec(int fd) {
    int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags >= 0) (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

void CollieDurableServer::set_nonblocking(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

std::string CollieDurableServer::to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string CollieDurableServer::trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string CollieDurableServer::generate_epoch_hex() {
    uint8_t bytes[16]{};
    bool got_urandom = false;
    int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t got = 0;
        while (got < sizeof(bytes)) {
            ssize_t n = ::read(fd, bytes + got, sizeof(bytes) - got);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            got += static_cast<size_t>(n);
        }
        ::close(fd);
        got_urandom = (got == sizeof(bytes));
    }

    if (got_urandom) {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(32);
        for (uint8_t b : bytes) {
            out.push_back(kHex[b >> 4]);
            out.push_back(kHex[b & 0x0Fu]);
        }
        return out;
    }

    std::random_device rd;
    uint64_t seed[4] = {
        static_cast<uint64_t>(rd()) | (static_cast<uint64_t>(rd()) << 32),
        static_cast<uint64_t>(steady_now_ms()),
        static_cast<uint64_t>(::getpid()),
        static_cast<uint64_t>(rd())
    };
    return Sha256::hash_hex(seed, sizeof(seed), 32);
}

bool CollieDurableServer::const_time_equals(const std::string& provided, const std::string& expected) {
    volatile uint8_t diff = (provided.size() != expected.size()) ? 1u : 0u;
    for (size_t i = 0; i < expected.size(); ++i) {
        uint8_t a = (i < provided.size()) ? static_cast<uint8_t>(provided[i]) : 0u;
        uint8_t b = static_cast<uint8_t>(expected[i]);
        diff = static_cast<uint8_t>(diff | (a ^ b));
    }
    return diff == 0u;
}

bool CollieDurableServer::check_bearer_auth(const std::map<std::string, std::string>& headers,
                                            const std::string& expected_token) {
    auto it = headers.find("authorization");
    if (it == headers.end()) return false;
    const std::string& v = it->second;
    if (v.size() < 7) return false;
    std::string prefix = to_lower(v.substr(0, 7));
    if (prefix != "bearer ") return false;
    std::string token = v.substr(7);
    return const_time_equals(token, expected_token);
}

int CollieDurableServer::hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool CollieDurableServer::url_decode(const std::string& in, std::string& out, bool plus_as_space) {
    out.clear();
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (c == '%') {
            if (i + 2 >= in.size()) return false;
            int hi = hex_val(in[i + 1]);
            int lo = hex_val(in[i + 2]);
            if (hi < 0 || lo < 0) return false;
            unsigned char decoded = static_cast<unsigned char>((hi << 4) | lo);
            if (decoded == 0) return false;
            out.push_back(static_cast<char>(decoded));
            i += 2;
        } else if (c == '+' && plus_as_space) {
            out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    return true;
}

bool CollieDurableServer::parse_query(const std::string& query, std::map<std::string, std::string>& out) {
    out.clear();
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        std::string pair = (amp == std::string::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
        if (!pair.empty()) {
            size_t eq = pair.find('=');
            std::string raw_k = (eq == std::string::npos) ? pair : pair.substr(0, eq);
            std::string raw_v = (eq == std::string::npos) ? "" : pair.substr(eq + 1);
            std::string k, v;
            if (!url_decode(raw_k, k, true) || !url_decode(raw_v, v, true)) return false;
            out[std::move(k)] = std::move(v);
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return true;
}

bool CollieDurableServer::parse_u64(const std::string& s, uint64_t& out) {
    if (s.empty()) return false;
    uint64_t val = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        uint64_t d = static_cast<uint64_t>(c - '0');
        if (val > (UINT64_MAX - d) / 10u) return false;
        val = val * 10u + d;
    }
    out = val;
    return true;
}

bool CollieDurableServer::parse_i64(const std::string& s, int64_t& out) {
    if (s.empty()) return false;
    size_t i = 0;
    bool neg = false;
    if (s[0] == '-') {
        neg = true;
        i = 1;
    }
    if (i >= s.size()) return false;
    uint64_t val = 0;
    for (; i < s.size(); ++i) {
        char c = s[i];
        if (c < '0' || c > '9') return false;
        uint64_t d = static_cast<uint64_t>(c - '0');
        if (val > (static_cast<uint64_t>(INT64_MAX) - d) / 10u) return false;
        val = val * 10u + d;
    }
    out = neg ? -static_cast<int64_t>(val) : static_cast<int64_t>(val);
    return true;
}

bool CollieDurableServer::is_valid_id(const std::string& id) {
    if (id.empty() || id.size() > 128u) return false;
    for (size_t i = 0; i < id.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(id[i]);
        if (c <= 0x20u || c == 0x7Fu) return false;
        if (c == '/' || c == '?' || c == '#') return false;
        if (c == 0xC2u && i + 1 < id.size()) {
            unsigned char next = static_cast<unsigned char>(id[i + 1]);
            if (next >= 0x80u && next <= 0x9Fu) return false;
        }
    }
    return true;
}

bool CollieDurableServer::is_valid_history_cursor(const std::string& cursor) {
    if (cursor.empty() || cursor.size() > 512u) return false;
    for (unsigned char c : cursor) {
        if (c < 0x21u || c > 0x7Eu) return false;
    }
    return true;
}

bool CollieDurableServer::has_control_chars(const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x20u || c == 0x7Fu) return true;
        if (c == 0xC2u && i + 1 < s.size()) {
            unsigned char next = static_cast<unsigned char>(s[i + 1]);
            if (next >= 0x80u && next <= 0x9Fu) return true;
        }
    }
    return false;
}

size_t CollieDurableServer::utf8_codepoints(const std::string& s) {
    size_t count = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0u) != 0x80u) ++count;
    }
    return count;
}

bool CollieDurableServer::etag_matches(const std::string& if_none_match, const std::string& current_etag) {
    size_t pos = 0;
    while (pos < if_none_match.size()) {
        size_t comma = if_none_match.find(',', pos);
        std::string tok = trim((comma == std::string::npos)
                                   ? if_none_match.substr(pos)
                                   : if_none_match.substr(pos, comma - pos));
        if (tok == "*") return true;
        if (tok.size() >= 2 && (tok[0] == 'W' || tok[0] == 'w') && tok[1] == '/') {
            tok = trim(tok.substr(2));
        }
        if (tok == current_etag) return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

const char* CollieDurableServer::reason_phrase(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 422: return "Unprocessable Entity";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        default:  return "Error";
    }
}

CollieDurableServer::HttpResponseData CollieDurableServer::make_error(int status, const std::string& code) {
    HttpResponseData r;
    r.status = status;
    Json j = Json::object();
    j["code"] = code;
    r.body = j.dump();
    r.has_body = true;
    return r;
}

CollieDurableServer::HttpResponseData CollieDurableServer::make_problem(int status,
                                                                        const Json& err_body,
                                                                        const std::string& fallback_code) {
    if (err_body.is_object() && err_body.has("code") && err_body.get("code").is_string()) {
        return make_json(status > 0 ? status : 400, err_body);
    }
    return make_error(status > 0 ? status : 400, fallback_code.empty() ? "internal" : fallback_code);
}

CollieDurableServer::HttpResponseData CollieDurableServer::make_incompatible(const std::string& header_val) {
    Json j = Json::object();
    j["code"] = "incompatible";
    Json range = Json::object();
    range["min"] = 1;
    range["max"] = 1;
    j["range"] = range;

    std::string t = trim(header_val);
    int64_t client_ver = 0;
    if (!t.empty() && parse_i64(t, client_ver)) {
        Json refusal = Json::object();
        refusal["code"] = "version";
        Json collie_arr = Json::array();
        collie_arr.push(client_ver);
        collie_arr.push(client_ver);
        refusal["collie"] = std::move(collie_arr);
        Json prog_arr = Json::array();
        prog_arr.push(1);
        prog_arr.push(1);
        refusal["program"] = std::move(prog_arr);
        refusal["client"] = client_ver;
        refusal["range"]  = range;
        j["refusal"] = std::move(refusal);
    }
    return make_json(409, j);
}

CollieDurableServer::HttpResponseData CollieDurableServer::make_json(int status, const Json& j) {
    HttpResponseData r;
    r.status = status;
    r.body = j.dump();
    r.has_body = true;
    return r;
}

std::string CollieDurableServer::extract_first_string(const Json& obj,
                                                      std::initializer_list<const char*> keys) {
    for (const char* k : keys) {
        if (obj.has(k) && obj.get(k).is_string()) {
            return obj.get(k).as_str();
        }
    }
    return "";
}

bool CollieDurableServer::finish_start(int fd,
                                       bool is_unix,
                                       const std::string& sock_path,
                                       int port,
                                       bool require_auth,
                                       const std::string& token,
                                       CollieAdapter adapter,
                                       std::string& err) {
    if (::pipe(wakeup_pipe_) != 0) {
        err = "pipe() failed: " + std::string(std::strerror(errno));
        ::close(fd);
        if (is_unix && !sock_path.empty()) ::unlink(sock_path.c_str());
        return false;
    }
    set_cloexec(wakeup_pipe_[0]);
    set_cloexec(wakeup_pipe_[1]);
    set_nonblocking(wakeup_pipe_[0]);
    set_nonblocking(wakeup_pipe_[1]);

    listen_fd_    = fd;
    is_unix_      = is_unix;
    socket_path_  = sock_path;
    bound_port_   = port;
    require_auth_ = require_auth;
    bearer_token_ = token;
    adapter_      = std::move(adapter);
    if (adapter_.host_name.empty()) adapter_.host_name = "warp-harness";
    if (adapter_.host_name.size() > 64u) {
        size_t cut = 64u;
        while (cut > 0 && (static_cast<unsigned char>(adapter_.host_name[cut]) & 0xC0u) == 0x80u) --cut;
        adapter_.host_name.resize(cut);
    }
    if (adapter_.transport_is_unix) {
        adapter_.transport_is_unix->store(is_unix, std::memory_order_release);
    }

    epoch_ = generate_epoch_hex();

    {
        std::lock_guard<std::mutex> lk(dedup_mu_);
        dedup_order_.clear();
        dedup_map_.clear();
    }
    has_polled_.store(false, std::memory_order_release);
    last_poll_ms_.store(0, std::memory_order_release);
    stop_requested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    workers_.reserve(kWorkerThreads);
    for (int i = 0; i < kWorkerThreads; ++i) {
        workers_.emplace_back([this]() { worker_loop(); });
    }
    accept_thread_ = std::thread([this]() { accept_loop(); });
    return true;
}

void CollieDurableServer::accept_loop() {
    while (!stop_requested_.load(std::memory_order_acquire)) {
        struct pollfd pfds[2]{};
        pfds[0].fd     = listen_fd_;
        pfds[0].events = POLLIN;
        pfds[1].fd     = wakeup_pipe_[0];
        pfds[1].events = POLLIN;

        int rc = ::poll(pfds, 2, 200);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) continue;

        if (pfds[1].revents & POLLIN) {
            char drain[64];
            while (::read(wakeup_pipe_[0], drain, sizeof(drain)) > 0) {}
            if (stop_requested_.load(std::memory_order_acquire)) break;
        }

        if (pfds[0].revents & POLLIN) {
            for (;;) {
                int cfd = ::accept(listen_fd_, nullptr, nullptr);
                if (cfd < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    break;
                }
                set_cloexec(cfd);
                set_nonblocking(cfd);
                {
                    std::lock_guard<std::mutex> lk(queue_mu_);
                    client_queue_.push_back(cfd);
                }
                queue_cv_.notify_one();
            }
        }
    }
}

void CollieDurableServer::worker_loop() {
    for (;;) {
        int cfd = -1;
        {
            std::unique_lock<std::mutex> lk(queue_mu_);
            queue_cv_.wait(lk, [this]() {
                return stop_requested_.load(std::memory_order_acquire) || !client_queue_.empty();
            });
            if (client_queue_.empty()) {
                if (stop_requested_.load(std::memory_order_acquire)) break;
                continue;
            }
            cfd = client_queue_.front();
            client_queue_.pop_front();
        }
        handle_connection(cfd);
        graceful_close(cfd);
    }
}

void CollieDurableServer::graceful_close(int fd) {
    (void)::shutdown(fd, SHUT_WR);
    char drain[4096];
    size_t drained = 0;
    int64_t deadline = steady_now_ms() + 20;
    while (drained < 256u * 1024u) {
        ssize_t n = ::recv(fd, drain, sizeof(drain), 0);
        if (n > 0) {
            drained += static_cast<size_t>(n);
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            int64_t rem = deadline - steady_now_ms();
            if (rem <= 0) break;
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, static_cast<int>(rem)) <= 0) break;
            continue;
        }
        break;
    }
    ::close(fd);
}

bool CollieDurableServer::wait_fd(int fd, short events, int timeout_ms) {
    if (timeout_ms <= 0) return false;
    int64_t deadline = steady_now_ms() + timeout_ms;
    while (!stop_requested_.load(std::memory_order_acquire)) {
        int64_t rem = deadline - steady_now_ms();
        if (rem <= 0) return false;
        int slice = static_cast<int>(std::min<int64_t>(rem, 50));
        struct pollfd pfd{};
        pfd.fd     = fd;
        pfd.events = events;
        int rc = ::poll(&pfd, 1, slice);
        if (rc > 0) {
            return (pfd.revents & (events | POLLHUP | POLLERR)) != 0;
        }
        if (rc < 0 && errno != EINTR) return false;
    }
    return false;
}

bool CollieDurableServer::recv_more(int fd, std::string& buf, size_t max_add, int timeout_ms) {
    if (timeout_ms <= 0) return false;
    const int64_t deadline = steady_now_ms() + timeout_ms;
    if (!wait_fd(fd, POLLIN, timeout_ms)) return false;
    char tmp[4096];
    size_t to_read = std::min(sizeof(tmp), max_add);
    for (;;) {
        ssize_t n = ::recv(fd, tmp, to_read, 0);
        if (n > 0) {
            buf.append(tmp, static_cast<size_t>(n));
            return true;
        }
        if (n == 0) return false;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            const int rem = static_cast<int>(std::max<int64_t>(0, deadline - steady_now_ms()));
            if (!wait_fd(fd, POLLIN, rem)) return false;
            continue;
        }
        return false;
    }
}

bool CollieDurableServer::send_all(int fd, const std::string& data, int64_t deadline_ms) {
    const int64_t eff_deadline = (deadline_ms > 0) ? deadline_ms : (steady_now_ms() + kClientTimeoutMs);
    size_t sent = 0;
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    while (sent < data.size()) {
        ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, flags);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const int rem = static_cast<int>(std::max<int64_t>(0, eff_deadline - steady_now_ms()));
            if (!wait_fd(fd, POLLOUT, rem)) return false;
            continue;
        }
        return false;
    }
    return true;
}

void CollieDurableServer::write_response(int fd, const HttpResponseData& resp, int64_t deadline_ms) {
    std::string raw;
    raw.reserve(256 + resp.body.size());
    raw += "HTTP/1.1 " + std::to_string(resp.status) + " " + reason_phrase(resp.status) + "\r\n";
    raw += "X-Collie-Session: 1\r\n";
    raw += "Cache-Control: no-store\r\n";
    for (const auto& [k, v] : resp.extra_headers) {
        raw += k + ": " + v + "\r\n";
    }
    if (resp.has_body && resp.status != 304 && resp.status != 204) {
        raw += "Content-Type: application/json\r\n";
        raw += "Content-Length: " + std::to_string(resp.body.size()) + "\r\n";
        raw += "Connection: close\r\n\r\n";
        raw += resp.body;
    } else {
        raw += "Connection: close\r\n\r\n";
    }
    (void)send_all(fd, raw, deadline_ms);
}

void CollieDurableServer::handle_connection(int fd) {
    const int64_t conn_deadline_ms = steady_now_ms() + kClientTimeoutMs;
    auto rem_ms = [conn_deadline_ms]() -> int {
        const int64_t rem = conn_deadline_ms - steady_now_ms();
        return rem > 0 ? static_cast<int>(rem) : 0;
    };

    std::string buf;
    buf.reserve(4096);

    size_t hdr_end = std::string::npos;
    while (hdr_end == std::string::npos) {
        hdr_end = buf.find("\r\n\r\n");
        if (hdr_end != std::string::npos) break;
        if (buf.size() >= kMaxHeaderBytes) {
            write_response(fd, make_error(400, "bad-request"), conn_deadline_ms);
            return;
        }
        size_t room = kMaxHeaderBytes - buf.size();
        const int rem = rem_ms();
        if (rem <= 0 || !recv_more(fd, buf, room, rem)) {
            return;
        }
    }

    HttpRequest req;
    size_t line_end = buf.find("\r\n");
    if (line_end == std::string::npos || line_end > hdr_end) {
        write_response(fd, make_error(400, "bad-request"));
        return;
    }
    std::string req_line = buf.substr(0, line_end);
    size_t sp1 = req_line.find(' ');
    size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : req_line.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos || sp1 == 0 || sp2 == sp1 + 1) {
        write_response(fd, make_error(400, "bad-request"));
        return;
    }
    req.method = req_line.substr(0, sp1);
    req.target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
    std::string version = req_line.substr(sp2 + 1);
    if (version.compare(0, 5, "HTTP/") != 0) {
        write_response(fd, make_error(400, "bad-request"));
        return;
    }

    size_t qpos = req.target.find('?');
    if (qpos == std::string::npos) {
        req.path = req.target;
    } else {
        req.path  = req.target.substr(0, qpos);
        req.query = req.target.substr(qpos + 1);
    }

    size_t pos = line_end + 2;
    while (pos < hdr_end) {
        size_t next = buf.find("\r\n", pos);
        if (next == std::string::npos || next > hdr_end) break;
        std::string hline = buf.substr(pos, next - pos);
        size_t colon = hline.find(':');
        if (colon == std::string::npos || colon == 0) {
            write_response(fd, make_error(400, "bad-request"));
            return;
        }
        std::string hname = to_lower(trim(hline.substr(0, colon)));
        std::string hval  = trim(hline.substr(colon + 1));
        auto it = req.headers.find(hname);
        if (it == req.headers.end()) {
            req.headers.emplace(std::move(hname), std::move(hval));
        } else {
            it->second += ", " + hval;
        }
        pos = next + 2;
    }

    if (require_auth_) {
        if (!check_bearer_auth(req.headers, bearer_token_)) {
            HttpResponseData resp = make_error(401, "unauthorized");
            resp.extra_headers.emplace_back("WWW-Authenticate", "Bearer");
            write_response(fd, resp);
            return;
        }
    }

    std::string leftover = buf.substr(hdr_end + 4);
    auto te_it = req.headers.find("transfer-encoding");
    bool is_chunked = (te_it != req.headers.end() &&
                       to_lower(te_it->second).find("chunked") != std::string::npos);

    if (is_chunked) {
        auto exp_it = req.headers.find("expect");
        if (exp_it != req.headers.end() && to_lower(exp_it->second) == "100-continue") {
            (void)send_all(fd, "HTTP/1.1 100 Continue\r\n\r\n", conn_deadline_ms);
        }
        int body_rc = read_chunked_body(fd, leftover, req.body, conn_deadline_ms);
        if (body_rc == 413) {
            write_response(fd, make_error(413, "too-large"), conn_deadline_ms);
            return;
        }
        if (body_rc != 200) {
            write_response(fd, make_error(400, "bad-request"), conn_deadline_ms);
            return;
        }
    } else {
        auto cl_it = req.headers.find("content-length");
        if (cl_it != req.headers.end()) {
            uint64_t cl = 0;
            if (!parse_u64(trim(cl_it->second), cl)) {
                write_response(fd, make_error(400, "bad-request"), conn_deadline_ms);
                return;
            }
            if (cl > kMaxBodyBytes) {
                write_response(fd, make_error(413, "too-large"), conn_deadline_ms);
                return;
            }
            auto exp_it = req.headers.find("expect");
            if (exp_it != req.headers.end() && to_lower(exp_it->second) == "100-continue") {
                (void)send_all(fd, "HTTP/1.1 100 Continue\r\n\r\n", conn_deadline_ms);
            }
            req.body = std::move(leftover);
            if (req.body.size() > cl) {
                req.body.resize(static_cast<size_t>(cl));
            }
            while (req.body.size() < cl) {
                size_t need = static_cast<size_t>(cl) - req.body.size();
                const int rem = rem_ms();
                if (rem <= 0 || !recv_more(fd, req.body, need, rem)) {
                    write_response(fd, make_error(400, "bad-request"), conn_deadline_ms);
                    return;
                }
            }
        } else {
            req.body.clear();
        }
    }

    last_poll_ms_.store(steady_now_ms(), std::memory_order_release);
    has_polled_.store(true, std::memory_order_release);

    HttpResponseData resp = route_request(req);
    write_response(fd, resp, steady_now_ms() + kClientTimeoutMs);
}

int CollieDurableServer::read_chunked_body(int fd, std::string& raw, std::string& out, int64_t deadline_ms) {
    auto rem_ms = [deadline_ms]() -> int {
        const int64_t rem = deadline_ms - steady_now_ms();
        return rem > 0 ? static_cast<int>(rem) : 0;
    };
    out.clear();
    size_t pos = 0;
    for (;;) {
        size_t crlf = raw.find("\r\n", pos);
        while (crlf == std::string::npos) {
            if (raw.size() - pos > 1024) return 400;
            const int rem = rem_ms();
            if (rem <= 0 || !recv_more(fd, raw, 4096, rem)) return 400;
            crlf = raw.find("\r\n", pos);
        }
        std::string size_str = raw.substr(pos, crlf - pos);
        size_t semi = size_str.find(';');
        if (semi != std::string::npos) size_str = size_str.substr(0, semi);
        size_str = trim(size_str);
        if (size_str.empty()) return 400;

        uint64_t chunk_sz = 0;
        for (char c : size_str) {
            int hv = hex_val(c);
            if (hv < 0) return 400;
            if (chunk_sz > (UINT64_MAX >> 4)) return 413;
            chunk_sz = (chunk_sz << 4) | static_cast<uint64_t>(hv);
        }
        pos = crlf + 2;

        if (chunk_sz == 0) {
            return 200;
        }
        if (chunk_sz > kMaxBodyBytes || out.size() + chunk_sz > kMaxBodyBytes) {
            return 413;
        }
        while (raw.size() - pos < chunk_sz + 2) {
            size_t need = static_cast<size_t>(chunk_sz + 2) - (raw.size() - pos);
            const int rem = rem_ms();
            if (rem <= 0 || !recv_more(fd, raw, std::min<size_t>(need, 4096), rem)) return 400;
        }
        out.append(raw, pos, static_cast<size_t>(chunk_sz));
        pos += static_cast<size_t>(chunk_sz);
        if (raw[pos] != '\r' || raw[pos + 1] != '\n') return 400;
        pos += 2;
    }
}

} // namespace wh
#endif // !_WIN32
