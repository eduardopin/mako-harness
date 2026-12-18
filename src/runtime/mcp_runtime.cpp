#include "harness/mcp_runtime.hpp"

#include "harness/hooks.hpp"
#include "harness/http_client.hpp"
#include "harness/tls_pool.hpp"
#include "harness/types.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string_view>
#include <sys/stat.h>
#ifndef _WIN32
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
extern "C" char** environ;
#endif

namespace wh {

namespace {

constexpr size_t kMaxConfigFileBytes   = 2ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxRpcFrameBytes     = 64ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxHeaderBlockBytes  = 16384;

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

std::string trim_ascii(std::string_view sv) {
    size_t a = 0;
    while (a < sv.size() && std::isspace(static_cast<unsigned char>(sv[a]))) ++a;
    size_t b = sv.size();
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1]))) --b;
    return std::string(sv.substr(a, b - a));
}

std::string collapse_one_line(const std::string& text, size_t max_chars = 120) {
    std::string out;
    out.reserve(std::min(text.size(), max_chars));
    bool prev_space = false;
    for (char c : text) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c == ' ') {
            if (prev_space || out.empty()) continue;
            prev_space = true;
        } else {
            prev_space = false;
        }
        out.push_back(c);
        if (out.size() >= max_chars) break;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

#ifndef _WIN32
bool set_cloexec(int fd) {
    int flags = ::fcntl(fd, F_GETFD);
    if (flags < 0) return false;
    return ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

void clear_cloexec(int fd) {
    int flags = ::fcntl(fd, F_GETFD);
    if (flags >= 0 && (flags & FD_CLOEXEC)) {
        (void)::fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC);
    }
}

void set_nonblock(int fd) {
    int flags = ::fcntl(fd, F_GETFL);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

bool create_cloexec_pipe(int fds[2]) {
#if defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        fds[0] = fds[1] = -1;
        return false;
    }
    return true;
#else
    if (::pipe(fds) != 0) {
        fds[0] = fds[1] = -1;
        return false;
    }
    if (!set_cloexec(fds[0]) || !set_cloexec(fds[1])) {
        ::close(fds[0]);
        ::close(fds[1]);
        fds[0] = fds[1] = -1;
        return false;
    }
    return true;
#endif
}
#endif

bool is_blocked_env_key(std::string_view key) {
    if (key.empty() || key.find('=') != std::string_view::npos || key.find('\0') != std::string_view::npos) {
        return true;
    }
    if (key.rfind("LD_", 0) == 0 || key.rfind("DYLD_", 0) == 0) {
        return true;
    }
    return key == "BASH_ENV" || key == "ENV" || key == "IFS" || key == "CDPATH";
}

std::vector<std::string> build_scrubbed_env(const std::map<std::string, std::string>& declared_env) {
    static constexpr const char* kSafeBaseKeys[] = {
        "PATH",
        "HOME",
        "USER",
        "LOGNAME",
        "TMPDIR",
        "LANG",
        "LC_ALL",
        "LC_CTYPE",
        "TERM",
        "XDG_CONFIG_HOME",
        "XDG_CACHE_HOME",
        "XDG_DATA_HOME",
        "XDG_RUNTIME_DIR",
        "SSL_CERT_FILE",
        "SSL_CERT_DIR",
        "HTTP_PROXY",
        "HTTPS_PROXY",
        "NO_PROXY",
        "http_proxy",
        "https_proxy",
        "no_proxy",
    };

    std::map<std::string, std::string> env_map;
    for (const char* k : kSafeBaseKeys) {
        if (const char* val = std::getenv(k); val != nullptr) {
            env_map[k] = val;
        }
    }
    if (env_map.find("PATH") == env_map.end() || env_map["PATH"].empty()) {
        env_map["PATH"] = "/usr/local/bin:/usr/bin:/bin";
    }

    for (const auto& [k, v] : declared_env) {
        if (is_blocked_env_key(k)) continue;
        if (v.find('\0') != std::string::npos) continue;
        env_map[k] = v;
    }

    std::vector<std::string> out;
    out.reserve(env_map.size());
    for (const auto& [k, v] : env_map) {
        out.push_back(k + "=" + v);
    }
    return out;
}

bool read_config_file_bounded(const std::string& path,
                              bool reject_symlinks,
                              std::string& out) {
    out.clear();
    if (path.empty()) return false;
#ifdef _WIN32
    namespace fs = std::filesystem;
    std::error_code ec;
    auto st = reject_symlinks ? fs::symlink_status(path, ec) : fs::status(path, ec);
    if (ec || (reject_symlinks && fs::is_symlink(st)) || !fs::is_regular_file(st)) {
        return false;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    char buf[4096];
    while (ifs && out.size() < kMaxConfigFileBytes) {
        size_t chunk = std::min(sizeof(buf), kMaxConfigFileBytes - out.size());
        ifs.read(buf, static_cast<std::streamsize>(chunk));
        std::streamsize n = ifs.gcount();
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
    }
    return true;
#else
    int flags = O_RDONLY | O_CLOEXEC;
#ifdef O_NOFOLLOW
    if (reject_symlinks) flags |= O_NOFOLLOW;
#endif
    int fd = ::open(path.c_str(), flags);
    if (fd < 0) return false;

    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }

    char buf[4096];
    size_t total = 0;
    while (total < kMaxConfigFileBytes) {
        size_t chunk = std::min(sizeof(buf), kMaxConfigFileBytes - total);
        ssize_t n = ::read(fd, buf, chunk);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (n == 0) break;
        out.append(buf, static_cast<size_t>(n));
        total += static_cast<size_t>(n);
    }
    ::close(fd);
    return true;
#endif
}

std::string unquote_toml_str(std::string s) {
    s = trim_ascii(s);
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                          (s.front() == '\'' && s.back() == '\''))) {
        char q = s.front();
        std::string inner = s.substr(1, s.size() - 2);
        if (q == '"') {
            std::string out;
            out.reserve(inner.size());
            for (size_t i = 0; i < inner.size(); ++i) {
                if (inner[i] == '\\' && i + 1 < inner.size()) {
                    char n = inner[++i];
                    if (n == 'n') out.push_back('\n');
                    else if (n == 't') out.push_back('\t');
                    else if (n == 'r') out.push_back('\r');
                    else out.push_back(n);
                } else {
                    out.push_back(inner[i]);
                }
            }
            return out;
        }
        return inner;
    }
    return s;
}

std::string strip_toml_comment(std::string_view line) {
    bool in_double = false;
    bool in_single = false;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (in_double) {
            if (c == '\\' && i + 1 < line.size()) ++i;
            else if (c == '"') in_double = false;
        } else if (in_single) {
            if (c == '\'') in_single = false;
        } else {
            if (c == '"') in_double = true;
            else if (c == '\'') in_single = true;
            else if (c == '#') return std::string(line.substr(0, i));
        }
    }
    return std::string(line);
}

