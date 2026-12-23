#include "mcp_internal.hpp"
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

using namespace mcp_detail;

namespace {

constexpr size_t kMaxRpcFrameBytes     = 64ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxHeaderBlockBytes  = 16384;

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

} // namespace wh