std::vector<std::string> split_toml_list(std::string_view inner) {
    std::vector<std::string> items;
    std::string cur;
    bool in_double = false;
    bool in_single = false;
    int brace_depth = 0;
    int bracket_depth = 0;
    for (size_t i = 0; i < inner.size(); ++i) {
        char c = inner[i];
        if (in_double) {
            cur.push_back(c);
            if (c == '\\' && i + 1 < inner.size()) cur.push_back(inner[++i]);
            else if (c == '"') in_double = false;
            continue;
        }
        if (in_single) {
            cur.push_back(c);
            if (c == '\'') in_single = false;
            continue;
        }
        if (c == '"') {
            in_double = true;
            cur.push_back(c);
        } else if (c == '\'') {
            in_single = true;
            cur.push_back(c);
        } else if (c == '{') {
            ++brace_depth;
            cur.push_back(c);
        } else if (c == '}') {
            if (brace_depth > 0) --brace_depth;
            cur.push_back(c);
        } else if (c == '[') {
            ++bracket_depth;
            cur.push_back(c);
        } else if (c == ']') {
            if (bracket_depth > 0) --bracket_depth;
            cur.push_back(c);
        } else if (c == ',' && brace_depth == 0 && bracket_depth == 0) {
            std::string trimmed = trim_ascii(cur);
            if (!trimmed.empty()) items.push_back(std::move(trimmed));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    std::string trimmed = trim_ascii(cur);
    if (!trimmed.empty()) items.push_back(std::move(trimmed));
    return items;
}

std::vector<std::string> parse_toml_array(std::string_view val) {
    std::string s = trim_ascii(val);
    if (s.size() >= 2 && s.front() == '[' && s.back() == ']') {
        s = s.substr(1, s.size() - 2);
    }
    std::vector<std::string> out;
    for (const auto& item : split_toml_list(s)) {
        out.push_back(unquote_toml_str(item));
    }
    return out;
}

std::map<std::string, std::string> parse_toml_inline_env(std::string_view val) {
    std::map<std::string, std::string> out;
    std::string s = trim_ascii(val);
    if (s.size() >= 2 && s.front() == '{' && s.back() == '}') {
        s = s.substr(1, s.size() - 2);
    }
    for (const auto& entry : split_toml_list(s)) {
        size_t eq = entry.find('=');
        if (eq == std::string::npos) continue;
        std::string k = unquote_toml_str(entry.substr(0, eq));
        std::string v = unquote_toml_str(entry.substr(eq + 1));
        if (!k.empty()) out[k] = v;
    }
    return out;
}

std::vector<std::string> parse_toml_section(std::string_view header) {
    std::vector<std::string> parts;
    std::string cur;
    bool in_double = false;
    bool in_single = false;
    for (size_t i = 0; i < header.size(); ++i) {
        char c = header[i];
        if (in_double) {
            if (c == '\\' && i + 1 < header.size()) cur.push_back(header[++i]);
            else if (c == '"') in_double = false;
            else cur.push_back(c);
        } else if (in_single) {
            if (c == '\'') in_single = false;
            else cur.push_back(c);
        } else {
            if (c == '"') in_double = true;
            else if (c == '\'') in_single = true;
            else if (c == '.') {
                std::string t = trim_ascii(cur);
                if (!t.empty()) parts.push_back(std::move(t));
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
    }
    std::string t = trim_ascii(cur);
    if (!t.empty()) parts.push_back(std::move(t));
    return parts;
}

Json default_empty_schema() {
    Json s = Json::object();
    s["type"] = "object";
    s["properties"] = Json::object();
    return s;
}

} // namespace

// ============================================================================
// McpStdioClient
// ============================================================================

bool McpStdioClient::is_running() const {
    if (stop_requested_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lk(rpc_mu_);
    return child_pid_.load(std::memory_order_acquire) > 0 && to_child_ >= 0 && from_child_ >= 0;
}

bool McpStdioClient::is_initialized() const {
    if (stop_requested_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lk(rpc_mu_);
    return initialized_ && child_pid_.load(std::memory_order_acquire) > 0;
}

pid_t McpStdioClient::child_pid() const {
    return child_pid_.load(std::memory_order_acquire);
}

std::string McpStdioClient::server_name() const {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    return server_name_;
}

void McpStdioClient::set_server_name(std::string name) {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    server_name_ = std::move(name);
}

bool McpStdioClient::extract_next_frame_unlocked(std::string& frame_out) {
    static constexpr std::string_view kClPrefix = "content-length:";
    static constexpr std::string_view kCtPrefix = "content-type:";

    auto matches_prefix_ci = [&](std::string_view prefix, bool& partial_out) -> bool {
        partial_out = false;
        const size_t check_len = std::min(read_buf_.size(), prefix.size());
        for (size_t i = 0; i < check_len; ++i) {
            if (std::tolower(static_cast<unsigned char>(read_buf_[i])) != prefix[i]) {
                return false;
            }
        }
        if (read_buf_.size() < prefix.size()) {
            if (read_buf_.find('\n') == std::string::npos) {
                partial_out = true;
                return false;
            }
            return false;
        }
        return true;
    };

    while (!read_buf_.empty()) {
        // Skip leading CR/LF blank lines.
        size_t lead = 0;
        while (lead < read_buf_.size() && (read_buf_[lead] == '\r' || read_buf_[lead] == '\n')) {
            ++lead;
        }
        if (lead > 0) read_buf_.erase(0, lead);
        if (read_buf_.empty()) return false;

        // Check for LSP-style Content-Length / Content-Type header framing (case-insensitive).
        bool partial_cl = false;
        bool partial_ct = false;
        const bool is_lsp_hdr = matches_prefix_ci(kClPrefix, partial_cl) ||
                                matches_prefix_ci(kCtPrefix, partial_ct);
        if (!is_lsp_hdr && (partial_cl || partial_ct)) {
            return false; // Wait for more bytes to decide header vs NDJSON.
        }

        if (is_lsp_hdr) {
            size_t hdr_end = read_buf_.find("\r\n\r\n");
            size_t sep_len = 4;
            size_t lf_end  = read_buf_.find("\n\n");
            if (lf_end != std::string::npos && (hdr_end == std::string::npos || lf_end < hdr_end)) {
                hdr_end = lf_end;
                sep_len = 2;
            }
            if (hdr_end == std::string::npos) {
                if (read_buf_.size() > kMaxHeaderBlockBytes) {
                    read_buf_.clear();
                }
                return false;
            }

            std::string hdr_block = read_buf_.substr(0, hdr_end);
            std::istringstream hss(hdr_block);
            std::string hline;
            std::string len_str;
            while (std::getline(hss, hline)) {
                if (!hline.empty() && hline.back() == '\r') hline.pop_back();
                if (hline.size() >= kClPrefix.size() &&
                    to_lower_ascii(std::string_view(hline).substr(0, kClPrefix.size())) == kClPrefix) {
                    len_str = trim_ascii(std::string_view(hline).substr(kClPrefix.size()));
                    break;
                }
            }

            size_t content_len = 0;
            bool valid_len = !len_str.empty();
            for (char c : len_str) {
                if (!std::isdigit(static_cast<unsigned char>(c))) {
                    valid_len = false;
                    break;
                }
                if (content_len > kMaxRpcFrameBytes) {
                    valid_len = false;
                    break;
                }
                content_len = content_len * 10 + static_cast<size_t>(c - '0');
            }
            if (!valid_len || content_len > kMaxRpcFrameBytes) {
                read_buf_.erase(0, hdr_end + sep_len);
                continue;
            }

            const size_t total_needed = hdr_end + sep_len + content_len;
            if (read_buf_.size() < total_needed) {
                return false; // Wait for remaining body bytes.
            }
            frame_out = read_buf_.substr(hdr_end + sep_len, content_len);
            read_buf_.erase(0, total_needed);
            return true;
        }

        // Standard MCP newline-delimited JSON.
        size_t nl = read_buf_.find('\n');
        if (nl == std::string::npos) return false;
        frame_out = read_buf_.substr(0, nl);
        read_buf_.erase(0, nl + 1);
        if (!frame_out.empty() && frame_out.back() == '\r') frame_out.pop_back();
        if (!frame_out.empty()) return true;
    }
    return false;
}

bool McpStdioClient::write_and_read_rpc_unlocked(const std::string& payload,
                                                 int expected_id,
                                                 int64_t deadline_ms,
                                                 Json* out_resp,
                                                 std::string& err_out) {
    if (to_child_ < 0 || from_child_ < 0 || child_pid_.load(std::memory_order_acquire) <= 0) {
        err_out = "MCP process is not running";
        return false;
    }

    auto fail_and_teardown = [&](std::string reason) -> bool {
        err_out = std::move(reason);
        stop_unlocked();
        return false;
    };

    auto try_extract_matching_response = [&]() -> bool {
        if (expected_id < 0 || out_resp == nullptr) return false;
        std::string frame;
        while (extract_next_frame_unlocked(frame)) {
            Json parsed;
            if (Json::try_parse(frame, parsed) && parsed.is_object()) {
                if (parsed.has("id") && parsed.get("id").is_number() &&
                    static_cast<int>(parsed.get("id").as_int(-1)) == expected_id) {
                    *out_resp = std::move(parsed);
                    return true;
                }
            }
        }
        return false;
    };

    size_t written = 0;
    char tmp[4096];

    for (;;) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            return fail_and_teardown("MCP client stopped");
        }
        if (StreamCancelScope::is_cancelled()) {
            return fail_and_teardown("MCP RPC cancelled");
        }

        if (written >= payload.size()) {
            if (expected_id < 0 || out_resp == nullptr) {
                return true;
            }
            if (try_extract_matching_response()) {
                return true;
            }
        }

        const int64_t rem = deadline_ms - detail::hook_steady_ms();
        if (rem <= 0) {
            return fail_and_teardown(written < payload.size()
                                         ? "MCP write timed out"
                                         : "MCP response timed out");
        }
#ifdef _WIN32
        (void)tmp;
        return fail_and_teardown("MCP stdio transport is not enabled on Windows");
#else
        struct pollfd pfds[2] {};
        nfds_t nfds = 0;
        int in_idx  = -1;
        int out_idx = -1;

        // Always monitor from_child_ (POLLIN) while writing to prevent bidirectional pipe deadlock.
        if (from_child_ >= 0) {
            in_idx = static_cast<int>(nfds);
            pfds[nfds].fd = from_child_;
            pfds[nfds].events = POLLIN;
            ++nfds;
        }
        if (written < payload.size() && to_child_ >= 0) {
            out_idx = static_cast<int>(nfds);
            pfds[nfds].fd = to_child_;
            pfds[nfds].events = POLLOUT;
            ++nfds;
        }

        const int wait_ms = static_cast<int>(std::min<int64_t>(rem, 25));
        int prc = ::poll(pfds, nfds, wait_ms);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return fail_and_teardown(std::string("MCP poll failed: ") + std::strerror(errno));
        }
        if (prc == 0) continue;

        if (out_idx >= 0) {
            const short rev = pfds[out_idx].revents;
            if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
                return fail_and_teardown("MCP write failed: broken pipe");
            }
            if (rev & POLLOUT) {
                while (written < payload.size()) {
                    ssize_t n = detail::write_pipe_nosigpipe(
                        to_child_, payload.data() + written, payload.size() - written);
                    if (n > 0) {
                        written += static_cast<size_t>(n);
                    } else if (n < 0) {
                        if (errno == EINTR) continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        return fail_and_teardown(std::string("MCP write failed: ") + std::strerror(errno));
                    } else {
                        return fail_and_teardown("MCP stdin closed");
                    }
                }
            }
        }

        if (in_idx >= 0) {
            const short rev = pfds[in_idx].revents;
            if (rev & POLLNVAL) {
                return fail_and_teardown("MCP stdout descriptor closed");
            }
            if (rev & (POLLIN | POLLHUP | POLLERR)) {
                for (;;) {
                    ssize_t n = ::read(from_child_, tmp, sizeof(tmp));
                    if (n > 0) {
                        if (read_buf_.size() + static_cast<size_t>(n) > kMaxRpcFrameBytes) {
                            read_buf_.clear();
                            return fail_and_teardown("MCP response exceeded frame size limit");
                        }
                        read_buf_.append(tmp, static_cast<size_t>(n));
                    } else if (n == 0) {
                        if (written >= payload.size() && try_extract_matching_response()) {
                            stop_unlocked();
                            return true;
                        }
                        return fail_and_teardown("MCP server closed stdout unexpectedly");
                    } else {
                        if (errno == EINTR) continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        return fail_and_teardown(std::string("MCP read failed: ") + std::strerror(errno));
                    }
                }
            }
        }
#endif
    }
}

bool McpStdioClient::rpc_call_unlocked(const std::string& method,
                                       const Json& params,
                                       Json& out_result,
                                       std::string& err_out,
                                       int timeout_ms) {
    const int id = next_id_++;
    Json req = Json::object();
    req["jsonrpc"] = "2.0";
    req["id"]      = id;
    req["method"]  = method;
    req["params"]  = params;

    const int effective_timeout = timeout_ms > 0 ? timeout_ms : 5000;
    const int64_t deadline_ms   = detail::hook_steady_ms() + effective_timeout;

    Json resp;
    if (!write_and_read_rpc_unlocked(req.dump() + "\n", id, deadline_ms, &resp, err_out)) {
        return false;
    }

    if (resp.has("error") && !resp.get("error").is_null()) {
        const Json& e = resp.get("error");
        err_out = e.is_object() ? e.get("message").as_str("MCP JSON-RPC error") : e.dump();
        return false;
    }
    out_result = resp.get("result");
    return true;
}

bool McpStdioClient::start_unlocked(const std::string& command,
                                    const std::vector<std::string>& args,
                                    const std::map<std::string, std::string>& env,
                                    const std::string& server_name,
                                    std::string* err_out) {
    stop_unlocked();
    if (err_out) err_out->clear();
#ifdef _WIN32
    (void)command; (void)args; (void)env; (void)server_name;
    if (err_out) *err_out = "MCP stdio transport is not enabled on Windows (use HTTP MCP)";
    return false;
#else
    if (command.empty()) {
        if (err_out) *err_out = "empty MCP command";
        return false;
    }

    int p_in[2]  = {-1, -1};
    int p_out[2] = {-1, -1};
    if (!create_cloexec_pipe(p_in)) {
        if (err_out) *err_out = std::string("pipe failed: ") + std::strerror(errno);
        return false;
    }
    if (!create_cloexec_pipe(p_out)) {
        ::close(p_in[0]);
        ::close(p_in[1]);
        if (err_out) *err_out = std::string("pipe failed: ") + std::strerror(errno);
        return false;
    }

    // Prepare argv and scrubbed envp BEFORE fork() for strict async-signal safety.
    std::vector<std::string> arg_storage;
    arg_storage.reserve(args.size() + 1);
    arg_storage.push_back(command);
    for (const auto& a : args) arg_storage.push_back(a);

    std::vector<char*> cargv;
    cargv.reserve(arg_storage.size() + 1);
    for (auto& s : arg_storage) cargv.push_back(s.data());
    cargv.push_back(nullptr);

    std::vector<std::string> env_storage = build_scrubbed_env(env);
    std::vector<char*> envp;
    envp.reserve(env_storage.size() + 1);
    for (auto& e : env_storage) envp.push_back(e.data());
    envp.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) {
        if (err_out) *err_out = std::string("fork failed: ") + std::strerror(errno);
        ::close(p_in[0]);
        ::close(p_in[1]);
        ::close(p_out[0]);
        ::close(p_out[1]);
        return false;
    }

    if (pid == 0) {
        (void)::setpgid(0, 0);

        if (::dup2(p_in[0], STDIN_FILENO) < 0) ::_exit(127);
        if (::dup2(p_out[1], STDOUT_FILENO) < 0) ::_exit(127);
        clear_cloexec(STDIN_FILENO);
        clear_cloexec(STDOUT_FILENO);

        if (p_in[0] > 2)  ::close(p_in[0]);
        if (p_in[1] > 2)  ::close(p_in[1]);
        if (p_out[0] > 2) ::close(p_out[0]);
        if (p_out[1] > 2) ::close(p_out[1]);

        int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            (void)::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }

        environ = envp.data();
        ::execvp(cargv[0], cargv.data());
        ::_exit(127);
    }

    (void)::setpgid(pid, pid);
    ::close(p_in[0]);
    ::close(p_out[1]);
    set_nonblock(p_in[1]);
    set_nonblock(p_out[0]);

    stop_requested_.store(false, std::memory_order_release);
    child_pid_.store(pid, std::memory_order_release);
    to_child_    = p_in[1];
    from_child_  = p_out[0];
    next_id_     = 1;
    read_buf_.clear();
    server_name_ = server_name;
    initialized_ = false;
    tools_.clear();
    return true;
#endif
}

void McpStdioClient::stop_unlocked() {
#ifdef _WIN32
    to_child_   = -1;
    from_child_ = -1;
    child_pid_.store(-1, std::memory_order_release);
    initialized_ = false;
    read_buf_.clear();
    return;
#else
    // 1. Close stdin/stdout pipes first so well-behaved stdio servers see EOF and exit cleanly.
    if (to_child_ >= 0) {
        ::close(to_child_);
        to_child_ = -1;
    }
    if (from_child_ >= 0) {
        ::close(from_child_);
        from_child_ = -1;
    }

    // 2. Reap direct child AND ensure entire process group (-p) is terminated (zero zombies & zero orphan grandchildren).
    const pid_t p = child_pid_.load(std::memory_order_acquire);
    if (p > 0) {
        int status = 0;
        bool reaped = false;
        auto check_reaped = [&]() -> bool {
            if (reaped) return true;
            pid_t r = ::waitpid(p, &status, WNOHANG);
            if (r == p || (r < 0 && errno == ECHILD)) {
                reaped = true;
            }
            return reaped;
        };
        auto pgrp_alive = [&]() -> bool {
            if (::kill(-p, 0) == 0) return true;
            return errno == EPERM;
        };

        // Brief EOF grace (up to 40ms) for clean exit.
        for (int i = 0; i < 8; ++i) {
            if (check_reaped() && !pgrp_alive()) break;
            ::usleep(5000);
        }

        // Escalate to SIGTERM for entire process group if direct child OR any grandchild survives.
        if (!check_reaped() || pgrp_alive()) {
            (void)::kill(-p, SIGTERM);
            if (!reaped) (void)::kill(p, SIGTERM);
            for (int i = 0; i < 15; ++i) { // up to 150ms SIGTERM grace
                if (check_reaped() && !pgrp_alive()) break;
                ::usleep(10000);
            }
        }

        // Escalate to SIGKILL for entire process group if direct child OR any grandchild ignored SIGTERM.
        if (!check_reaped() || pgrp_alive()) {
            (void)::kill(-p, SIGKILL);
            if (!reaped) (void)::kill(p, SIGKILL);
            if (!reaped) {
                while (::waitpid(p, &status, 0) < 0 && errno == EINTR) {}
                reaped = true;
            }
            for (int i = 0; i < 20 && pgrp_alive(); ++i) {
                ::usleep(5000);
            }
        }

        child_pid_.store(-1, std::memory_order_release);
    }

    initialized_ = false;
    read_buf_.clear();
#endif
}

bool McpStdioClient::start(const McpServerSpec& spec, std::string* err) {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    return start_unlocked(spec.command, spec.args, spec.env, spec.name, err);
}

bool McpStdioClient::start(const std::string& command,
                           const std::vector<std::string>& args,
                           const std::map<std::string, std::string>& env,
                           std::string* err) {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    return start_unlocked(command, args, env, server_name_, err);
}

bool McpStdioClient::start(const std::string& command,
                           const std::vector<std::string>& args,
                           std::string& err_out) {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    return start_unlocked(command, args, {}, server_name_, &err_out);
}

bool McpStdioClient::start_shell(const std::string& shell_command, std::string& err_out) {
    return start("/bin/sh", {"-c", shell_command}, err_out);
}

void McpStdioClient::stop() {
    stop_requested_.store(true, std::memory_order_release);
#ifdef _WIN32
    std::lock_guard<std::mutex> lk(rpc_mu_);
    stop_unlocked();
#else
    std::unique_lock<std::mutex> lk(rpc_mu_, std::try_to_lock);
    if (!lk.owns_lock()) {
        // Another thread holds rpc_mu_ inside an active RPC. Signal the process group
        // immediately so any wedged child unblocks and the RPC unwinds without deadlock.
        const pid_t p = child_pid_.load(std::memory_order_acquire);
        if (p > 0) {
            (void)::kill(-p, SIGTERM);
            (void)::kill(p, SIGTERM);
        }
        for (int i = 0; i < 20 && !lk.owns_lock(); ++i) {
            ::usleep(5000); // up to 100ms for active RPC to unwind
            if (lk.try_lock()) break;
        }
        if (!lk.owns_lock()) {
            const pid_t p2 = child_pid_.load(std::memory_order_acquire);
            if (p2 > 0) {
                (void)::kill(-p2, SIGKILL);
                (void)::kill(p2, SIGKILL);
            }
            lk.lock();
        }
    }
    stop_unlocked();
#endif
}

bool McpStdioClient::initialize(int timeout_ms, std::string* err) {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    std::string local_err;
    Json params = Json::object();
    params["protocolVersion"] = "2024-11-05";
    params["capabilities"]    = Json::object();
    Json info = Json::object();
    info["name"]    = "mako";
    info["version"] = "4.2.0";
    params["clientInfo"] = std::move(info);

    const int effective_timeout = timeout_ms > 0 ? timeout_ms : 5000;
    const int64_t deadline_ms   = detail::hook_steady_ms() + effective_timeout;

    Json result;
    if (!rpc_call_unlocked("initialize", params, result, local_err, effective_timeout)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    Json notif = Json::object();
    notif["jsonrpc"] = "2.0";
    notif["method"]  = "notifications/initialized";
    std::string notif_err;
    const int64_t notif_deadline = std::max<int64_t>(deadline_ms, detail::hook_steady_ms() + 250);
    if (!write_and_read_rpc_unlocked(notif.dump() + "\n", -1, notif_deadline, nullptr, notif_err)) {
        if (err) *err = std::move(notif_err);
        return false;
    }

    initialized_ = true;
    return true;
}

bool McpStdioClient::initialize(std::string& err_out, int timeout_ms) {
    err_out.clear();
    return initialize(timeout_ms, &err_out);
}

bool McpStdioClient::fetch_tools_unlocked(int timeout_ms, std::string& err_out) {
    Json result;
    if (!rpc_call_unlocked("tools/list", Json::object(), result, err_out, timeout_ms)) {
        return false;
    }

    tools_.clear();
    if (result.is_object() && result.has("tools") && result.get("tools").is_array()) {
        for (const auto& jt : result.get("tools").as_arr()) {
            if (!jt.is_object()) continue;
            std::string name = jt.get("name").as_str();
            if (name.empty()) continue;

            std::string raw_desc = jt.get("description").as_str();
            std::string brief    = collapse_one_line(raw_desc);
            Json schema          = (jt.has("inputSchema") && jt.get("inputSchema").is_object())
                                       ? jt.get("inputSchema")
                                       : default_empty_schema();

            Json fn = Json::object();
            fn["name"]        = name;
            fn["description"] = raw_desc;
            fn["parameters"]  = schema;

            Json full_tool = Json::object();
            full_tool["type"]     = "function";
            full_tool["function"] = std::move(fn);

            CachedTool ct;
            ct.name             = name;
            ct.description      = std::move(raw_desc);
            ct.one_line_summary = std::move(brief);
            ct.input_schema     = std::move(schema);
            ct.full_schema_json = full_tool.dump();
            ct.schema_loaded    = false;
            tools_[name]        = std::move(ct);
        }
    }
    return true;
}

bool McpStdioClient::list_tools(std::vector<McpToolInfo>& out, int timeout_ms, std::string* err) {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    out.clear();
    std::string local_err;
    if (!fetch_tools_unlocked(timeout_ms, local_err)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    out.reserve(tools_.size());
    for (const auto& [name, ct] : tools_) {
        McpToolInfo info;
        info.server         = server_name_;
        info.name           = name;
        info.qualified_name = server_name_.empty()
                                  ? name
                                  : McpRuntimeManager::make_qualified_name(server_name_, name);
        info.description    = ct.description;
        info.input_schema   = ct.input_schema;
        out.push_back(std::move(info));
    }
    return true;
}

bool McpStdioClient::list_tools(std::vector<McpToolSummary>& out_summaries,
                                std::string& err_out,
                                int timeout_ms) {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    out_summaries.clear();
    err_out.clear();
    if (!fetch_tools_unlocked(timeout_ms, err_out)) {
        return false;
    }

    out_summaries.reserve(tools_.size());
    for (const auto& [name, ct] : tools_) {
        McpToolSummary s;
        s.name             = name;
        s.one_line_summary = ct.one_line_summary;
        s.schema_loaded    = ct.schema_loaded;
        if (ct.schema_loaded) s.full_schema_json = ct.full_schema_json;
        out_summaries.push_back(std::move(s));
    }
    return true;
}

std::vector<std::pair<std::string, std::string>> McpStdioClient::compact_tool_summaries() const {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(tools_.size());
    for (const auto& [name, ct] : tools_) {
        out.emplace_back(name, ct.one_line_summary);
    }
    return out;
}

bool McpStdioClient::is_schema_loaded(const std::string& name) const {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    auto it = tools_.find(name);
    return it != tools_.end() && it->second.schema_loaded;
}

bool McpStdioClient::get_tool_schema(const std::string& name, std::string& schema_json_out) {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    auto it = tools_.find(name);
    if (it == tools_.end()) return false;
    it->second.schema_loaded = true;
    schema_json_out = it->second.full_schema_json;
    return true;
}

bool McpStdioClient::has_tool(const std::string& name) const {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    return tools_.find(name) != tools_.end();
}

bool McpStdioClient::call_tool(const std::string& tool_name,
                               const Json& arguments,
                               std::string& output_out,
                               bool& is_error_out,
                               int timeout_ms,
                               std::string* err) {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    output_out.clear();
    is_error_out = false;

    auto it = tools_.find(tool_name);
    if (it != tools_.end()) {
        it->second.schema_loaded = true;
    }

    Json params = Json::object();
    params["name"]      = tool_name;
    params["arguments"] = arguments.is_object() ? arguments : Json::object();

    Json res;
    std::string local_err;
    if (!rpc_call_unlocked("tools/call", params, res, local_err, timeout_ms)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    if (res.is_object()) {
        is_error_out = res.get("isError").as_bool(false);
        if (res.has("content") && res.get("content").is_array()) {
            for (const auto& item : res.get("content").as_arr()) {
                if (item.is_object() && item.get("text").is_string()) {
                    if (!output_out.empty()) output_out.push_back('\n');
                    output_out += item.get("text").as_str();
                }
            }
            if (output_out.empty()) output_out = res.dump();
        } else {
            output_out = res.dump();
        }
    } else {
        output_out = res.dump();
    }
    return true;
}

bool McpStdioClient::call_tool(const std::string& name,
                               const Json& arguments,
                               std::string& result_out,
                               bool& is_error_out,
                               std::string& err_out,
                               int timeout_ms) {
    err_out.clear();
    return call_tool(name, arguments, result_out, is_error_out, timeout_ms, &err_out);
}

// ============================================================================
// McpRuntimeManager
// ============================================================================

std::string McpRuntimeManager::make_qualified_name(const std::string& server,
                                                   const std::string& tool) {
    return "mcp__" + server + "__" + tool;
}

bool McpRuntimeManager::parse_qualified_name(const std::string& qualified_name,
                                             std::string& server_out,
                                             std::string& tool_out) {
    server_out.clear();
    tool_out.clear();
    static constexpr std::string_view kPrefix = "mcp__";
    if (qualified_name.size() <= kPrefix.size() + 2 ||
        qualified_name.compare(0, kPrefix.size(), kPrefix) != 0) {
        return false;
    }
    const size_t sep = qualified_name.find("__", kPrefix.size());
    if (sep == std::string::npos || sep == kPrefix.size() || sep + 2 >= qualified_name.size()) {
        return false;
    }
    server_out = qualified_name.substr(kPrefix.size(), sep - kPrefix.size());
    tool_out   = qualified_name.substr(sep + 2);
    return !server_out.empty() && !tool_out.empty();
}

bool McpRuntimeManager::register_server_if_absent(const McpServerSpec& spec) {
    if (spec.name.empty() || (spec.command.empty() && spec.url.empty())) return false;
    if (spec.name.find("__") != std::string::npos) return false;
    std::lock_guard<std::mutex> lk(mu_);
    if (servers_.find(spec.name) != servers_.end()) return false;
    servers_[spec.name] = spec;
    return true;
}

namespace {

std::string expand_env_vars_in_header(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    size_t i = 0;
    while (i < raw.size()) {
        if (i + 2 < raw.size() && raw[i] == '$' && raw[i + 1] == '{') {
            size_t close = raw.find('}', i + 2);
            if (close != std::string::npos) {
                std::string vname = raw.substr(i + 2, close - (i + 2));
                const char* val = vname.empty() ? nullptr : std::getenv(vname.c_str());
                if (val) out += val;
                i = close + 1;
                continue;
            }
        }
        out.push_back(raw[i++]);
    }
    return out;
}

bool extract_jsonrpc_from_http_body(const std::string& body, Json& out_doc) {
    if (body.empty()) return false;
    if (Json::try_parse(body, out_doc) && out_doc.is_object()) {
        return true;
    }
    // Streamable HTTP SSE format: scan `data: {...}` lines for the JSON-RPC response object
    std::istringstream iss(body);
    std::string line;
    Json last_obj;
    bool found = false;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("data:", 0) == 0) {
            std::string payload = trim_ascii(line.substr(5));
            if (payload.empty() || payload == "[DONE]") continue;
            Json parsed;
            if (Json::try_parse(payload, parsed) && parsed.is_object()) {
                last_obj = std::move(parsed);
                found = true;
                if (last_obj.has("result") || last_obj.has("error")) {
                    out_doc = std::move(last_obj);
                    return true;
                }
            }
        }
    }
    if (found) {
        out_doc = std::move(last_obj);
        return true;
    }
    return false;
}

} // namespace

class McpHttpClient {
    mutable std::mutex                  mu_;
    std::string                         server_name_;
    std::string                         url_;
    std::map<std::string, std::string>  headers_;
    std::atomic<int>                    next_id_{1};
    bool                                initialized_ = false;

    bool rpc_post(const std::string& method,
                  const Json& params,
                  Json& out_result,
                  std::string& err_out,
                  int timeout_ms) {
        err_out.clear();
        const int req_id = next_id_.fetch_add(1);
        Json req = Json::object();
        req["jsonrpc"] = "2.0";
        req["id"]      = req_id;
        req["method"]  = method;
        req["params"]  = params;
        const std::string body = req.dump();

        std::vector<std::pair<std::string, std::string>> hdrs;
        hdrs.emplace_back("Accept", "application/json, text/event-stream");
        for (const auto& [hk, hv] : headers_) {
            if (hk.empty()) continue;
            std::string expanded = expand_env_vars_in_header(hv);
            hdrs.emplace_back(hk, std::move(expanded));
        }

        HttpResponse resp;
        const bool is_https = (url_.rfind("https://", 0) == 0);
        if (is_https) {
            if (!TlsHttpPool::instance().available()) {
                err_out = "TLS pool unavailable for HTTPS MCP server: " + server_name_;
                return false;
            }
            if (!TlsHttpPool::instance().post_json(url_, hdrs, body, resp, timeout_ms)) {
                err_out = resp.error.empty() ? ("HTTPS MCP request failed: " + server_name_) : resp.error;
                return false;
            }
        } else if (url_.rfind("http://", 0) == 0) {
            std::string auth_key;
            for (const auto& [hk, hv] : hdrs) {
                if (to_lower_ascii(hk) == "authorization" && hv.rfind("Bearer ", 0) == 0) {
                    auth_key = hv.substr(7);
                }
            }
            resp = http_post_json(url_, body, timeout_ms, auth_key);
            if (!resp.error.empty()) {
                err_out = resp.error;
                return false;
            }
        } else {
            err_out = "unsupported MCP URL scheme: " + url_;
            return false;
        }

        if (resp.status_code < 200 || resp.status_code >= 300) {
            err_out = "MCP HTTP " + std::to_string(resp.status_code) + " from " + server_name_;
            return false;
        }

        Json doc;
        if (!extract_jsonrpc_from_http_body(resp.body, doc)) {
            err_out = "invalid JSON-RPC HTTP response from MCP server: " + server_name_;
            return false;
        }
        if (doc.has("error") && doc.get("error").is_object()) {
            err_out = doc.get("error").get("message").as_str("MCP RPC error");
            return false;
        }
        if (doc.has("result")) {
            out_result = doc.get("result");
        } else {
            out_result = Json::object();
        }
        return true;
    }

public:
    explicit McpHttpClient(const McpServerSpec& spec)
        : server_name_(spec.name), url_(spec.url), headers_(spec.headers) {}

    bool is_initialized() const {
        std::lock_guard<std::mutex> lk(mu_);
        return initialized_;
    }

    bool initialize(int timeout_ms, std::string* err) {
        std::lock_guard<std::mutex> lk(mu_);
        Json params = Json::object();
        params["protocolVersion"] = "2024-11-05";
        params["capabilities"]    = Json::object();
        Json ci = Json::object();
        ci["name"]    = "mako";
        ci["version"] = "4.4.0";
        params["clientInfo"] = std::move(ci);

        Json res;
        std::string lerr;
        if (!rpc_post("initialize", params, res, lerr, timeout_ms)) {
            if (err) *err = std::move(lerr);
            return false;
        }
        initialized_ = true;
        return true;
    }

    bool list_tools(std::vector<McpToolInfo>& out, int timeout_ms, std::string* err) {
        std::lock_guard<std::mutex> lk(mu_);
        out.clear();
        Json res;
        std::string lerr;
        if (!rpc_post("tools/list", Json::object(), res, lerr, timeout_ms)) {
            if (err) *err = std::move(lerr);
            return false;
        }
        if (res.is_object() && res.has("tools") && res.get("tools").is_array()) {
            for (const auto& t : res.get("tools").as_arr()) {
                if (!t.is_object()) continue;
                std::string tname = t.get("name").as_str();
                if (tname.empty()) continue;
                McpToolInfo info;
                info.server         = server_name_;
                info.name           = tname;
                info.qualified_name = McpRuntimeManager::make_qualified_name(server_name_, tname);
                info.description    = collapse_one_line(t.get("description").as_str(), 200);
                if (t.has("inputSchema") && t.get("inputSchema").is_object()) {
                    info.input_schema = t.get("inputSchema");
                } else {
                    Json s = Json::object();
                    s["type"] = "object";
                    s["properties"] = Json::object();
                    info.input_schema = std::move(s);
                }
                out.push_back(std::move(info));
            }
        }
        return true;
    }

    bool call_tool(const std::string& tool_name,
                   const Json& arguments,
                   std::string& out,
                   bool& is_err,
                   int timeout_ms,
                   std::string* err) {
        std::lock_guard<std::mutex> lk(mu_);
        out.clear();
        is_err = false;
        Json params = Json::object();
        params["name"]      = tool_name;
        params["arguments"] = arguments.is_object() ? arguments : Json::object();

        Json res;
        std::string lerr;
        if (!rpc_post("tools/call", params, res, lerr, timeout_ms)) {
            if (err) *err = std::move(lerr);
            return false;
        }
        if (res.is_object()) {
            is_err = res.get("isError").as_bool(false);
            if (res.has("content") && res.get("content").is_array()) {
                for (const auto& blk : res.get("content").as_arr()) {
                    if (!blk.is_object()) continue;
                    std::string txt = blk.get("text").as_str();
                    if (!txt.empty()) {
                        if (!out.empty()) out += "\n";
                        out += txt;
                    }
                }
            }
            if (out.empty()) {
                out = res.dump();
            }
        }
        return true;
    }
};

size_t McpRuntimeManager::import_json_config_file(const std::string& file_path,
                                                  bool trusted,
                                                  bool reject_symlinks) {
    std::string raw;
    if (!read_config_file_bounded(file_path, reject_symlinks, raw)) return 0;

    Json doc;
    if (!Json::try_parse(raw, doc) || !doc.is_object()) return 0;

    const std::string fname = std::filesystem::path(file_path).filename().string();
    const bool allow_flat_root = (fname == ".mcp.json" || fname == "mcp.json");
    const std::string plugin_root = std::filesystem::path(file_path).parent_path().string();
    auto expand_vars = [&](std::string s) {
        static constexpr const char* kVar = "${CLAUDE_PLUGIN_ROOT}";
        size_t pos = 0;
        while ((pos = s.find(kVar, pos)) != std::string::npos) {
            s.replace(pos, std::strlen(kVar), plugin_root);
            pos += plugin_root.size();
        }
        // Expand standard Frontier connector placeholders: ${ENV_VAR} and ${env:ENV_VAR}
        size_t scan = 0;
        while ((scan = s.find("${", scan)) != std::string::npos) {
            const size_t end = s.find('}', scan + 2);
            if (end == std::string::npos) break;
            std::string key = s.substr(scan + 2, end - (scan + 2));
            if (key.rfind("env:", 0) == 0) key = key.substr(4);
            bool valid_key = !key.empty();
            for (char c : key) {
                if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) {
                    valid_key = false;
                    break;
                }
            }
            if (valid_key) {
                if (const char* env_val = std::getenv(key.c_str()); env_val != nullptr) {
                    s.replace(scan, (end + 1) - scan, env_val);
                    scan += std::strlen(env_val);
                    continue;
                }
            }
            scan = end + 1;
        }
        return s;
    };

    const Json* servers_obj = nullptr;
    if (doc.has("mcpServers") && doc.get("mcpServers").is_object()) {
        servers_obj = &doc.get("mcpServers");
    } else if (doc.has("mcp_servers") && doc.get("mcp_servers").is_object()) {
        servers_obj = &doc.get("mcp_servers");
    } else if (doc.has("servers") && doc.get("servers").is_object()) {
        servers_obj = &doc.get("servers");
    } else if (doc.has("connectors") && doc.get("connectors").is_object()) {
        servers_obj = &doc.get("connectors");
    } else if (allow_flat_root) {
        // Flat Claude plugin .mcp.json format: { "terraform": { "command": ... }, "github": { "url": ... } }
        bool looks_like_flat = false;
        for (const auto& [k, v] : doc.as_obj()) {
            (void)k;
            if (v.is_object() && (v.has("command") || v.has("url") || v.has("serverUrl") ||
                                  v.has("httpUrl") || v.has("sseUrl") || v.has("endpoint"))) {
                looks_like_flat = true;
                break;
            }
        }
        if (looks_like_flat) servers_obj = &doc;
    }
    if (!servers_obj) return 0;

    size_t added = 0;
    for (const auto& [name, entry] : servers_obj->as_obj()) {
        if (!entry.is_object()) continue;
        if (entry.has("enabled") && !entry.get("enabled").as_bool(true)) continue;
        if (entry.has("disabled") && entry.get("disabled").as_bool(false)) continue;

        std::string transport = entry.has("transport")
                                    ? to_lower_ascii(entry.get("transport").as_str(""))
                                    : (entry.has("type") ? to_lower_ascii(entry.get("type").as_str(""))
                                                         : "");
        std::string cmd = expand_vars(entry.get("command").as_str());
        std::string url = expand_vars(entry.get("url").as_str());
        if (url.empty()) url = expand_vars(entry.get("serverUrl").as_str());
        if (url.empty()) url = expand_vars(entry.get("httpUrl").as_str());
        if (url.empty()) url = expand_vars(entry.get("sseUrl").as_str());
        if (url.empty()) url = expand_vars(entry.get("endpoint").as_str());
        if (url.empty()) url = expand_vars(entry.get("baseUrl").as_str());

        if (cmd.empty() && url.empty()) continue;

        McpServerSpec spec;
        spec.name    = name;
        spec.source  = file_path;
        spec.trusted = trusted;

        if (!cmd.empty() && (transport.empty() || transport == "stdio")) {
            spec.command = std::move(cmd);
            if (entry.has("args") && entry.get("args").is_array()) {
                for (const auto& a : entry.get("args").as_arr()) {
                    if (a.is_string()) spec.args.push_back(expand_vars(a.as_str()));
                }
            }
            if (entry.has("env") && entry.get("env").is_object()) {
                for (const auto& [ek, ev] : entry.get("env").as_obj()) {
                    if (ev.is_string()) spec.env[ek] = expand_vars(ev.as_str());
                }
            }
        } else if (!url.empty() &&
                   (url.rfind("https://", 0) == 0 || url.rfind("http://127.0.0.1", 0) == 0 ||
                    url.rfind("http://localhost", 0) == 0) &&
                   (transport.empty() || transport == "http" || transport == "streamable-http" ||
                    transport == "streamable_http" || transport == "streamablehttp" ||
                    transport == "sse" || transport == "remote" || transport == "oauth")) {
            spec.url = std::move(url);
            const char* hdr_keys[] = {"headers", "http_headers", "httpHeaders"};
            for (const char* hk_name : hdr_keys) {
                if (entry.has(hk_name) && entry.get(hk_name).is_object()) {
                    for (const auto& [hk, hv] : entry.get(hk_name).as_obj()) {
                        if (hv.is_string()) spec.headers[hk] = expand_vars(hv.as_str());
                    }
                }
            }
            std::string bearer_env = entry.get("bearer_token_env_var").as_str();
            if (bearer_env.empty()) bearer_env = entry.get("bearerTokenEnvVar").as_str();
            if (!bearer_env.empty() && spec.headers.find("Authorization") == spec.headers.end()) {
                if (const char* tok = std::getenv(bearer_env.c_str()); tok && *tok) {
                    spec.headers["Authorization"] = std::string("Bearer ") + tok;
                }
            }
        } else {
            continue;
        }

        if (register_server_if_absent(spec)) ++added;
    }
    return added;
}

size_t McpRuntimeManager::import_codex_toml_file(const std::string& file_path,
                                                 bool trusted,
                                                 bool reject_symlinks) {
    std::string raw;
    if (!read_config_file_bounded(file_path, reject_symlinks, raw)) return 0;

    struct ParsedCodexServer {
        McpServerSpec spec;
        std::string   transport = "stdio";
        bool          enabled   = true;
    };

    std::map<std::string, ParsedCodexServer> parsed;
    std::vector<std::string> order;
    auto ensure = [&](const std::string& sname) -> ParsedCodexServer& {
        auto it = parsed.find(sname);
        if (it == parsed.end()) {
            order.push_back(sname);
            ParsedCodexServer ps;
            ps.spec.name    = sname;
            ps.spec.source  = file_path;
            ps.spec.trusted = trusted;
            it = parsed.emplace(sname, std::move(ps)).first;
        }
        return it->second;
    };

    std::string cur_server;
    std::string cur_subtable;
    bool in_multiline_array = false;
    std::string multiline_buf;

    std::istringstream iss(raw);
    std::string raw_line;
    while (std::getline(iss, raw_line)) {
        std::string line = trim_ascii(strip_toml_comment(raw_line));
        if (line.empty()) continue;

        if (in_multiline_array) {
            multiline_buf += " " + line;
            if (line.find(']') != std::string::npos) {
                in_multiline_array = false;
                if (!cur_server.empty()) {
                    ensure(cur_server).spec.args = parse_toml_array(multiline_buf);
                }
                multiline_buf.clear();
            }
            continue;
        }

        // Skip [[array_of_tables]] headers.
        if (line.size() >= 4 && line.rfind("[[", 0) == 0 &&
            line.compare(line.size() - 2, 2, "]]") == 0) {
            cur_server.clear();
            cur_subtable.clear();
            continue;
        }

        // [mcp_servers.<name>] or [mcp_servers.<name>.env]
        if (line.size() >= 2 && line.front() == '[' && line.back() == ']') {
            std::string hdr = trim_ascii(line.substr(1, line.size() - 2));
            auto parts = parse_toml_section(hdr);
            if (parts.size() >= 2 && parts[0] == "mcp_servers") {
                cur_server = parts[1];
                ensure(cur_server);
                cur_subtable = (parts.size() >= 3) ? parts[2] : "";
            } else {
                cur_server.clear();
                cur_subtable.clear();
            }
            continue;
        }

        if (cur_server.empty()) continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;

        std::string key = unquote_toml_str(line.substr(0, eq));
        std::string val = trim_ascii(line.substr(eq + 1));

        ParsedCodexServer& ps = ensure(cur_server);
        if (cur_subtable == "env") {
            ps.spec.env[key] = unquote_toml_str(val);
        } else if (cur_subtable == "http_headers" || cur_subtable == "headers") {
            ps.spec.headers[key] = unquote_toml_str(val);
        } else if (cur_subtable.empty()) {
            if (key == "command") {
                ps.spec.command = unquote_toml_str(val);
            } else if (key == "transport") {
                ps.transport = to_lower_ascii(unquote_toml_str(val));
            } else if (key == "url") {
                ps.spec.url = unquote_toml_str(val);
                if (ps.transport.empty()) ps.transport = "http";
            } else if (key == "bearer_token_env_var") {
                const std::string evar = unquote_toml_str(val);
                if (!evar.empty() && ps.spec.headers.find("Authorization") == ps.spec.headers.end()) {
                    if (const char* tok = std::getenv(evar.c_str()); tok && *tok) {
                        ps.spec.headers["Authorization"] = std::string("Bearer ") + tok;
                    }
                }
            } else if (key == "enabled") {
                ps.enabled = (to_lower_ascii(val) != "false");
            } else if (key == "args") {
                if (!val.empty() && val.front() == '[' && val.find(']') == std::string::npos) {
                    in_multiline_array = true;
                    multiline_buf      = val;
                } else {
                    ps.spec.args = parse_toml_array(val);
                }
            } else if (key == "env" && !val.empty() && val.front() == '{') {
                for (const auto& [ek, ev] : parse_toml_inline_env(val)) {
                    ps.spec.env[ek] = ev;
                }
            }
        }
    }

    size_t added = 0;
    for (const auto& sname : order) {
        const auto& ps = parsed[sname];
        if (!ps.enabled) continue;
        const bool is_http = !ps.spec.url.empty() &&
                             (ps.spec.url.rfind("https://", 0) == 0 ||
                              ps.spec.url.rfind("http://127.0.0.1", 0) == 0 ||
                              ps.spec.url.rfind("http://localhost", 0) == 0);
        if (ps.spec.command.empty() && !is_http) continue;
        if (ps.spec.command.empty() && is_http) {
            // Streamable-HTTP MCP server from Codex TOML
        } else if (ps.transport != "stdio" && !ps.transport.empty()) {
            continue;
        }
        if (register_server_if_absent(ps.spec)) ++added;
    }
    return added;
}

size_t McpRuntimeManager::discover_servers(const std::string& workspace_dir,
                                           const std::string& home_dir) {
    namespace fs = std::filesystem;
    size_t total = 0;

    std::string eff_home = home_dir;
    if (eff_home.empty()) {
        if (const char* env_home = std::getenv("HOME"); env_home && *env_home) {
            eff_home = env_home;
        }
    }

    // 1. User-home configs first (trusted = true) so repo-local configs cannot shadow them.
    // Auto-imports MCP servers from MAKO, Claude Code, Codex, AGY/Gemini, Pi, Opencode, and Cline.
    if (!eff_home.empty()) {
        const fs::path hp(eff_home);
        total += import_json_config_file((hp / ".mako" / "mcp.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".claude.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".claude" / "mcp.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".claude" / "settings.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".config" / "Claude" / "claude_desktop_config.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_codex_toml_file((hp / ".codex" / "config.toml").string(),
                                        /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".gemini" / "config" / "mcp_config.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".gemini" / "antigravity" / "mcp_config.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".gemini" / "antigravity-cli" / "mcp_config.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".gemini" / "settings.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".pi" / "agent" / "mcp.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".pi" / "agent" / "settings.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".cursor" / "mcp.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".vscode" / "mcp.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".codeium" / "windsurf" / "mcp_config.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".config" / "opencode" / "opencode.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);
        total += import_json_config_file((hp / ".config" / "cline" / "mcp_settings.json").string(),
                                         /*trusted=*/true, /*reject_symlinks=*/false);

        // Auto-import MCP connectors from installed Claude Code plugins (~/.claude/plugins/installed_plugins.json)
        {
            const fs::path plug_json = hp / ".claude" / "plugins" / "installed_plugins.json";
            std::string raw_plugs;
            std::ifstream in(plug_json, std::ios::binary);
            if (in) {
                raw_plugs.resize(8u * 1024u * 1024u);
                in.read(raw_plugs.data(), static_cast<std::streamsize>(raw_plugs.size()));
                raw_plugs.resize(static_cast<size_t>(std::max<std::streamsize>(0, in.gcount())));
                Json pdoc;
                if (Json::try_parse(raw_plugs, pdoc) && pdoc.is_object()) {
                    const Json* pobj = (pdoc.has("plugins") && pdoc.get("plugins").is_object())
                                           ? &pdoc.get("plugins")
                                           : &pdoc;
                    std::set<std::string> seen_paths;
                    for (const auto& [pname, val] : pobj->as_obj()) {
                        (void)pname;
                        std::string ipath;
                        if (val.is_array() && !val.as_arr().empty() && val.as_arr()[0].is_object()) {
                            ipath = val.as_arr()[0].get("installPath").as_str();
                        } else if (val.is_object()) {
                            ipath = val.get("installPath").as_str();
                        }
                        if (ipath.empty() || !seen_paths.insert(ipath).second) continue;
                        const fs::path pmcp = fs::path(ipath) / ".mcp.json";
                        std::error_code ec;
                        if (fs::is_regular_file(pmcp, ec) && !ec) {
                            total += import_json_config_file(pmcp.string(),
                                                             /*trusted=*/true, /*reject_symlinks=*/false);
                        }
                    }
                }
            }
        }

        // Auto-import synced Claude connectors (~/.claude/plugins/synced/<org>/<plugin>/.mcp.json)
        {
            const fs::path synced_root = hp / ".claude" / "plugins" / "synced";
            std::error_code ec;
            if (fs::is_directory(synced_root, ec) && !ec) {
                for (const auto& org_ent : fs::directory_iterator(synced_root, ec)) {
                    if (ec) break;
                    if (!org_ent.is_directory(ec) || ec) continue;
                    std::error_code ec2;
                    for (const auto& plg_ent : fs::directory_iterator(org_ent.path(), ec2)) {
                        if (ec2) break;
                        if (!plg_ent.is_directory(ec2) || ec2) continue;
                        const fs::path pmcp = plg_ent.path() / ".mcp.json";
                        std::error_code ec3;
                        if (fs::is_regular_file(pmcp, ec3) && !ec3) {
                            total += import_json_config_file(pmcp.string(),
                                                             /*trusted=*/true, /*reject_symlinks=*/false);
                        }
                    }
                }
            }
        }
    }

    // 2. Repo-local configs (trusted = false by default; reject symlinks via lstat + O_NOFOLLOW).
    if (!workspace_dir.empty()) {
        const fs::path ws(workspace_dir);
        const fs::path mako_dir = ws / ".mako";
#ifdef _WIN32
        std::error_code mec;
        auto mst = fs::symlink_status(mako_dir, mec);
        if (!mec && !fs::is_symlink(mst) && fs::is_directory(mst)) {
            total += import_json_config_file((mako_dir / "mcp.json").string(),
                                             /*trusted=*/false, /*reject_symlinks=*/true);
        }
#else
        struct stat dir_st {};
        if (::lstat(mako_dir.c_str(), &dir_st) == 0 && !S_ISLNK(dir_st.st_mode) && S_ISDIR(dir_st.st_mode)) {
            total += import_json_config_file((mako_dir / "mcp.json").string(),
                                             /*trusted=*/false, /*reject_symlinks=*/true);
        }
#endif
        total += import_json_config_file((ws / ".mcp.json").string(),
                                         /*trusted=*/false, /*reject_symlinks=*/true);
        total += import_json_config_file((ws / ".vscode" / "mcp.json").string(),
                                         /*trusted=*/false, /*reject_symlinks=*/true);
        total += import_json_config_file((ws / ".cursor" / "mcp.json").string(),
                                         /*trusted=*/false, /*reject_symlinks=*/true);
    }

    return total;
}

bool McpRuntimeManager::register_server(const McpServerSpec& spec) {
    if (spec.name.empty() || (spec.command.empty() && spec.url.empty())) return false;
    if (spec.name.find("__") != std::string::npos) return false;

    std::shared_ptr<McpStdioClient> old_client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = clients_.find(spec.name);
        if (it != clients_.end()) {
            old_client = std::move(it->second);
            clients_.erase(it);
        }
        http_clients_.erase(spec.name);
        cached_tools_.erase(spec.name);
        servers_[spec.name] = spec;
    }
    if (old_client) old_client->stop();
    return true;
}

bool McpRuntimeManager::set_server_trusted(const std::string& name, bool trusted) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = servers_.find(name);
    if (it == servers_.end()) return false;
    it->second.trusted = trusted;
    return true;
}

bool McpRuntimeManager::is_server_trusted(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = servers_.find(name);
    return it != servers_.end() && it->second.trusted;
}

bool McpRuntimeManager::has_server(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mu_);
    return servers_.find(name) != servers_.end();
}

bool McpRuntimeManager::is_connected(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = clients_.find(name);
    if (it != clients_.end() && it->second && it->second->is_running() && it->second->is_initialized()) {
        return true;
    }
    auto hit = http_clients_.find(name);
    return hit != http_clients_.end() && hit->second && hit->second->is_initialized();
}

pid_t McpRuntimeManager::server_pid(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = clients_.find(name);
    return (it != clients_.end() && it->second) ? it->second->child_pid() : -1;
}

bool McpRuntimeManager::connect_server(const std::string& name, int timeout_ms, std::string* err) {
    McpServerSpec spec;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto sit = servers_.find(name);
        if (sit == servers_.end()) {
            if (err) *err = "unknown MCP server: " + name;
            return false;
        }
        if (!sit->second.trusted) {
            if (err) {
                *err = "MCP server '" + name +
                       "' is untrusted (repo-local config); explicit trust required before spawning";
            }
            return false;
        }
        auto cit = clients_.find(name);
        if (cit != clients_.end() && cit->second &&
            cit->second->is_running() && cit->second->is_initialized()) {
            return true;
        }
        auto hit = http_clients_.find(name);
        if (hit != http_clients_.end() && hit->second && hit->second->is_initialized()) {
            return true;
        }
        spec = sit->second;
    }

    // Streamable-HTTP / HTTPS remote MCP server path
    if (spec.command.empty() && !spec.url.empty()) {
        auto hclient = std::make_shared<McpHttpClient>(spec);
        std::string local_err;
        if (!hclient->initialize(timeout_ms, &local_err)) {
            if (err) *err = std::move(local_err);
            return false;
        }
        std::vector<McpToolInfo> tools;
        if (!hclient->list_tools(tools, timeout_ms, &local_err)) {
            if (err) *err = std::move(local_err);
            return false;
        }
        for (auto& t : tools) {
            t.server         = name;
            t.qualified_name = make_qualified_name(name, t.name);
        }
        std::lock_guard<std::mutex> lk(mu_);
        if (servers_.find(name) != servers_.end()) {
            http_clients_[name] = std::move(hclient);
            cached_tools_[name] = std::move(tools);
        }
        return true;
    }

    auto client = std::make_shared<McpStdioClient>();
    std::string local_err;
    if (!client->start(spec, &local_err)) {
        if (err) *err = std::move(local_err);
        return false;
    }
    if (!client->initialize(timeout_ms, &local_err)) {
        client->stop();
        if (err) *err = std::move(local_err);
        return false;
    }

    std::vector<McpToolInfo> tools;
    if (!client->list_tools(tools, timeout_ms, &local_err)) {
        client->stop();
        if (err) *err = std::move(local_err);
        return false;
    }
    for (auto& t : tools) {
        t.server         = name;
        t.qualified_name = make_qualified_name(name, t.name);
    }

    std::shared_ptr<McpStdioClient> stale_client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (servers_.find(name) == servers_.end()) {
            stale_client = std::move(client);
        } else {
            auto cit = clients_.find(name);
            if (cit != clients_.end() && cit->second &&
                cit->second->is_running() && cit->second->is_initialized()) {
                stale_client = std::move(client);
            } else {
                if (cit != clients_.end()) stale_client = std::move(cit->second);
                clients_[name]      = std::move(client);
                cached_tools_[name] = std::move(tools);
            }
        }
    }
    if (stale_client) stale_client->stop();
    return true;
}

void McpRuntimeManager::disconnect_server(const std::string& name) {
    std::shared_ptr<McpStdioClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = clients_.find(name);
        if (it != clients_.end()) {
            client = std::move(it->second);
            clients_.erase(it);
        }
        http_clients_.erase(name);
        cached_tools_.erase(name);
    }
    if (client) client->stop();
}

void McpRuntimeManager::stop_all() {
    std::vector<std::shared_ptr<McpStdioClient>> to_stop;
    {
        std::lock_guard<std::mutex> lk(mu_);
        to_stop.reserve(clients_.size());
        for (auto& [name, client] : clients_) {
            (void)name;
            if (client) to_stop.push_back(std::move(client));
        }
        clients_.clear();
        http_clients_.clear();
        cached_tools_.clear();
    }
    for (auto& client : to_stop) {
        client->stop();
    }
}

std::vector<McpToolInfo> McpRuntimeManager::all_discovered_tools() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<McpToolInfo> out;
    for (const auto& [srv, list] : cached_tools_) {
        (void)srv;
        out.insert(out.end(), list.begin(), list.end());
    }
    std::sort(out.begin(), out.end(), [](const McpToolInfo& a, const McpToolInfo& b) {
        return a.qualified_name < b.qualified_name;
    });
    return out;
}

std::vector<McpServerSpec> McpRuntimeManager::servers() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<McpServerSpec> out;
    out.reserve(servers_.size());
    for (const auto& [name, spec] : servers_) {
        (void)name;
        out.push_back(spec);
    }
    return out;
}

bool McpRuntimeManager::find_tool(const std::string& qualified_name, McpToolInfo& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& [srv, list] : cached_tools_) {
        (void)srv;
        for (const auto& t : list) {
            if (t.qualified_name == qualified_name) {
                out = t;
                return true;
            }
        }
    }
    return false;
}

std::vector<McpToolInfo> McpRuntimeManager::search_tools(const std::string& query) const {
    std::string q = to_lower_ascii(trim_ascii(query));
    std::vector<McpToolInfo> all = all_discovered_tools();
    if (q.empty() || q == "*") return all;
    while (!q.empty() && q.back() == '*') q.pop_back();
    if (q.empty()) return all;

    std::vector<McpToolInfo> out;
    for (auto& t : all) {
        const std::string qn = to_lower_ascii(t.qualified_name);
        const std::string tn = to_lower_ascii(t.name);
        const std::string sn = to_lower_ascii(t.server);
        const std::string ds = to_lower_ascii(t.description);
        if (qn.find(q) != std::string::npos ||
            tn.find(q) != std::string::npos ||
            sn.find(q) != std::string::npos ||
            ds.find(q) != std::string::npos) {
            out.push_back(std::move(t));
        }
    }
    return out;
}

bool McpRuntimeManager::invoke(const std::string& qualified_name,
                               const Json& args,
                               std::string& out,
                               bool& is_err,
                               int timeout_ms,
                               std::string* err) {
    out.clear();
    is_err = false;

    std::string server, tool;
    if (!parse_qualified_name(qualified_name, server, tool)) {
        if (err) *err = "invalid MCP qualified tool name: " + qualified_name;
        return false;
    }

    std::shared_ptr<McpStdioClient> client;
    std::shared_ptr<McpHttpClient>  hclient;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (servers_.find(server) == servers_.end()) {
            if (err) *err = "unknown MCP server: " + server;
            return false;
        }
        auto cit = clients_.find(server);
        if (cit != clients_.end() && cit->second &&
            cit->second->is_running() && cit->second->is_initialized()) {
            client = cit->second;
        } else {
            auto hit = http_clients_.find(server);
            if (hit != http_clients_.end() && hit->second && hit->second->is_initialized()) {
                hclient = hit->second;
            }
        }
    }

    if (!client && !hclient) {
        const int connect_timeout = (timeout_ms > 0 && timeout_ms < 5000) ? timeout_ms : 5000;
        if (!connect_server(server, connect_timeout, err)) {
            return false;
        }
        std::lock_guard<std::mutex> lk(mu_);
        auto cit = clients_.find(server);
        if (cit != clients_.end()) client = cit->second;
        auto hit = http_clients_.find(server);
        if (hit != http_clients_.end()) hclient = hit->second;
        if (!client && !hclient) {
            if (err) *err = "MCP server disconnected during connect: " + server;
            return false;
        }
    }

    if (hclient) {
        return hclient->call_tool(tool, args, out, is_err, timeout_ms, err);
    }
    return client->call_tool(tool, args, out, is_err, timeout_ms, err);
}

} // namespace wh
