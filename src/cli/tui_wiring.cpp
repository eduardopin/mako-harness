#include "cli_internal.hpp"
#include "cli_tui_internal.hpp"

#ifndef _WIN32
#include "daemon/daemon_client.hpp"
#include "harness/pty_shell.hpp"
#endif
#include "ecosystem/gamification.hpp"
#include "harness/agenfk.hpp"
#include "harness/agent_bus.hpp"
#include "harness/agent_loop.hpp"
#include "harness/cli_providers.hpp"
#include "harness/collie_bridge.hpp"
#include "harness/collie_spaces_adapter.hpp"
#include "harness/loop_guard.hpp"
#include "harness/lsp_client.hpp"
#include "harness/mcp_runtime.hpp"
#include "harness/worktree_subagent.hpp"
#include "harness/context_mode.hpp"
#include "harness/insights.hpp"
#include "harness/machine_monitor.hpp"
#include "harness/memory.hpp"
#include "harness/model_catalog.hpp"
#include "harness/multimodal.hpp"
#include "harness/platform.hpp"
#include "harness/sandbox_otel.hpp"
#include "harness/sha256.hpp"
#include "harness/skills_agents.hpp"
#include "storage/file_context_tracker.hpp"
#include "storage/mako_store.hpp"
#include "storage/shadow_git.hpp"
#include "supervisor/supervisor_funnel.hpp"
#include "supervisor/ttsr_dfa.hpp"
#include "tui/widgets.hpp"
#include "warpgrid/telemetry_client.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <process.h>
#endif

namespace wh::cli {

namespace {

std::string utf8_tail_bounded(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t start = s.size() - max_bytes;
    while (start < s.size() && (static_cast<unsigned char>(s[start]) & 0xC0u) == 0x80u) {
        ++start;
    }
    return s.substr(start);
}

std::string strip_ansi_escapes_clean(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(in[i]);
        if (c == 0x1bu) {
            if (i + 1 < in.size()) {
                char n = in[i + 1];
                if (n == '[') {
                    i += 2;
                    while (i < in.size()) {
                        unsigned char fc = static_cast<unsigned char>(in[i]);
                        if (fc >= 0x40u && fc <= 0x7eu) break;
                        ++i;
                    }
                    continue;
                }
                if (n == ']') {
                    i += 2;
                    while (i < in.size()) {
                        if (in[i] == '\a') break;
                        if (in[i] == '\x1b' && i + 1 < in.size() && in[i + 1] == '\\') { ++i; break; }
                        ++i;
                    }
                    continue;
                }
                ++i;
            }
            continue;
        }
        if (c == '\r') continue;
        out.push_back(in[i]);
    }
    return out;
}

bool is_unambiguous_bare_shell_cmd(const std::string& trimmed) {
    if (trimmed.empty() || trimmed.find('\n') != std::string::npos || trimmed.find('\r') != std::string::npos) {
        return false;
    }
    if (trimmed[0] == '/' || trimmed[0] == '!') return false;
    // Reject obvious natural-language questions
    if (trimmed.find('?') != std::string::npos) return false;
    size_t sp = trimmed.find_first_of(" \t");
    std::string w0 = (sp == std::string::npos ? trimmed : trimmed.substr(0, sp));
    for (char& ch : w0) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (w0 == "cd") {
        // Bare `cd` or `cd <single_path_arg>`
        if (sp == std::string::npos) return true;
        std::string arg = wh::trim_ws(trimmed.substr(sp + 1));
        return !arg.empty() && arg.find(' ') == std::string::npos;
    }
    // High-confidence shell commands that are NEVER normal Portuguese/English sentences
    static constexpr const char* kUnambiguous[] = {
        "ls", "ll", "la", "pwd", "tree", "df", "du", "uname", "whoami", "uptime",
        "nproc", "ps", "lsblk", "lscpu", "which", "whereis", "realpath", "readlink",
        "free", "cat", "head", "tail", "wc", "stat", "git"
    };
    bool matched = false;
    for (const char* k : kUnambiguous) {
        if (w0 == k) { matched = true; break; }
    }
    if (!matched) return false;
    // For "free" / "cat" / "head" / "tail" / "stat", require either no args or flag/path-like args
    if (w0 == "free" || w0 == "cat" || w0 == "head" || w0 == "tail" || w0 == "stat") {
        if (sp == std::string::npos) return (w0 == "free");
        std::string arg = wh::trim_ws(trimmed.substr(sp + 1));
        if (arg.empty()) return false;
        // Must start with '-' or look like a file/path (dot, slash, or existing token without 4+ words)
        if (arg[0] != '-' && arg.find('/') == std::string::npos && arg.find('.') == std::string::npos) {
            return false;
        }
    }
    return is_readonly_shell_command(trimmed);
}

std::string map_engine_phase_pt(const std::string& phase) {
    if (phase == "prefill")    return "lendo prompt";
    if (phase == "thinking")   return "pensando";
    if (phase == "generating") return "gerando";
    if (phase == "tool")       return "tool";
    return phase.empty() ? "lendo prompt" : phase;
}

std::string redact_mcp_target(const std::string& raw) {
    if (raw.empty()) return raw;
    std::string out = raw;
    static const char* kKeys[] = {"api_key=", "apikey=", "token=", "secret=", "password=", "bearer ", "Bearer "};
    for (const char* k : kKeys) {
        const size_t klen = std::strlen(k);
        size_t pos = 0;
        while ((pos = out.find(k, pos)) != std::string::npos) {
            size_t vstart = pos + klen;
            size_t vend = vstart;
            while (vend < out.size() && !std::isspace(static_cast<unsigned char>(out[vend])) &&
                   out[vend] != '&' && out[vend] != '"' && out[vend] != '\'') {
                ++vend;
            }
            if (vend > vstart) {
                out.replace(vstart, vend - vstart, "***");
                pos = vstart + 3;
            } else {
                pos = vstart;
            }
        }
    }
    // Redact common secret prefixes like sk-..., ghp_..., AIza...
    static const char* kPfx[] = {"sk-", "ghp_", "gho_", "AIza", "xoxb-"};
    for (const char* p : kPfx) {
        const size_t plen = std::strlen(p);
        size_t pos = 0;
        while ((pos = out.find(p, pos)) != std::string::npos) {
            size_t end = pos + plen;
            while (end < out.size() && (std::isalnum(static_cast<unsigned char>(out[end])) ||
                                        out[end] == '_' || out[end] == '-')) {
                ++end;
            }
            if (end - pos >= plen + 6) {
                out.replace(pos, end - pos, std::string(p) + "***");
                pos += plen + 3;
            } else {
                pos = end;
            }
        }
    }
    return out;
}

bool is_test_shell_command(const std::string& cmd) {
    std::string low = cmd;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return low.find("test") != std::string::npos || low.find("pytest") != std::string::npos ||
           low.find("ctest") != std::string::npos || low.find("cargo test") != std::string::npos ||
           low.find("npm test") != std::string::npos || low.find("go test") != std::string::npos;
}

std::string compact_snippet(const std::string& s, size_t max_len) {
    std::string clean;
    clean.reserve(std::min(s.size(), max_len + 4));
    for (char c : s) {
        if (c == '\n' || c == '\r' || c == '\t') clean.push_back(' ');
        else clean.push_back(c);
        if (clean.size() >= max_len) break;
    }
    if (s.size() > max_len) clean += "...";
    return clean;
}

std::string lower_copy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string build_warpgrid_dashboard_url(const std::string& endpoint) {
    std::string ep = wh::trim_ws(endpoint);
    if (ep.empty()) return {};
    size_t scheme_end = ep.find("://");
    if (scheme_end == std::string::npos) return {};
    std::string scheme = lower_copy(ep.substr(0, scheme_end));
    if (scheme != "http" && scheme != "https") return {};
    size_t auth_start = scheme_end + 3;
    size_t path_pos   = ep.find('/', auth_start);
    std::string base  = (path_pos == std::string::npos) ? ep : ep.substr(0, path_pos);
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (base.size() <= auth_start) return {};
    return base + "/dashboard";
}

std::string extract_endpoint_port(const std::string& endpoint) {
    size_t scheme_end = endpoint.find("://");
    size_t auth_start = (scheme_end == std::string::npos) ? 0 : (scheme_end + 3);
    size_t path_pos   = endpoint.find('/', auth_start);
    std::string auth  = (path_pos == std::string::npos)
                            ? endpoint.substr(auth_start)
                            : endpoint.substr(auth_start, path_pos - auth_start);
    size_t colon = auth.rfind(':');
    if (colon != std::string::npos && colon + 1 < auth.size()) {
        std::string port = auth.substr(colon + 1);
        bool all_digits = !port.empty();
        for (char c : port) {
            if (!std::isdigit(static_cast<unsigned char>(c))) { all_digits = false; break; }
        }
        if (all_digits) return port;
    }
    return "8080";
}

bool is_loopback_http_endpoint(const std::string& endpoint) {
    std::string low = lower_copy(wh::trim_ws(endpoint));
    if (low.rfind("http://", 0) != 0 && low.rfind("https://", 0) != 0) return false;
    return low.find("127.0.0.1") != std::string::npos ||
           low.find("localhost") != std::string::npos ||
           low.find("[::1]") != std::string::npos ||
           low.find("0.0.0.0") != std::string::npos;
}

bool is_lan_or_local_http_endpoint(const std::string& endpoint) {
    if (is_loopback_http_endpoint(endpoint)) return true;
    std::string low = lower_copy(wh::trim_ws(endpoint));
    if (low.rfind("http://", 0) != 0) return false;
    std::string host = low.substr(7);
    size_t slash = host.find('/');
    if (slash != std::string::npos) host.resize(slash);
    size_t colon = host.rfind(':');
    if (colon != std::string::npos) host.resize(colon);
    if (host.rfind("192.168.", 0) == 0 || host.rfind("10.", 0) == 0 ||
        host.rfind("100.", 0) == 0 || host.rfind("172.", 0) == 0 ||
        host.find(".local") != std::string::npos || host.find(".lan") != std::string::npos) {
        return true;
    }
    return false;
}

std::string normalize_manual_server_base_url(const std::string& raw) {
    std::string u = wh::trim_ws(raw);
    if (u.empty()) return {};
    if (u.rfind("http://", 0) != 0 && u.rfind("https://", 0) != 0) {
        u = "http://" + u;
    }
    size_t scheme_end = u.find("://");
    size_t auth_start = scheme_end + 3;
    size_t path_pos   = u.find('/', auth_start);
    std::string auth  = (path_pos == std::string::npos) ? u.substr(auth_start) : u.substr(auth_start, path_pos - auth_start);
    // If bare IPv4/host without :port (e.g. "192.168.0.17"), default to WarpGrid's port 38471
    if (!auth.empty() && auth.front() != '[' && auth.find(':') == std::string::npos) {
        u = u.substr(0, auth_start) + auth + ":38471" +
            (path_pos == std::string::npos ? "" : u.substr(path_pos));
    }
    // Strip trailing /v1 or /v1/chat/completions or /status for canonical base URL
    std::string base = u;
    while (!base.empty() && base.back() == '/') base.pop_back();
    auto strip_suffix = [&](const std::string& suf) {
        if (base.size() > suf.size() && base.compare(base.size() - suf.size(), suf.size(), suf) == 0) {
            base.resize(base.size() - suf.size());
        }
    };
    strip_suffix("/v1/chat/completions");
    strip_suffix("/v1/models");
    strip_suffix("/status");
    strip_suffix("/v1");
    while (!base.empty() && base.back() == '/') base.pop_back();
    return base;
}

bool is_unix_socket_live(const std::string& sock_path) {
#ifdef _WIN32
    (void)sock_path;
    return false;
#else
    if (sock_path.empty()) return false;
    struct stat st{};
    if (::lstat(sock_path.c_str(), &st) != 0) return false;
    if (!S_ISSOCK(st.st_mode)) return false;

    struct sockaddr_un addr{};
    if (sock_path.size() >= sizeof(addr.sun_path)) return false;

    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int fdfl = ::fcntl(fd, F_GETFD, 0);
    if (fdfl >= 0) (void)::fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);

    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);

    int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    bool live = false;
    if (rc == 0) {
        live = true;
    } else if (errno == EINPROGRESS || errno == EAGAIN) {
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        if (::poll(&pfd, 1, 50) > 0) {
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                live = true;
            }
        }
    }
    ::close(fd);
    return live;
#endif
}

std::string find_collie_binary() {
#ifdef _WIN32
    return wh::find_executable_in_path("collie");
#else
    std::string bin = wh::find_executable_in_path("collie");
    if (!bin.empty()) return bin;
    std::string fallback = wh::expand_user_path("~/.local/bin/collie");
    if (!fallback.empty() && ::access(fallback.c_str(), X_OK) == 0) {
        return fallback;
    }
    return {};
#endif
}

std::string find_mako_dash_binary() {
#ifdef _WIN32
    return wh::find_executable_in_path("mako-dash");
#else
    std::string bin = wh::find_executable_in_path("mako-dash");
    if (!bin.empty()) return bin;
    char exe_buf[4096] = {};
    ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (n > 0) {
        exe_buf[n] = '\0';
        std::filesystem::path sib = std::filesystem::path(exe_buf).parent_path() / "mako-dash";
        if (::access(sib.c_str(), X_OK) == 0) return sib.string();
    }
    if (::access("./mako-dash", X_OK) == 0) return "./mako-dash";
    return {};
#endif
}

wh::ApprovalDecision parse_remote_approval_answer(const std::string& raw) {
    std::string low = lower_copy(wh::trim_ws(raw));
    if (low == "1" || low == "a" || low == "allow" || low == "allow-once" ||
        low == "allow_once" || low == "accept" || low == "yes" || low == "y" ||
        low == "ok" || low == "permitir 1x" || low == "permitir" ||
        low.rfind("permitir 1", 0) == 0) {
        return wh::ApprovalDecision::AllowOnce;
    }
    if (low == "2" || low == "s" || low == "session" || low == "allow-session" ||
        low == "allow_session" || low == "allow-always" || low == "allow_always" ||
        low == "always" || low == "always allow" ||
        low == "permitir na sessao" || low == "permitir na sessão" ||
        low.find("sess") != std::string::npos) {
        return wh::ApprovalDecision::AllowSessionTool;
    }
    return wh::ApprovalDecision::Deny;
}

bool spawn_detached_process(const std::string& exe,
                            const std::vector<std::string>& args,
                            const std::string& stdin_payload = "") {
    if (exe.empty()) return false;
#ifdef _WIN32
    std::thread([exe, args, stdin_payload]() {
        (void)wh::run_process_isolated(exe, args, "", {}, {}, stdin_payload, nullptr, 15000);
    }).detach();
    return true;
#else
    int in_pipe[2] = {-1, -1};
    if (!stdin_payload.empty()) {
        if (::pipe(in_pipe) != 0) return false;
        std::string bounded = (stdin_payload.size() > 2048u) ? stdin_payload.substr(0, 2048u) : stdin_payload;
        ssize_t w = ::write(in_pipe[1], bounded.data(), bounded.size());
        (void)w;
        ::close(in_pipe[1]);
        in_pipe[1] = -1;
    }

    std::vector<std::string> argv_storage;
    argv_storage.reserve(args.size() + 1);
    argv_storage.push_back(exe);
    for (const auto& a : args) argv_storage.push_back(a);
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(argv_storage.size() + 1);
    for (auto& s : argv_storage) argv_ptrs.push_back(s.data());
    argv_ptrs.push_back(nullptr);

    pid_t pid1 = ::fork();
    if (pid1 < 0) {
        if (in_pipe[0] >= 0) ::close(in_pipe[0]);
        return false;
    }
    if (pid1 == 0) {
        (void)::setsid();
        pid_t pid2 = ::fork();
        if (pid2 != 0) {
            ::_exit(0);
        }
        int devnull = ::open("/dev/null", O_RDWR);
        if (in_pipe[0] >= 0) {
            (void)::dup2(in_pipe[0], STDIN_FILENO);
            ::close(in_pipe[0]);
        } else if (devnull >= 0) {
            (void)::dup2(devnull, STDIN_FILENO);
        }
        if (devnull >= 0) {
            (void)::dup2(devnull, STDOUT_FILENO);
            (void)::dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        ::execvp(exe.c_str(), argv_ptrs.data());
        ::_exit(127);
    }

    if (in_pipe[0] >= 0) ::close(in_pipe[0]);
    int status = 0;
    while (::waitpid(pid1, &status, 0) < 0 && errno == EINTR) {}
    return true;
#endif
}

void emit_collie_beacon_async(const std::string& state,
                              const std::string& detail,
                              const std::string& session_id = "",
                              const std::string& cwd = "") {
    const char* hp  = std::getenv("HERDR_PANE");
    const char* hpi = std::getenv("HERDR_PANE_ID");
    const char* cb  = std::getenv("COLLIE_BEACON");
    const bool enabled = (hp && hp[0] != '\0') || (hpi && hpi[0] != '\0') || (cb && cb[0] != '\0');
    if (!enabled) return;

    const std::string collie_bin = find_collie_binary();
    if (collie_bin.empty()) return;

    // Collie `beacon emit` reads a JSON hook payload on stdin (UserPromptSubmit=working,
    // Notification(idle_prompt)=waiting/blocked, Stop=idle/done).
    wh::Json payload = wh::Json::object();
    if (state == "working") {
        payload["hook_event_name"] = "UserPromptSubmit";
    } else if (state == "blocked" || state == "waiting") {
        payload["hook_event_name"]   = "Notification";
        payload["notification_type"] = "idle_prompt";
    } else {
        payload["hook_event_name"] = "Stop";
    }
    if (!session_id.empty()) payload["session_id"] = session_id;
    if (!cwd.empty())        payload["cwd"]        = cwd;
    if (!detail.empty())     payload["detail"]     = detail;

    (void)spawn_detached_process(collie_bin, {"beacon", "emit"}, payload.dump());
}

std::string canonical_ws_path(const std::string& dir) {
    if (dir.empty()) return {};
    std::error_code ec;
    auto p = std::filesystem::weakly_canonical(std::filesystem::path(dir), ec);
    if (ec || p.empty()) {
        p = std::filesystem::absolute(std::filesystem::path(dir), ec);
    }
    return p.empty() ? dir : p.string();
}

std::string tui_workspace_meta_key(const std::string& canon_ws) {
    return "__mako_meta__:ws:" + wh::Sha256::hash_hex(canon_ws).substr(0, 16);
}

std::string tui_legacy_workspace_meta_key(const std::string& canon_ws) {
    return "__mako_meta__:" + wh::Sha256::hash_hex(canon_ws).substr(0, 16);
}

std::vector<wh::storage::TurnRecord> read_store_session_turns(const wh::storage::MakoStore& store,
                                                              const std::string& sid,
                                                              size_t max_turns = 500u) {
    std::vector<wh::storage::TurnRecord> turns;
    if (!store.is_open() || sid.empty()) return turns;
    int64_t next_off = 0;
    for (int page_i = 0; page_i < 64 && turns.size() < max_turns; ++page_i) {
        auto page = store.read_session_page(sid, next_off, 256 * 1024);
        if (page.turns.empty()) break;
        for (auto& tr : page.turns) {
            turns.push_back(std::move(tr));
            if (turns.size() >= max_turns) break;
        }
        if (!page.has_more || page.next_byte_offset <= next_off) break;
        next_off = page.next_byte_offset;
    }
    return turns;
}

bool read_regular_file_exact_bytes(const std::filesystem::path& p, std::string& out) {
#ifdef _WIN32
    std::error_code ec;
    auto st = std::filesystem::symlink_status(p, ec);
    if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) return false;
#else
    struct stat st{};
    if (::lstat(p.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) return false;
#endif
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    out.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

bool atomic_write_regular_file_bytes(const std::filesystem::path& full,
                                     const std::string& data,
                                     std::string* err_out) {
    static std::atomic<uint64_t> tmp_seq{0};
#ifdef _WIN32
    std::error_code ec;
    auto st = std::filesystem::symlink_status(full, ec);
    if (!ec && std::filesystem::is_symlink(st)) {
        if (err_out) *err_out = "refusing to overwrite symlink: " + full.string();
        return false;
    }
    const std::filesystem::path parent = full.has_parent_path() ? full.parent_path() : std::filesystem::path(".");
    std::filesystem::create_directories(parent, ec);
    const std::string tmp_name = "." + full.filename().string() + ".mako.tmp." +
                                 std::to_string(static_cast<uint64_t>(::_getpid())) + "." +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    const std::filesystem::path tmp_path = parent / tmp_name;
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            if (err_out) *err_out = "cannot create temp file";
            return false;
        }
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::filesystem::remove(tmp_path, ec);
            if (err_out) *err_out = "write failed";
            return false;
        }
    }
    ec.clear();
    std::filesystem::rename(tmp_path, full, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(full, rm_ec);
        ec.clear();
        std::filesystem::rename(tmp_path, full, ec);
        if (ec) {
            std::filesystem::remove(tmp_path, rm_ec);
            if (err_out) *err_out = "atomic rename failed: " + ec.message();
            return false;
        }
    }
    return true;
#else
    struct stat st{};
    mode_t mode = 0644;
    if (::lstat(full.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            if (err_out) *err_out = "refusing to overwrite symlink: " + full.string();
            return false;
        }
        mode = static_cast<mode_t>(st.st_mode & 0777);
    }

    const std::filesystem::path parent = full.has_parent_path() ? full.parent_path() : std::filesystem::path(".");
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    const std::string tmp_name = "." + full.filename().string() + ".mako.tmp." +
                                 std::to_string(static_cast<uint64_t>(::getpid())) + "." +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    const std::filesystem::path tmp_path = parent / tmp_name;

    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) {
        if (err_out) *err_out = "cannot create temp file: " + std::string(std::strerror(errno));
        return false;
    }

    size_t written = 0;
    while (written < data.size()) {
        const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            const int saved = errno;
            ::close(fd);
            ::unlink(tmp_path.c_str());
            if (err_out) *err_out = "write failed: " + std::string(std::strerror(saved));
            return false;
        }
        written += static_cast<size_t>(n);
    }
    if (::fsync(fd) != 0) {
        const int saved = errno;
        ::close(fd);
        ::unlink(tmp_path.c_str());
        if (err_out) *err_out = "fsync failed: " + std::string(std::strerror(saved));
        return false;
    }
    if (::close(fd) != 0) {
        const int saved = errno;
        ::unlink(tmp_path.c_str());
        if (err_out) *err_out = "close failed: " + std::string(std::strerror(saved));
        return false;
    }
    if (::rename(tmp_path.c_str(), full.c_str()) != 0) {
        const int saved = errno;
        ::unlink(tmp_path.c_str());
        if (err_out) *err_out = "atomic rename failed: " + std::string(std::strerror(saved));
        return false;
    }
    return true;
#endif
}

inline uint64_t current_pid_u64() {
#ifdef _WIN32
    return static_cast<uint64_t>(::_getpid());
#else
    return static_cast<uint64_t>(::getpid());
#endif
}

wh::IsolatedProcessResult run_shell_command_portable(const std::string& cmd,
                                                     const std::string& cwd,
                                                     int timeout_ms) {
#ifdef _WIN32
    std::string win_cmd = cmd;
    std::string tr = wh::trim_ws(cmd);
    if (tr == "ls" || tr == "ls -la" || tr == "ls -l" || tr == "ls -a") {
        win_cmd = (tr == "ls") ? "dir /b" : "dir";
    } else if (tr == "pwd") {
        win_cmd = "cd";
    }
    return wh::run_process_isolated("cmd.exe", {"/C", win_cmd}, cwd, {}, {}, "", nullptr, timeout_ms);
#else
    return wh::run_process_isolated("/bin/sh", {"-c", cmd}, cwd, {}, {}, "", nullptr, timeout_ms);
#endif
}

} // namespace

// ============================================================================
// LiveTuiRuntime::Impl — Complete Async Multi-Engine Live Wiring
// ============================================================================

struct LiveTuiRuntime::Impl {
    wh::tui::TuiApp&                 app;
    CliOptions                       opts;
    wh::HarnessConfig                cfg;
    wh::ProfileManager&              profile_mgr;
    wh::DiscoveryResult&             disc;
    std::vector<SpaceLaunchSpec>     launch_spaces;

    wh::SpaceManager                                        space_mgr;
    wh::AgentBus                                            agent_bus;
    wh::HandoffAgeIndex                                     handoff_idx;
    wh::AgenFkClient                                        agenfk_client;
    wh::SovereignMemoryStore                                shared_memory;
    wh::TrustedHookStore                                    trusted_hooks;
    std::map<std::string, std::unique_ptr<wh::AgentEngine>> pane_engines;
    std::map<std::string, wh::ProfileKind>                  pane_profile_kinds;
    std::map<std::string, std::string>                      terminal_pane_cwd;
    std::map<std::string, std::string>                      terminal_pane_prev_cwd;
    std::map<std::string, std::vector<wh::Message>>         pane_ui_messages;
    std::map<std::string, size_t>                           pane_synced_history_n;
    std::map<std::string, bool>                             pane_has_optimistic_user;
    std::vector<wh::AgenFkItem>                             cached_agenfk_items;
    std::mutex                                              remote_mu;
    std::deque<std::pair<std::string, std::string>>         remote_prompts;
    int64_t                                                 last_poll_ms = 0;

    // Track F3C + W6 + P1 Live Engines
#ifndef _WIN32
    wh::daemon::DaemonClient                                             daemon_client;
    wh::PtyShellManager                                                  pty_shells;
#endif
    mutable std::mutex                                                   ckpt_mu_;
    std::map<std::string, std::unique_ptr<wh::storage::CheckpointTracker>> shadow_trackers;
    std::set<std::string>                                                shadow_unavailable;
    std::map<std::pair<std::string, uint32_t>, std::string>              ckpt_shadow_hashes;
    wh::storage::FileContextTracker                                      file_tracker;
    std::string                                                          last_watched_workspace;

    // Live SQLite WAL Store (.mako/mako.db) for /tree, /fork, /search
    mutable std::mutex     state_meta_mu_;
    wh::storage::MakoStore mako_store;
    std::string            mako_store_ws;
    std::string            store_session_id;
    std::string            store_last_turn_id;
    std::string            previous_store_session_id;
    bool                   startup_resume_done_ = false;

    // Live Supervisor Funnel (L1-L7) + ShadowModeRecorder + TTSR Linear-Time DFA
    wh::supervisor::SupervisorFunnel   supervisor_funnel;
    wh::supervisor::ShadowModeRecorder shadow_recorder;
    wh::supervisor::TtsrEngine         ttsr_engine;
    std::atomic<uint32_t>              supervisor_turn_seq{0};

    // Live Efficiency-Only Gamification Engine (Full by default)
    wh::ecosystem::GamificationEngine gamification{
        wh::ecosystem::GamificationMode::Full,
        wh::ecosystem::AgentDiscipline::Executor
    };
    uint32_t gamify_total_tests       = 0;
    uint32_t gamify_first_pass_tests  = 0;
    uint32_t gamify_loop_events       = 0;
    uint64_t gamify_tokens_saved_cum  = 0;
    uint64_t gamify_last_cached_tok   = 0;
    uint64_t gamify_last_pruned_cnt   = 0;
    wh::AgentExecutionMode current_exec_mode = wh::AgentExecutionMode::Manual;
    std::atomic<int>       remote_mode_request_{-1};

    // Async Turn Runner (RAII joined in ~Impl — NEVER calls std::terminate!)
    std::thread             turn_worker_;
    std::mutex              turn_mu_;
    std::atomic<bool>       turn_running_{false};
    std::atomic<bool>       turn_cancel_{false};
    std::atomic<bool>       app_exiting_{false};
    std::condition_variable approval_cv_;

    struct SharedTurnState {
        std::string                        pane_id;
        std::string                        phase;
        std::string                        active_tool;
        uint64_t                           live_tokens = 0;
        uint64_t                           uncommitted_tokens = 0; // streamed, not yet in engine totals
        float                              live_tok_s  = 0.0f;
        double                             elapsed_sec = 0.0;
        std::chrono::steady_clock::time_point started_at{};
        std::chrono::steady_clock::time_point round_started_at{}; // epoch = no LLM round yet
        std::string                        streaming_reasoning;
        std::string                        streaming_content;
        std::string                        ttsr_alert;
        std::vector<std::string>           pending_logs;
        std::vector<std::string>           pending_skill_notices;
        std::vector<wh::FileDiff>          live_pending_diffs;
        bool                               has_live_diffs = false;
        std::vector<wh::PlanStep>          live_steps;
        bool                               has_live_steps = false;
        std::vector<wh::Checkpoint>        live_checkpoints;
        bool                               has_live_checkpoints = false;

        bool                               approval_pending  = false;
        bool                               approval_resolved = false;
        bool                               approval_resolved_remotely = false;
        std::string                        pending_approval_ask_id;
        std::string                        pending_approval_pane_id;
        wh::ApprovalRequest                pending_approval_req;
        wh::ApprovalDecision               pending_approval_decision = wh::ApprovalDecision::Deny;

        bool                               turn_finished = false;
        bool                               is_shell_task = false;
        bool                               is_subagent_task = false;
        std::string                        shell_cmd;
        std::string                        shell_cwd;
        std::string                        finished_shell_reply;
        int                                finished_shell_exit = 0;
        bool                               finished_subagent_ok = false;
        std::string                        finished_subagent_reply;
        std::string                        finished_subagent_summary;
        wh::AgentEngine::TurnResult        finished_result;
        std::string                        finished_supervisor_alert;
        std::string                        finished_gamification_badge;
        float                              finished_tok_s  = 0.0f;
        uint64_t                           finished_tokens = 0;
        bool                               collie_reply_finalized = false;
    } shared_turn_;
    std::string live_turn_pid_; // UI thread only: pane the running turn belongs to

    // Background WarpGrid telemetry poller
    std::mutex                     wg_mu;
    std::string                    wg_target_endpoint;
    wh::warpgrid::WarpGridSnapshot wg_cached_snap;
    wh::warpgrid::AdvisorActions   wg_cached_actions;
    uint64_t                       wg_cached_seq  = 0;
    uint64_t                       wg_applied_seq = 0;
    std::string                    last_wg_advisor_reason_;
    std::atomic<bool>              wg_stop{false};
    std::thread                    wg_thread;

    // Optional Collie server
    wh::CollieDurableServer collie_server;
    bool                    collie_external_active = false;
    std::string             collie_bound_desc;
    std::string             collie_runtime_nonce_;
    std::atomic<uint64_t>   collie_item_seq_{0};

    // Remote models cache
    std::vector<wh::tui::ModelPickerItem> live_remote_models_cache;

    // ------------------------------------------------------------------------
    // Constructor & RAII Destructor
    // ------------------------------------------------------------------------

    Impl(wh::tui::TuiApp& app_in,
         const CliOptions& opts_in,
         const wh::HarnessConfig& cfg_in,
         wh::ProfileManager& profile_mgr_in,
         wh::DiscoveryResult& disc_in,
         const std::vector<SpaceLaunchSpec>& launch_spaces_in)
        : app(app_in),
          opts(opts_in),
          cfg(cfg_in),
          profile_mgr(profile_mgr_in),
          disc(disc_in),
          launch_spaces(launch_spaces_in),
          trusted_hooks(wh::TrustedHookStore::default_store_path()),
          ttsr_engine(wh::supervisor::TtsrEngine::with_default_rules()) {
        current_exec_mode = cfg.execution_mode;
        if (opts.restricted_mode) current_exec_mode = wh::AgentExecutionMode::Plan;
        else if (opts.safe_mode)  current_exec_mode = wh::AgentExecutionMode::Manual;

        gamification.set_mode(wh::ecosystem::GamificationMode::Full);
        gamification.set_discipline(current_exec_mode == wh::AgentExecutionMode::Plan
                                        ? wh::ecosystem::AgentDiscipline::Arquiteto
                                        : wh::ecosystem::AgentDiscipline::Executor);

        store_session_id = "sess-" + std::to_string(steady_now_ms()) + "-" + std::to_string(current_pid_u64());

        // H4: Per-process 8-hex-char runtime nonce for Collie live item & ask IDs
        {
            uint64_t seed[3] = {
                static_cast<uint64_t>(steady_now_ms()),
                current_pid_u64(),
                reinterpret_cast<uintptr_t>(this)
            };
            collie_runtime_nonce_ = wh::Sha256::hash_hex(seed, sizeof(seed), 8);
            space_mgr.set_runtime_nonce(collie_runtime_nonce_);
        }

        shared_memory.open(cfg.workspace_dir);
        (void)trusted_hooks.load();

        init_daemon_and_security();
        init_mako_store_and_supervisor(cfg.workspace_dir);
        init_warpgrid_poller();
        init_spaces_and_panes();
        init_collie();
        init_ui_state();
        wire_callbacks();
    }

    ~Impl() {
        // RAII shutdown: cancel any in-flight worker + wake approval wait + join all threads!
        app_exiting_.store(true, std::memory_order_release);
        turn_cancel_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            if (shared_turn_.approval_pending) {
                shared_turn_.pending_approval_decision = wh::ApprovalDecision::Deny;
                shared_turn_.approval_resolved = true;
                shared_turn_.approval_pending  = false;
            }
        }
        approval_cv_.notify_all();
        if (turn_worker_.joinable()) {
            turn_worker_.join();
        }
        wg_stop.store(true, std::memory_order_release);
        if (wg_thread.joinable()) {
            wg_thread.join();
        }
#ifndef _WIN32
        if (daemon_client.is_connected()) {
            (void)daemon_client.detach();
        }
#endif
        collie_server.stop();
        mako_store.close();
    }

    // ------------------------------------------------------------------------
    // Sub-engine Initializers & Helpers
    // ------------------------------------------------------------------------

    void init_daemon_and_security() {
#ifndef _WIN32
        if (opts.attach_daemon || !opts.daemon_socket.empty()) {
            wh::daemon::WelcomeInfo welcome;
            std::string derr;
            const std::string sock = opts.daemon_socket.empty()
                                         ? wh::daemon::default_socket_path()
                                         : opts.daemon_socket;
            if (daemon_client.connect(sock, "mako-tui", 120, 36, &welcome, &derr, 2000)) {
                std::string msg = "[daemon] attached pid=" + std::to_string(welcome.daemon_pid) +
                                  " sock=" + sock;
                app.state().status_flash = msg;
                app.state().terminal_logs.push_back(std::move(msg));
            } else {
                app.state().terminal_logs.push_back(
                    "[daemon] offline (" + derr + ") — continuing in standalone mode");
            }
        }
#endif

        if (const std::string sec_badge = format_security_mode_badge(opts); !sec_badge.empty()) {
            app.state().status_flash = sec_badge;
            app.state().terminal_logs.push_back(sec_badge + " active");
        }

        if (!opts.warpgrid_ctrl_socket.empty()) {
            std::string ctrl_err;
            const bool ctrl_ok = wh::warpgrid::WarpGridControlClient::verify_unix_socket_security(
                opts.warpgrid_ctrl_socket, ctrl_err);
            app.state().terminal_logs.push_back(
                ctrl_ok ? ("[warpgrid-ctrl] verified 0600 socket: " + opts.warpgrid_ctrl_socket)
                        : ("[warpgrid-ctrl] socket check warning: " + ctrl_err));
        }
    }

    void init_mako_store_and_supervisor(const std::string& ws_dir) {
        if (opts.demo_mode || ws_dir.empty()) return;
        std::string resolved = canonical_ws_path(ws_dir);
        if (resolved == mako_store_ws && mako_store.is_open()) return;

        std::error_code ec;
        std::filesystem::path mako_dir = std::filesystem::path(resolved) / ".mako";
        const bool ws_writable = (::access(resolved.c_str(), W_OK) == 0);
        if (ws_writable) {
            std::filesystem::create_directories(mako_dir, ec);
#ifndef _WIN32
            if (!ec) (void)::chmod(mako_dir.c_str(), 0700);
#endif
        }

        std::string db_path;
        if (!opts.db_path.empty()) {
            db_path = wh::expand_user_path(opts.db_path);
            std::filesystem::path db_parent = std::filesystem::path(db_path).parent_path();
            if (!db_parent.empty()) {
                std::filesystem::create_directories(db_parent, ec);
            }
        } else {
            if (!ws_writable || ec) return;
            db_path = (mako_dir / "mako.db").string();
        }

        std::string err;
        mako_store.close();
        if (mako_store.open(db_path, &err)) {
            (void)::chmod(db_path.c_str(), 0600);
            mako_store_ws = resolved;
            std::string prev_sid;
            auto meta_turns = read_store_session_turns(mako_store, tui_workspace_meta_key(resolved));
            for (auto it = meta_turns.rbegin(); it != meta_turns.rend(); ++it) {
                if (!it->content.empty() && it->content != store_session_id) {
                    prev_sid = it->content;
                    break;
                }
            }
            if (prev_sid.empty()) {
                auto leg_turns = read_store_session_turns(mako_store, tui_legacy_workspace_meta_key(resolved));
                for (auto it = leg_turns.rbegin(); it != leg_turns.rend(); ++it) {
                    if (!it->content.empty() && it->content != store_session_id) {
                        prev_sid = it->content;
                        break;
                    }
                }
            }
            if (prev_sid.empty()) {
                prev_sid = read_last_session_id(resolved);
            }
            if (!prev_sid.empty() && prev_sid != store_session_id) {
                previous_store_session_id = std::move(prev_sid);
            }
        }

        if (ws_writable) {
            shadow_recorder.set_jsonl_path((mako_dir / "shadow_decisions.jsonl").string());
        }
        wh::supervisor::SessionContextMeta smeta;
        smeta.session_id = store_session_id;
        smeta.trajectory_id = store_session_id;
        smeta.objective_text = "Interactive MAKO session in " + space_display_name(resolved);
        smeta.workspace_root = resolved;
        smeta.allowed_scope_paths.push_back(resolved);
        supervisor_funnel.begin_session(std::move(smeta));
    }

    std::string input_history_path_for(const std::string& ws_dir) const {
        if (ws_dir.empty()) return {};
        std::string resolved = canonical_ws_path(ws_dir);
        if (resolved.empty()) return {};
        return (std::filesystem::path(resolved) / ".mako" / "input_history.txt").string();
    }

    void load_workspace_input_history(const std::string& ws_dir) {
        if (opts.demo_mode || ws_dir.empty()) return;
        const std::string path = input_history_path_for(ws_dir);
        if (!path.empty()) {
            (void)app.state().composer.load_history_file(path);
        }
    }

    void save_workspace_input_history(const std::string& ws_dir) const {
        if (opts.demo_mode || ws_dir.empty()) return;
        std::string resolved = canonical_ws_path(ws_dir);
        if (resolved.empty() || ::access(resolved.c_str(), W_OK) != 0) return;
        const std::string path = input_history_path_for(resolved);
        if (!path.empty()) {
            (void)app.state().composer.save_history_file(path);
        }
    }

    void init_warpgrid_poller() {
        {
            std::lock_guard<std::mutex> lk(wg_mu);
            wg_target_endpoint = cfg.endpoint.empty() ? "http://127.0.0.1:38471" : cfg.endpoint;
        }
        if (!opts.mock_mode) {
            wg_thread = std::thread([this]() {
                wh::warpgrid::WarpGridTelemetryClient client;
                wh::warpgrid::WarpGridAdvisor advisor;
                int redetect_tick = 0;
                while (!wg_stop.load(std::memory_order_acquire)) {
                    std::string ep;
                    {
                        std::lock_guard<std::mutex> lk(wg_mu);
                        ep = wg_target_endpoint;
                    }
                    wh::warpgrid::WarpGridSnapshot snap;
                    std::string err;
                    bool online = false;
                    if (!ep.empty() && (is_local_warpgrid_endpoint(ep, wh::ProfileKind::OpenAICompat) ||
                                        is_lan_or_local_http_endpoint(ep))) {
                        const int poll_timeout = is_loopback_http_endpoint(ep) ? 250 : 600;
                        online = client.fetch_status(ep, snap, err, poll_timeout);
                        // If configured local loopback WarpGrid port is offline, dynamically scan for a live
                        // WarpGrid on ANY local port (e.g. 38471 or custom --port) every ~2s!
                        if (!online && is_loopback_http_endpoint(ep) && !opts.explicit_endpoint && (++redetect_tick % 2 == 1)) {
                            auto denv = wh::make_default_discovery_env(cfg.workspace_dir);
                            const auto live_wg = wh::discover_live_warpgrid(denv);
                            if (live_wg.online && live_wg.endpoint != ep) {
                                if (client.fetch_status(live_wg.endpoint, snap, err, 250)) {
                                    online = true;
                                    std::lock_guard<std::mutex> lk(wg_mu);
                                    wg_target_endpoint = live_wg.endpoint;
                                }
                            }
                        }
                    }
                    if (!online) snap.online = false;
                    wh::warpgrid::AdvisorActions actions = advisor.evaluate(snap);
                    {
                        std::lock_guard<std::mutex> lk(wg_mu);
                        wg_cached_snap    = std::move(snap);
                        wg_cached_actions = std::move(actions);
                        ++wg_cached_seq;
                    }
                    for (int slice = 0; slice < 20 && !wg_stop.load(std::memory_order_acquire); ++slice) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                }
            });
        }
    }

    wh::storage::CheckpointTracker* get_shadow_tracker_locked(const std::string& ws_dir) {
        if (opts.demo_mode || ws_dir.empty() || shadow_unavailable.count(ws_dir)) {
            return nullptr;
        }
        auto it = shadow_trackers.find(ws_dir);
        if (it != shadow_trackers.end()) return it->second.get();
        if (::access(ws_dir.c_str(), W_OK) != 0) {
            shadow_unavailable.insert(ws_dir);
            return nullptr;
        }
        auto tracker = std::make_unique<wh::storage::CheckpointTracker>(ws_dir);
        std::string err;
        if (!tracker->init(&err)) {
            shadow_unavailable.insert(ws_dir);
            return nullptr;
        }
        auto* raw = tracker.get();
        shadow_trackers.emplace(ws_dir, std::move(tracker));
        return raw;
    }

    wh::storage::CheckpointTracker* get_shadow_tracker(const std::string& ws_dir) {
        std::lock_guard<std::mutex> lk(ckpt_mu_);
        return get_shadow_tracker_locked(ws_dir);
    }

    wh::Checkpoint create_workspace_checkpoint(wh::AgentEngine* eng,
                                               const std::string& label,
                                               std::string* msg_out = nullptr) {
        if (!eng) return wh::Checkpoint{};
        const std::string& ws_dir = eng->config().workspace_dir;
        std::lock_guard<std::mutex> lk(ckpt_mu_);
        if (auto* tracker = get_shadow_tracker_locked(ws_dir)) {
            const std::string tag_hint = "ckpt-" + std::to_string(eng->ledger().checkpoints().size() + 1);
            auto sres = tracker->snapshot(label, tag_hint);
            if (sres.ok && !sres.commit_hash.empty()) {
                auto ck = eng->ledger().record_external_checkpoint(label, sres.commit_hash);
                ckpt_shadow_hashes[{ws_dir, ck.id}] = sres.commit_hash;
                if (msg_out) {
                    const std::string short_h = sres.commit_hash.substr(0, std::min<size_t>(8, sres.commit_hash.size()));
                    *msg_out = "[ckpt] #" + std::to_string(ck.id) + " " + ck.label +
                               " (shadow-git " + short_h + ", " + std::to_string(sres.file_count) + " files)";
                }
                return ck;
            }
        }
        auto ck = eng->create_checkpoint(label);
        if (msg_out) {
            *msg_out = (ck.id > 0)
                           ? ("[ckpt] #" + std::to_string(ck.id) + " " + ck.label)
                           : ("[ckpt] falha ao criar snapshot em " + ws_dir);
        }
        return ck;
    }

    bool restore_workspace_checkpoint(wh::AgentEngine* eng,
                                      uint32_t id,
                                      std::string* msg_out = nullptr) {
        if (!eng || id == 0) return false;
        const std::string& ws_dir = eng->config().workspace_dir;
        bool ok = false;
        std::string detail;
        std::lock_guard<std::mutex> lk(ckpt_mu_);
        std::string target_hash;
        auto hit = ckpt_shadow_hashes.find({ws_dir, id});
        if (hit != ckpt_shadow_hashes.end() && !hit->second.empty()) {
            target_hash = hit->second;
        } else {
            for (const auto& c : eng->ledger().checkpoints()) {
                if (c.id == id && !c.tree_sha.empty()) {
                    target_hash = c.tree_sha;
                    break;
                }
            }
        }
        if (!target_hash.empty()) {
            if (auto* tracker = get_shadow_tracker_locked(ws_dir)) {
                std::string rerr;
                auto rres = tracker->restore(target_hash, wh::storage::RestoreMode::FilesOnly, nullptr, &rerr);
                if (rres.ok) {
                    ok = true;
                    detail = " (shadow-git +" + std::to_string(rres.files_restored) +
                             "/-" + std::to_string(rres.files_removed) + " files)";
                } else if (!rerr.empty()) {
                    detail = " (" + rerr + ")";
                }
            }
        }
        if (!ok) {
            if (eng->restore_checkpoint(id)) {
                ok = true;
                detail = " (git write-tree)";
            }
        }
        if (msg_out) {
            *msg_out = ok ? ("[ckpt] restaurado #" + std::to_string(id) + detail)
                          : ("[ckpt] falha ao restaurar #" + std::to_string(id) + detail);
        }
        return ok;
    }

    void seed_file_watches(const std::string& ws_dir,
                           const std::vector<wh::tui::ExplorerEntry>& entries) {
        if (!file_tracker.is_watching_enabled() || ws_dir.empty() || ws_dir == last_watched_workspace) {
            return;
        }
        last_watched_workspace = ws_dir;
        size_t added = 0;
        constexpr size_t kMaxInitialWatches = 32u;
        constexpr uintmax_t kMaxWatchFileBytes = 256u * 1024u;
        std::error_code ec;
        for (const auto& entry : entries) {
            if (added >= kMaxInitialWatches) break;
            if (entry.is_dir) continue;
            std::filesystem::path full = std::filesystem::path(ws_dir) / entry.path;
            if (!std::filesystem::is_regular_file(full, ec) || ec) continue;
            auto sz = std::filesystem::file_size(full, ec);
            if (ec || sz > kMaxWatchFileBytes) continue;
            std::string full_str = full.string();
            if (file_tracker.get_tracked(full_str).has_value()) continue;
            std::ifstream in(full_str, std::ios::binary);
            if (!in) continue;
            std::ostringstream ss;
            ss << in.rdbuf();
            if (file_tracker.record_read(full_str, ss.str(), 0)) {
                ++added;
            }
        }
    }

    static std::string read_last_session_id(const std::string& ws_dir) {
        if (ws_dir.empty()) return {};
        std::filesystem::path p = std::filesystem::path(ws_dir) / ".mako" / "last_session.txt";
#ifdef _WIN32
        std::error_code ec;
        auto st = std::filesystem::symlink_status(p, ec);
        if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) return {};
#else
        struct stat st{};
        if (::lstat(p.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) return {};
#endif
        std::ifstream in(p, std::ios::binary);
        if (!in) return {};
        std::string line;
        if (!std::getline(in, line)) return {};
        return wh::trim_ws(line);
    }

    static void write_last_session_pointer(const std::string& ws_dir,
                                           const std::string& sid,
                                           const std::string& last_turn_id) {
        if (ws_dir.empty() || sid.empty()) return;
        std::filesystem::path dir = std::filesystem::path(ws_dir) / ".mako";
        std::filesystem::path dst = dir / "last_session.txt";
#ifdef _WIN32
        std::error_code ec;
        auto dst_st = std::filesystem::symlink_status(dir, ec);
        if (ec || std::filesystem::is_symlink(dst_st) || !std::filesystem::is_directory(dst_st)) return;
        (void)atomic_write_regular_file_bytes(dst, sid + "\n" + last_turn_id + "\n", nullptr);
#else
        struct stat st{};
        if (::lstat(dir.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return;
        if (::lstat(dst.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) return;
        std::filesystem::path tmp = dir / (".last_session.tmp." + std::to_string(::getpid()));
        ::unlink(tmp.c_str());
        int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return;
        std::string payload = sid + "\n" + last_turn_id + "\n";
        size_t off = 0;
        bool ok = true;
        while (off < payload.size()) {
            ssize_t n = ::write(fd, payload.data() + off, payload.size() - off);
            if (n < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            off += static_cast<size_t>(n);
        }
        if (::close(fd) != 0) ok = false;
        if (!ok || ::rename(tmp.c_str(), dst.c_str()) != 0) {
            ::unlink(tmp.c_str());
        }
#endif
    }

    const wh::AccountProfile* find_profile_for_preset(const std::string& /*preset*/) {
        return profile_mgr.get(profile_mgr.default_profile_id());
    }

    wh::AgentEngine* active_engine() {
        std::string pid = space_mgr.active_pane_id();
        auto it = pane_engines.find(pid);
        if (it != pane_engines.end() && it->second) return it->second.get();
        if (!pane_engines.empty()) return pane_engines.begin()->second.get();
        return nullptr;
    }

    bool active_pane_uses_local_warpgrid() {
        std::string pid = space_mgr.active_pane_id();
        auto eit = pane_engines.find(pid);
        if (eit == pane_engines.end() || !eit->second) return false;
        wh::ProfileKind pk = wh::ProfileKind::WarpGrid;
        auto pit = pane_profile_kinds.find(pid);
        if (pit != pane_profile_kinds.end()) pk = pit->second;
        return is_local_warpgrid_endpoint(eit->second->config().endpoint, pk);
    }

    void update_wg_target_for_active_pane() {
        if (auto* eng = active_engine()) {
            if (active_pane_uses_local_warpgrid()) {
                std::lock_guard<std::mutex> lk(wg_mu);
                wg_target_endpoint = eng->config().endpoint;
            }
        }
    }

    std::string format_gamification_badge_now() {
        std::lock_guard<std::mutex> lk(state_meta_mu_);
        return gamification.format_statusbar(steady_now_ms());
    }

    void append_chat_message(const std::string& pid,
                             wh::Role role,
                             const std::string& content,
                             bool mirror_to_space = true) {
        wh::Message m;
        m.role = role;
        m.content = content;
        m.timestamp_ms = steady_now_ms();
        pane_ui_messages[pid].push_back(m);
        if (pid == space_mgr.active_pane_id()) {
            app.state().messages = pane_ui_messages[pid];
        }
        if (!mirror_to_space) return;
        if (role == wh::Role::User) {
            space_mgr.append_pane_event(pid, "user", content);
        } else if (role == wh::Role::Assistant) {
            space_mgr.append_pane_event(pid, "reply", content);
        } else {
            space_mgr.append_pane_event(pid, "notice", content);
        }
    }

    void sync_engine_history_into_ui(const std::string& pid, wh::AgentEngine* eng) {
        if (!eng) return;
        const auto& hist = eng->history();
        size_t& synced = pane_synced_history_n[pid];
        auto& ui_msgs = pane_ui_messages[pid];
        if (hist.size() < synced) {
            // Compaction/handoff shrank history; keep existing UI stream and reset cursor
            synced = hist.size();
            return;
        }
        bool& had_opt = pane_has_optimistic_user[pid];
        for (size_t i = synced; i < hist.size(); ++i) {
            const auto& hm = hist[i];
            if (had_opt && hm.role == wh::Role::User) {
                had_opt = false;
                continue;
            }
            ui_msgs.push_back(hm);
        }
        synced = hist.size();
    }

    std::string spawn_terminal_pane_for_space(const std::string& sid) {
        wh::Space sp;
        if (!space_mgr.get_space(sid, sp)) return "";
        int term_n = 1;
        for (const auto& p : sp.panes) {
            if (p.agent_kind == "terminal") ++term_n;
        }
        std::string pname = (term_n == 1) ? "Term" : ("Term-" + std::to_string(term_n));
        std::string pid = space_mgr.add_pane(sid, pname, "terminal", "shell", sp.branch);
        if (pid.empty()) return "";
        terminal_pane_cwd[pid] = sp.repo_path;
        wh::Message welcome;
        welcome.role = wh::Role::Assistant;
        welcome.content = "[Terminal Shell] Diretorio: " + sp.repo_path +
                          "\nNavegue com 'cd <pasta>' — o menu lateral (FILES e PROJETOS) acompanha o diretorio!"
                          "\nComandos shell (git, ls, mkdir, make...) — 0 tokens de LLM.";
        pane_ui_messages[pid].push_back(std::move(welcome));
        return pid;
    }

    void refresh_project_candidates() {
        std::vector<wh::tui::ProjectCandidate> cands;
        cands.push_back({"Novo Terminal (navegar por cd)", wh::home_directory(), "terminal", ""});
        for (const auto& [name, path] : wh::scan_local_project_dirs()) {
            cands.push_back({name, path, "dir", ""});
        }
        if (agenfk_client.is_available()) {
            auto fk_projs = agenfk_client.list_projects();
            for (const auto& fp : fk_projs) {
                std::string p = fp.project_root.empty()
                                    ? (wh::home_directory() + "/projects/" + fp.name)
                                    : fp.project_root;
                cands.push_back({fp.name, p, "agenfk", fp.id});
            }
        }
        app.state().project_candidates = std::move(cands);
    }

    void refresh_agenfk_board() {
        auto& st = app.state();
        st.agenfk_cards.clear();
        cached_agenfk_items.clear();
        if (!agenfk_client.is_available()) {
            st.agenfk_project_name = "(agenfk CLI nao encontrado no PATH)";
            st.agenfk_project_id.clear();
            return;
        }
        std::string ws = st.workspace_dir.empty() ? cfg.workspace_dir : st.workspace_dir;
        std::string err;
        std::string proj_id = agenfk_client.current_project(ws, &err);
        if (proj_id.empty()) {
            auto projs = agenfk_client.list_projects();
            std::string ws_name = space_display_name(ws);
            for (const auto& fp : projs) {
                if (fp.project_root == ws || fp.name == ws_name) {
                    proj_id = fp.id;
                    st.agenfk_project_name = fp.name;
                    break;
                }
            }
            if (proj_id.empty()) {
                st.agenfk_project_id.clear();
                st.agenfk_project_name = ws_name + " (nao vinculado ao AgenFK — rode `agenfk init`)";
                return;
            }
        } else {
            st.agenfk_project_name = space_display_name(ws);
        }
        st.agenfk_project_id = proj_id;
        auto items = agenfk_client.list_items(proj_id, true, &err);
        if (items.empty()) {
            items = agenfk_client.list_items(proj_id, false, &err);
        }
        cached_agenfk_items = items;
        for (const auto& it : items) {
            st.agenfk_cards.push_back({it.id, it.short_id, it.type, it.title, it.status, it.branch_name});
        }
    }

    void apply_profile_to_pane(const std::string& pid, const wh::AccountProfile& prof) {
        auto it = pane_engines.find(pid);
        if (it == pane_engines.end() || !it->second) return;
        profile_mgr.bind_pane(pid, prof.id);
        pane_profile_kinds[pid] = prof.kind;
        it->second->config() = wh::apply_profile_to_config(it->second->config(), prof);
        it->second->set_execution_mode(current_exec_mode);
        auto bplan = it->second->apply_model_token_budget(prof.ctx_hard_limit, prof.ctx_effective_limit);
        if (!opts.mock_mode) {
            it->second->set_provider(wh::create_provider_for_profile(prof));
        }
        const wh::BillingMode bm =
            (prof.kind == wh::ProfileKind::WarpGrid || prof.kind == wh::ProfileKind::Mock)
                ? wh::BillingMode::LocalFree
                : wh::BillingMode::PayPerTokenApi;
        it->second->cockpit().set_profile_info(
            prof.id,
            prof.label.empty() ? prof.id : prof.label,
            bm,
            "",
            wh::profile_kind_name(prof.kind),
            it->second->config().model_name);
        space_mgr.mutate_pane(pid, [&](wh::PaneSession& ps) {
            ps.agent_kind = wh::profile_kind_name(prof.kind);
            ps.model_name = it->second->config().model_name;
        });
        update_wg_target_for_active_pane();
        app.state().terminal_logs.push_back(
            "[profile] " + pid + " -> " + prof.label + " (" + it->second->config().model_name +
            ", ctx " + std::to_string(bplan.hard_ctx / 1024u) + "K / sweet " +
            std::to_string(bplan.effective_ctx / 1024u) + "K)");
    }

    bool restore_session_into_pane(const std::string& pid,
                                   const std::string& raw_target,
                                   bool is_startup,
                                   std::string* out_note = nullptr) {
        auto eit = pane_engines.find(pid);
        if (eit == pane_engines.end() || !eit->second) return false;
        wh::AgentEngine* eng = eit->second.get();
        if (!mako_store.is_open()) return false;

        const std::string canon_ws = canonical_ws_path(eng->config().workspace_dir);
        std::string target = wh::trim_ws(raw_target);
        const bool is_implicit_latest = (target.empty() || target == "last" || target == "latest");

        if (is_implicit_latest) {
            target.clear();
            // H9: Strictly workspace-scoped implicit resume lookup — NEVER fall back to
            // __mako_meta__:global or cross-workspace latest_handoff()!
            std::string cur_sid;
            {
                std::lock_guard<std::mutex> mlk(state_meta_mu_);
                cur_sid = store_session_id;
            }
            auto meta_turns = read_store_session_turns(mako_store, tui_workspace_meta_key(canon_ws));
            for (auto it = meta_turns.rbegin(); it != meta_turns.rend(); ++it) {
                if (!it->content.empty() && it->content != cur_sid) {
                    target = it->content;
                    break;
                }
            }
            if (target.empty()) {
                auto leg_turns = read_store_session_turns(mako_store, tui_legacy_workspace_meta_key(canon_ws));
                for (auto it = leg_turns.rbegin(); it != leg_turns.rend(); ++it) {
                    if (!it->content.empty() && it->content != cur_sid) {
                        target = it->content;
                        break;
                    }
                }
            }
            if (target.empty() && mako_store_ws == canon_ws) {
                std::lock_guard<std::mutex> mlk(state_meta_mu_);
                if (!previous_store_session_id.empty() && previous_store_session_id != store_session_id) {
                    target = previous_store_session_id;
                }
            }
            if (target.empty()) {
                std::string disk_sid = read_last_session_id(canon_ws);
                if (!disk_sid.empty() && disk_sid != cur_sid) {
                    target = std::move(disk_sid);
                }
            }
        }

        if (target.empty()) {
            return false;
        }

        std::vector<wh::storage::TurnRecord> turns = read_store_session_turns(mako_store, target, 500u);
        if (turns.empty() && !is_implicit_latest) {
            turns = mako_store.get_branch_path(target);
        }
        if (turns.empty()) {
            return false;
        }

        const std::string resumed_sid = turns.back().session_id;
        const std::string resumed_tip = turns.back().id;
        {
            std::lock_guard<std::mutex> mlk(state_meta_mu_);
            store_session_id   = resumed_sid;
            store_last_turn_id = resumed_tip;
        }

        auto& ui_msgs = pane_ui_messages[pid];
        ui_msgs.clear();
        std::vector<wh::Message> restored_llm_msgs;
        restored_llm_msgs.reserve(turns.size());
        for (const auto& tr : turns) {
            wh::Message m;
            if (tr.role == "user")           m.role = wh::Role::User;
            else if (tr.role == "tool")      m.role = wh::Role::Tool;
            else if (tr.role == "system")    m.role = wh::Role::System;
            else                             m.role = wh::Role::Assistant;
            m.content      = tr.content;
            m.token_count  = static_cast<uint32_t>(std::max<int64_t>(0, tr.token_count));
            m.timestamp_ms = tr.created_ms;
            if (tr.role == "user" || tr.role == "assistant") {
                restored_llm_msgs.push_back(m);
            }
            ui_msgs.push_back(std::move(m));
        }

        // H8: Restore prior User/Assistant turns into AgentEngine history_ so the LLM actually
        // receives the restored conversation on the very next turn!
        eng->restore_history(restored_llm_msgs);
        pane_synced_history_n[pid]    = eng->history().size();
        pane_has_optimistic_user[pid] = false;
        space_mgr.update_pane_cockpit(pid, eng->cockpit().snapshot());

        std::string note = "[resume] Sessao " + resumed_sid + " restaurada (" +
                           std::to_string(turns.size()) + " turns de .mako/mako.db)";
        append_chat_message(pid, wh::Role::Assistant, note, /*mirror_to_space=*/false);
        app.state().status_flash = note;
        app.state().terminal_logs.push_back(note);
        if (!is_startup) {
            sync_state();
        }
        if (out_note) *out_note = note;
        return true;
    }

    std::string spawn_pane_for_space(const std::string& sid,
                                     const std::string& label_override = "",
                                     const std::string& explicit_profile = "") {
        wh::Space sp;
        if (!space_mgr.get_space(sid, sp)) return "";

        // H10: Apply identical CLI/config/profile precedence via resolve_cli_execution_target()
        // so --profile X --model Y, --endpoint, --config, and local model lock work in TUI too!
        CliOptions pane_opts = opts;
        if (!explicit_profile.empty()) {
            pane_opts.profile_arg      = explicit_profile;
            pane_opts.explicit_profile = true;
            if (explicit_profile != opts.profile_arg) {
                pane_opts.explicit_model    = false;
                pane_opts.model_name.clear();
                pane_opts.explicit_endpoint = false;
                pane_opts.endpoint.clear();
            }
        } else {
            const std::string space_prof = profile_mgr.bound_profile_for_space(sid);
            if (!space_prof.empty() && !opts.explicit_profile && !opts.explicit_endpoint && !opts.explicit_config) {
                pane_opts.profile_arg      = space_prof;
                pane_opts.explicit_profile = true;
            }
        }

        wh::HarnessConfig base_cfg = cfg;
        base_cfg.workspace_dir     = sp.repo_path;
        auto target = resolve_cli_execution_target(pane_opts, base_cfg, profile_mgr);

        wh::HarnessConfig pcfg = std::move(target.cfg);
        pcfg.workspace_dir     = sp.repo_path;
        pcfg.execution_mode    = current_exec_mode;

        std::shared_ptr<wh::LlmProvider> prov;
        wh::ProfileKind eff_kind = wh::ProfileKind::WarpGrid;
        if (opts.mock_mode) {
            prov     = nullptr;
            eff_kind = wh::ProfileKind::Mock;
        } else {
            prov = std::move(target.provider);
            if (target.used_profile) {
                if (const auto* rp = profile_mgr.get(target.profile_id)) {
                    eff_kind = rp->kind;
                }
            } else if (pcfg.provider == "openai" || pcfg.provider == "openai-compat") {
                eff_kind = wh::ProfileKind::OpenAICompat;
            } else {
                eff_kind = wh::ProfileKind::WarpGrid;
            }
        }

        auto eng = std::make_unique<wh::AgentEngine>(pcfg, prov);
        eng->cockpit().update_machine_health(wh::sample_machine_health());
        eng->set_execution_mode(current_exec_mode);
        eng->set_max_tool_rounds(pcfg.max_tool_rounds);
        eng->hooks().set_trust_store(&trusted_hooks);
        if (pcfg.security_mode == wh::SecurityMode::SafeMode) {
            eng->hooks().set_block_all_repo_hooks(true);
        }
        eng->apply_model_token_budget(target.hard_ctx_override, target.eff_ctx_override);
        if (!target.profile_id.empty()) {
            eng->cockpit().set_profile_info(target.profile_id, target.profile_label);
        }
        if (!opts.trace_path.empty()) {
            eng->trace_exporter().enable(opts.trace_path);
        }
        if (!opts.mock_mode && is_local_warpgrid_endpoint(pcfg.endpoint, eff_kind)) {
            eng->poll_warpgrid_status(false);
        }
        auto gs = eng->ledger().capture_git_state();
        std::string branch = gs.is_git_repo ? gs.branch : sp.branch;
        std::string pname = label_override;
        if (pname.empty()) {
            switch (eff_kind) {
                case wh::ProfileKind::ClaudeCli:      pname = "Claude"; break;
                case wh::ProfileKind::CodexCli:       pname = "Codex";  break;
                case wh::ProfileKind::AgyCli:         pname = "Gemini"; break;
                case wh::ProfileKind::GoogleAIStudio: pname = "AIStudio"; break;
                case wh::ProfileKind::OpenRouter:     pname = "OpenRouter"; break;
                case wh::ProfileKind::DeepInfra:      pname = "DeepInfra"; break;
                default:                              pname = "Local";  break;
            }
            int dup = 0;
            for (const auto& existing : sp.panes) {
                if (existing.name == pname || existing.name.rfind(pname + "-", 0) == 0) ++dup;
            }
            if (dup > 0) pname += "-" + std::to_string(dup + 1);
        }
        std::string pid = space_mgr.add_pane(sid, pname, wh::profile_kind_name(eff_kind), eng->config().model_name, branch);
        if (pid.empty()) return "";
        if (target.used_profile && !target.profile_id.empty()) {
            profile_mgr.bind_pane(pid, target.profile_id);
        }
        pane_profile_kinds[pid] = eff_kind;
        space_mgr.update_pane_cockpit(pid, eng->cockpit().snapshot());

        wh::AgentEngine* eng_ptr = eng.get();
        pane_engines[pid] = std::move(eng);

        // H8: Honor `mako --resume [id]` on TUI startup (restore into BOTH engine history & UI messages).
        bool restored_from_cli_resume = false;
        if (!opts.demo_mode && opts.has_resume && !startup_resume_done_) {
            startup_resume_done_ = true;
            restored_from_cli_resume = restore_session_into_pane(pid, opts.resume_session_id, /*is_startup=*/true);
            if (!restored_from_cli_resume) {
                const std::string miss = "[resume] No previous session found for this workspace; starting fresh.";
                app.state().terminal_logs.push_back(miss);
                std::fprintf(stderr, "%s\n", miss.c_str());
            }
        }

        // P0 Group D: Auto-pickup latest N2 handoff on pane/session startup (keeps Zone 1 frozen prefix intact)
        if (!opts.demo_mode && !restored_from_cli_resume) {
            auto pk = eng_ptr->auto_pickup_latest_handoff(/*inject_into_history=*/true);
            if (pk.found) {
                pane_synced_history_n[pid] = eng_ptr->history().size();
                std::string fname = std::filesystem::path(pk.handoff_file).filename().string();
                if (fname.empty()) fname = pk.handoff_file;
                std::string note = "[pickup] Contexto restaurado do ultimo handoff: " + fname +
                                   " (~" + std::to_string(pk.est_tokens) + " tok" +
                                   (pk.drift_summary.empty() ? "" : (" · " + pk.drift_summary)) + ")";
                append_chat_message(pid, wh::Role::Assistant, note, /*mirror_to_space=*/false);
                app.state().terminal_logs.push_back(note);
                space_mgr.update_pane_cockpit(pid, eng_ptr->cockpit().snapshot());
            }
        }

        return pid;
    }

    void init_spaces_and_panes() {
        for (size_t idx = 0; idx < launch_spaces.size(); ++idx) {
            const auto& ls = launch_spaces[idx];
            wh::GroundTruthLedger tmp_ledger;
            (void)tmp_ledger.open(ls.path, cfg.harness_dir);
            auto gs = tmp_ledger.capture_git_state();
            std::string branch = gs.is_git_repo ? gs.branch : "no-git";
            std::string sid = space_mgr.add_space(ls.name, ls.path, branch, ls.expanded);
            if (!ls.profile_id.empty()) {
                profile_mgr.bind_space(sid, ls.profile_id);
            }
            space_mgr.set_space_git_counts(sid,
                                           static_cast<int>(gs.modified_files.size()),
                                           static_cast<int>(gs.added_files.size()),
                                           branch);
            std::string pid = spawn_pane_for_space(sid, "", ls.profile_id);
            if (idx == 1 && !pid.empty()) {
                space_mgr.select_secondary_pane(pid);
            }
        }
    }

    std::string resolve_collie_socket_path() const {
#ifdef _WIN32
        return {};
#else
        if (!cfg.collie_socket_path.empty()) {
            return wh::expand_user_path(cfg.collie_socket_path);
        }
        if (const char* env_sock = std::getenv("COLLIE_DURABLE_SOCKET"); env_sock && env_sock[0] != '\0') {
            return wh::expand_user_path(env_sock);
        }
        if (const char* xdg_rt = std::getenv("XDG_RUNTIME_DIR"); xdg_rt && xdg_rt[0] != '\0') {
            std::string base(xdg_rt);
            while (base.size() > 1 && base.back() == '/') base.pop_back();
            return base + "/mako/collie.sock";
        }
        std::string uid_dir = "/run/user/" + std::to_string(::geteuid()) + "/mako";
        std::error_code ec;
        if (std::filesystem::is_directory(uid_dir, ec) && !ec) {
            return uid_dir + "/collie.sock";
        }
        return wh::default_collie_socket_path();
#endif
    }

    bool should_enable_collie() const {
#ifdef _WIN32
        return false;
#else
        if (opts.collie_force_disable) return false;
        if (cfg.collie_enabled || opts.collie_force_enable ||
            !cfg.collie_socket_path.empty() || !cfg.collie_http_bind.empty()) {
            return true;
        }
        if (const char* auto_env = std::getenv("MAKO_COLLIE_AUTO"); auto_env && auto_env[0] != '\0') {
            std::string v = lower_copy(auto_env);
            if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
            if (v == "0" || v == "false" || v == "no" || v == "off") return false;
        }
        // Avoid grabbing the host's live Collie socket during mock/demo/snapshot runs unless explicitly requested.
        if (opts.mock_mode || opts.demo_mode || opts.snapshot_mode) return false;

        std::error_code ec;
        if (const char* xdg_rt = std::getenv("XDG_RUNTIME_DIR"); xdg_rt && xdg_rt[0] != '\0') {
            std::string rt_dir = std::string(xdg_rt) + "/mako";
            if (std::filesystem::is_directory(rt_dir, ec) && !ec) return true;
        }
        std::string uid_dir = "/run/user/" + std::to_string(::geteuid()) + "/mako";
        if (std::filesystem::is_directory(uid_dir, ec) && !ec) return true;
        return !find_collie_binary().empty();
#endif
    }

    std::string format_warpgrid_status_text(const wh::warpgrid::WarpGridSnapshot& snap,
                                            const wh::warpgrid::AdvisorActions& actions,
                                            const std::string& ep) const {
        const std::string dash_url = build_warpgrid_dashboard_url(ep);
        char buf[1024];
        if (snap.online) {
            std::snprintf(
                buf, sizeof(buf),
                "WarpGrid ONLINE (%s%s%s%s%s)\n"
                "  Decode: %.1f tok/s | Prefill: %.1f tok/s | TTFT p50: %.0f ms (p95: %.0f ms)\n"
                "  Tokens: Prefill %llu | Decode %llu | Cache %llu (%.1f%%) | Total %llu\n"
                "  Ult Req: Prompt %llu (cache %llu) | Decode %llu | Reqs: %llu/%u ativo (%llu tot, %llu err)\n"
                "  VRAM: %llu MiB | Temp: %.0f°C | KV Cache: %.1f%% (%llu/%llu blk)\n"
                "  Advisor: %s\n"
                "  Dashboard: %s",
                ep.c_str(),
                snap.model_name.empty() ? "" : " · ",
                snap.model_name.c_str(),
                snap.tc_dtype.empty() ? "" : " · ",
                snap.tc_dtype.c_str(),
                static_cast<double>(snap.decode_tps),
                static_cast<double>(snap.prefill_tps),
                static_cast<double>(snap.ttft_ms_p50),
                static_cast<double>(snap.ttft_ms_p95),
                static_cast<unsigned long long>(snap.prompt_tokens_total),
                static_cast<unsigned long long>(snap.generated_tokens_total),
                static_cast<unsigned long long>(snap.cached_tokens_total),
                static_cast<double>(snap.prefix_cache_hit_rate * 100.0f),
                static_cast<unsigned long long>(snap.total_tokens()),
                static_cast<unsigned long long>(snap.last_prompt_tokens),
                static_cast<unsigned long long>(snap.last_cached_tokens),
                static_cast<unsigned long long>(snap.last_completion_tokens),
                static_cast<unsigned long long>(snap.requests_active),
                snap.max_slots > 0 ? snap.max_slots : 1u,
                static_cast<unsigned long long>(snap.requests_total),
                static_cast<unsigned long long>(snap.requests_error),
                static_cast<unsigned long long>(snap.vram_used_mib),
                static_cast<double>(snap.gpu_temp_c),
                static_cast<double>(snap.kv_usage_pct()),
                static_cast<unsigned long long>(snap.kv_blocks_used),
                static_cast<unsigned long long>(snap.kv_blocks_total),
                actions.is_noop() ? "OK (nominal)" : actions.reason.c_str(),
                dash_url.empty() ? "(n/a)" : dash_url.c_str());
        } else {
            std::snprintf(
                buf, sizeof(buf),
                "WarpGrid OFFLINE (%s)\n"
                "  Dashboard: %s",
                ep.empty() ? "(sem endpoint)" : ep.c_str(),
                dash_url.empty() ? "(n/a)" : dash_url.c_str());
        }
        return std::string(buf);
    }

    void enrich_cockpit_snapshot(wh::CockpitSnapshot& snap,
                                 const std::string& ws_dir,
                                 const std::string& branch,
                                 const std::string& git_remote,
                                 const std::string& endpoint,
                                 wh::ProfileKind pk) {
        wh::AgentExecutionMode mode_copy = wh::AgentExecutionMode::Manual;
        {
            std::lock_guard<std::mutex> mlk(state_meta_mu_);
            mode_copy = current_exec_mode;
        }
        snap.approval_mode       = wh::execution_mode_name(mode_copy);
        snap.cwd                 = ws_dir;
        snap.git_branch          = branch;
        snap.git_remote          = git_remote;
        snap.collie_listening    = collie_server.running() || collie_external_active;
        snap.collie_phone_active = collie_server.is_phone_active();
        snap.collie_socket_path  = collie_bound_desc;

        const bool local_wg = is_local_warpgrid_endpoint(endpoint, pk) ||
                              (pk == wh::ProfileKind::WarpGrid && is_lan_or_local_http_endpoint(endpoint));
        const bool show_dash =
            local_wg ||
            ((pk == wh::ProfileKind::Mock || pk == wh::ProfileKind::OpenAICompat) &&
             is_lan_or_local_http_endpoint(endpoint));
        if (show_dash) {
            snap.dashboard_url = build_warpgrid_dashboard_url(endpoint);
        } else {
            snap.dashboard_url.clear();
        }

        if (local_wg) {
            std::lock_guard<std::mutex> lk(wg_mu);
            if (wg_cached_snap.online) {
                snap.warpgrid_connected = true;
                if (snap.backend_name.empty()) {
                    snap.backend_name = wg_cached_snap.tc_dtype.empty()
                                            ? "warpgrid"
                                            : ("warpgrid/" + wg_cached_snap.tc_dtype);
                }
                snap.kv_blocks_used  = static_cast<uint32_t>(wg_cached_snap.kv_blocks_used);
                snap.kv_blocks_total = static_cast<uint32_t>(wg_cached_snap.kv_blocks_total);
                snap.kv_usage_pct    = wg_cached_snap.kv_usage_pct();
                snap.vram_used_mib   = wg_cached_snap.vram_used_mib;
                snap.gpu_temp_c      = wg_cached_snap.gpu_temp_c;
                snap.ttft_ms_p50     = wg_cached_snap.ttft_ms_p50;
                if (wg_cached_snap.decode_tps > 0.05f) {
                    snap.decode_tok_s = wg_cached_snap.decode_tps;
                }
                if (wg_cached_snap.prefix_cache_hit_rate > 0.0f) {
                    snap.cache_hit_pct = wg_cached_snap.prefix_cache_hit_rate * 100.0f;
                }
                if (wg_cached_snap.nvme_reads > 0) {
                    snap.ssd_cache_enabled = true;
                }
            }
        }
    }

    void init_collie() {
        if (!should_enable_collie()) return;
        wh::CollieSpaceHooks chooks;
        chooks.on_remote_send = [this](const std::string& pid, const std::string& text) {
            std::lock_guard<std::mutex> lk(remote_mu);
            remote_prompts.emplace_back(pid, text);
        };
        chooks.on_remote_answer = [this](const std::string& pid, const std::string& ask_id, const std::string& answer) {
            const wh::ApprovalDecision dec = parse_remote_approval_answer(answer);
            bool woke = false;
            {
                std::lock_guard<std::mutex> lk(turn_mu_);
                if (shared_turn_.approval_pending &&
                    (shared_turn_.pending_approval_ask_id == ask_id ||
                     shared_turn_.pending_approval_pane_id == pid)) {
                    shared_turn_.pending_approval_decision  = dec;
                    shared_turn_.approval_resolved          = true;
                    shared_turn_.approval_pending           = false;
                    shared_turn_.approval_resolved_remotely = true;
                    shared_turn_.pending_approval_ask_id.clear();
                    shared_turn_.phase                      = "tool";
                    shared_turn_.pending_logs.push_back(
                        "[collie] aprovacao respondida no celular: " + answer);
                    woke = true;
                }
            }
            if (woke) {
                approval_cv_.notify_all();
            }
        };
        chooks.on_remote_abort = [this](const std::string& pid) {
            turn_cancel_.store(true, std::memory_order_release);
            std::string ask_id;
            std::string ask_pid;
            {
                std::lock_guard<std::mutex> lk(turn_mu_);
                if (shared_turn_.approval_pending) {
                    shared_turn_.pending_approval_decision  = wh::ApprovalDecision::Deny;
                    shared_turn_.approval_resolved          = true;
                    shared_turn_.approval_pending           = false;
                    shared_turn_.approval_resolved_remotely = true;
                    ask_id  = std::move(shared_turn_.pending_approval_ask_id);
                    ask_pid = std::move(shared_turn_.pending_approval_pane_id);
                }
                shared_turn_.pending_logs.push_back("[collie] abort solicitado do celular (" + pid + ")");
            }
            approval_cv_.notify_all();
            if (!ask_id.empty() && !ask_pid.empty()) {
                (void)space_mgr.answer_pane_ask(ask_pid, ask_id, "Abortado");
            }
            emit_collie_beacon_async("done", "remote-abort", store_session_id, cfg.workspace_dir);
        };
        chooks.on_remote_action = [this](const std::string& pid, const std::string& action_id, std::string& note) -> bool {
            if (action_id == "cycle_mode") {
                // H7: Never escalate to AUTO remotely unless --auto-approve was explicitly passed at launch.
                int next_mode = 1;
                {
                    std::lock_guard<std::mutex> mlk(state_meta_mu_);
                    if (opts.auto_approve) {
                        next_mode = (static_cast<int>(current_exec_mode) + 1) % 3;
                    } else {
                        next_mode = (current_exec_mode == wh::AgentExecutionMode::Plan) ? 1 : 0;
                    }
                    current_exec_mode = static_cast<wh::AgentExecutionMode>(next_mode);
                }
                const auto next_m = static_cast<wh::AgentExecutionMode>(next_mode);
                const std::string mode_str(wh::execution_mode_name(next_m));
                for (auto& [epid, eng] : pane_engines) {
                    if (eng) eng->set_execution_mode(next_m);
                }
                space_mgr.mutate_pane(pid, [&](wh::PaneSession& ps) {
                    ps.cockpit.approval_mode = mode_str;
                });
                remote_mode_request_.store(next_mode, std::memory_order_release);
                note = "Modo alterado -> [" + mode_str + "]";
                return true;
            }
            if (action_id == "warpgrid_status") {
                wh::warpgrid::WarpGridSnapshot snap_copy;
                wh::warpgrid::AdvisorActions   act_copy;
                std::string                    ep_copy;
                {
                    std::lock_guard<std::mutex> lk(wg_mu);
                    snap_copy = wg_cached_snap;
                    act_copy  = wg_cached_actions;
                    ep_copy   = wg_target_endpoint;
                }
                if (ep_copy.empty()) {
                    auto it = pane_engines.find(pid);
                    ep_copy = (it != pane_engines.end() && it->second)
                                  ? it->second->config().endpoint
                                  : cfg.endpoint;
                }
                note = format_warpgrid_status_text(snap_copy, act_copy, ep_copy);
                return true;
            }
            auto it = pane_engines.find(pid);
            if (it == pane_engines.end() || !it->second) return false;
            if (action_id == "handoff") {
                auto pkt = it->second->trigger_handoff();
                note = "Compactacao seamless #" + std::to_string(pkt.seq) + " (" +
                       std::to_string(pkt.prev_ctx_tokens) + " -> " +
                       std::to_string(pkt.new_ctx_tokens) + " tok)";
                space_mgr.update_pane_cockpit(pid, it->second->cockpit().snapshot());
                return true;
            }
            if (action_id == "checkpoint") {
                auto ck = it->second->create_checkpoint("collie-mobile");
                note = "Checkpoint #" + std::to_string(ck.id);
                return true;
            }
            if (action_id == "repo_map") {
                auto rm = wh::build_compact_repo_map(it->second->config().workspace_dir, 40, 2800);
                note = "## Repo Map (" + std::to_string(rm.files_scanned) + " arquivos, " +
                       std::to_string(rm.symbols_extracted) + " simbolos, ~" +
                       std::to_string(rm.est_tokens) + " tok)\n```\n" + rm.text + "```";
                return true;
            }
            if (action_id == "switch_profile") {
                std::string cur_prof = it->second->cockpit().snapshot().active_profile_id;
                std::string next_id  = profile_mgr.cycle_profile_id(cur_prof);
                const wh::AccountProfile* np = profile_mgr.get(next_id);
                if (!np) return false;
                apply_profile_to_pane(pid, *np);
                space_mgr.update_pane_cockpit(pid, it->second->cockpit().snapshot());
                note = "Conta alterada -> " + np->label + " (" + it->second->config().model_name + ")";
                return true;
            }
            return false;
        };

        auto adapter = wh::make_collie_space_adapter(space_mgr, "mako", std::move(chooks));
        std::string cerr;
        bool started = false;
        if (!cfg.collie_http_bind.empty()) {
            std::string h;
            int p = 0;
            if (parse_host_port(cfg.collie_http_bind, h, p)) {
                started = collie_server.start_http(h, p, cfg.collie_bearer_token, std::move(adapter), cerr);
                if (started) collie_bound_desc = h + ":" + std::to_string(collie_server.bound_port());
            } else {
                cerr = "invalid --collie-http format (expected host:port)";
            }
        } else {
            std::string sock = resolve_collie_socket_path();
            if (is_unix_socket_live(sock)) {
                collie_external_active = true;
                collie_bound_desc      = sock;
                app.state().terminal_logs.push_back(
                    "[collie] ativo via servico (" + sock + ")");
                return;
            }
            started = collie_server.start_unix(sock, std::move(adapter), cerr);
            if (started) collie_bound_desc = sock;
        }
        if (started) {
            collie_server.set_ready(true);
            app.state().terminal_logs.push_back("[collie] durable-wire v1 ativo em " + collie_bound_desc);
        } else {
            std::fprintf(stderr, "[collie] failed to start: %s\n", cerr.c_str());
        }
    }

    static bool probe_endpoint_tcp_fast(const std::string& endpoint, int timeout_ms, std::string& host_port_out) {
        host_port_out.clear();
        if (endpoint.empty()) return false;
        std::string s = endpoint;
        size_t pos = s.find("://");
        if (pos != std::string::npos) s = s.substr(pos + 3);
        size_t slash = s.find('/');
        if (slash != std::string::npos) s = s.substr(0, slash);
        size_t colon = s.rfind(':');
        std::string host = (colon != std::string::npos) ? s.substr(0, colon) : s;
        int port = 80;
        if (colon != std::string::npos) {
            try { port = std::stoi(s.substr(colon + 1)); } catch (...) { return false; }
        }
        if (host.empty() || port <= 0 || port > 65535) return false;
        if (host != "127.0.0.1" && host != "localhost" && host != "::1") return false;
        host_port_out = host + ":" + std::to_string(port);
#ifdef _WIN32
        auto resp = wh::http_get("http://127.0.0.1:" + std::to_string(port) + "/status", std::max(80, timeout_ms));
        return resp.status_code > 0;
#else
        int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) return false;
        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port   = htons(static_cast<uint16_t>(port));
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
        bool ok = false;
        if (rc == 0) {
            ok = true;
        } else if (errno == EINPROGRESS) {
            struct pollfd pfd{};
            pfd.fd     = fd;
            pfd.events = POLLOUT;
            if (::poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLOUT)) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                    ok = true;
                }
            }
        }
        ::close(fd);
        return ok;
#endif
    }

    void refresh_local_profile_readiness() {
        auto denv = wh::make_default_discovery_env(
            app.state().workspace_dir.empty() ? cfg.workspace_dir : app.state().workspace_dir);
        const wh::LiveWarpGridInfo live_wg = opts.mock_mode ? wh::LiveWarpGridInfo{} : wh::discover_live_warpgrid(denv);

        auto profs = profile_mgr.list();
        for (auto p : profs) {
            if (p.kind != wh::ProfileKind::WarpGrid &&
                !(p.kind == wh::ProfileKind::OpenAICompat && is_loopback_endpoint_url(p.endpoint))) {
                continue;
            }
            std::string ep = p.endpoint.empty() ? live_wg.endpoint : p.endpoint;
            std::string hp;
            bool up = probe_endpoint_tcp_fast(ep, 80, hp);

            // Auto-rebind offline WarpGrid profile to the live WarpGrid instance on any local port!
            if (!up && p.kind == wh::ProfileKind::WarpGrid && live_wg.online && !opts.explicit_endpoint) {
                p.endpoint = live_wg.endpoint;
                ep         = live_wg.endpoint;
                hp         = live_wg.host + ":" + std::to_string(live_wg.port);
                up         = true;
            }
            if (up && p.kind == wh::ProfileKind::WarpGrid && !live_wg.model.empty()) {
                p.model = live_wg.model;
            }

            p.detected_ready = up;
            if (!hp.empty()) {
                size_t col = hp.rfind(':');
                std::string port_sfx = (col != std::string::npos) ? hp.substr(col) : (":" + hp);
                p.status_hint = up ? ("Ativo " + port_sfx)
                                   : ("Offline " + port_sfx);
            }
            profile_mgr.add_or_update(p);
        }

        // If the active pane is targeting an offline WarpGrid endpoint while a live WarpGrid is running,
        // seamlessly rebind the active engine + Cockpit telemetry poller to the live WarpGrid!
        if (live_wg.online && !opts.mock_mode && !opts.explicit_endpoint) {
            const std::string pid = space_mgr.active_pane_id();
            auto eit = pane_engines.find(pid);
            if (eit != pane_engines.end() && eit->second) {
                auto pkit = pane_profile_kinds.find(pid);
                if (pkit != pane_profile_kinds.end() && pkit->second == wh::ProfileKind::WarpGrid) {
                    std::string cur_hp;
                    if (!probe_endpoint_tcp_fast(eit->second->config().endpoint, 60, cur_hp)) {
                        const std::string active_pid_prof = eit->second->cockpit().snapshot().active_profile_id;
                        if (const auto* np = profile_mgr.get(active_pid_prof.empty()
                                                                 ? profile_mgr.default_profile_id()
                                                                 : active_pid_prof)) {
                            apply_profile_to_pane(pid, *np);
                        }
                    }
                }
            }
        }
    }

    std::map<std::string, std::string> mcp_last_errors_;
    std::string                        last_explorer_ws_;

    void apply_explorer_scan_collapsed_default(wh::tui::WorkbenchState& st,
                                               const std::string& ws_dir,
                                               std::vector<wh::tui::ExplorerEntry> scanned) {
        const bool ws_changed = (ws_dir != last_explorer_ws_);
        if (ws_changed) {
            last_explorer_ws_ = ws_dir;
            st.collapsed_dirs.clear();
            for (auto& e : scanned) {
                if (e.is_dir && e.path != "..") {
                    std::string norm = wh::tui::normalize_dir_path(e.path);
                    st.collapsed_dirs.insert(norm);
                    e.expanded = false;
                }
            }
        } else {
            for (auto& e : scanned) {
                if (e.is_dir && e.path != "..") {
                    std::string norm = wh::tui::normalize_dir_path(e.path);
                    e.expanded = (st.collapsed_dirs.count(norm) == 0);
                }
            }
        }
        st.files = std::move(scanned);
    }

    void sync_mcp_runtime_status_into_integrations() {
        wh::AgentEngine* eng = active_engine();
        wh::McpRuntimeManager* mcp_mgr = eng ? eng->tools().mcp_manager() : nullptr;
        if (!mcp_mgr) return;
        const auto all_tools = mcp_mgr->all_discovered_tools();
        for (auto& ig : app.state().integrations) {
            if (ig.kind != "mcp") continue;
            const bool conn = mcp_mgr->is_connected(ig.name);
            ig.enabled   = true;
            ig.connected = conn;
            if (conn) {
                size_t cnt = 0;
                for (const auto& t : all_tools) {
                    if (t.server == ig.name) ++cnt;
                }
                ig.status_text = "ativo (" + std::to_string(cnt) + " tools)";
                mcp_last_errors_.erase(ig.name);
            } else if (auto eit = mcp_last_errors_.find(ig.name); eit != mcp_last_errors_.end()) {
                ig.status_text = "erro ([h] ajuda IA)";
            } else {
                ig.status_text = ig.enabled ? "pronto" : "desativado";
            }
        }
    }

    void connect_or_toggle_mcp_server(const std::string& id_or_name) {
        std::string sname = id_or_name;
        if (sname.rfind("mcp:", 0) == 0) sname = sname.substr(4);
        wh::AgentEngine* eng = active_engine();
        wh::McpRuntimeManager* mcp_mgr = eng ? eng->tools().mcp_manager() : nullptr;
        if (!mcp_mgr) {
            app.state().status_flash = "MCP runtime indisponivel na pane ativa";
            return;
        }
        if (mcp_mgr->is_connected(sname)) {
            mcp_mgr->disconnect_server(sname);
            mcp_last_errors_.erase(sname);
            sync_mcp_runtime_status_into_integrations();
            app.state().status_flash = "Desconectado MCP: " + sname;
            app.state().terminal_logs.push_back("[mcp] desconectado: " + sname);
            sync_state();
            return;
        }
        // User explicitly clicked/pressed Enter -> grant trust if repo-local
        (void)mcp_mgr->set_server_trusted(sname, true);
        std::string merr;
        const bool ok = mcp_mgr->connect_server(sname, 5000, &merr);
        if (ok) {
            size_t cnt = 0;
            for (const auto& t : mcp_mgr->all_discovered_tools()) {
                if (t.server == sname) ++cnt;
            }
            mcp_last_errors_.erase(sname);
            sync_mcp_runtime_status_into_integrations();
            std::string msg = "✓ MCP '" + sname + "' conectado (" + std::to_string(cnt) + " tools prontas!)";
            app.state().status_flash = msg;
            app.state().terminal_logs.push_back("[mcp] " + msg);
        } else {
            if (merr.empty()) merr = "falha de conexao ou autenticacao necessaria";
            mcp_last_errors_[sname] = merr;
            sync_mcp_runtime_status_into_integrations();
            std::string short_err = merr.size() > 72 ? (merr.substr(0, 72) + "...") : merr;
            app.state().status_flash = "Falha em " + sname + " ([h] IA ajudar): " + short_err;
            app.state().terminal_logs.push_back("[mcp] falha ao conectar '" + sname + "': " + merr);
        }
        sync_state();
    }

    void refresh_integrations() {
        refresh_local_profile_readiness();
        auto denv = wh::make_default_discovery_env(
            app.state().workspace_dir.empty() ? cfg.workspace_dir : app.state().workspace_dir);
        app.state().integrations = wh::discover_integrations(
            denv, collie_server.running() || collie_external_active, collie_bound_desc);
        sync_mcp_runtime_status_into_integrations();
    }

    void refresh_agentcenter_on_demand() {
        if (!app.state().layout.agentcenter_open) return;
        wh::MachineHealth mh = wh::sample_machine_health();
        if (wh::AgentEngine* eng = active_engine()) {
            if (active_pane_uses_local_warpgrid()) {
                eng->poll_warpgrid_status(true);
            }
            eng->cockpit().update_machine_health(mh);
            app.state().cockpit = eng->cockpit().snapshot();
            space_mgr.update_pane_cockpit(space_mgr.active_pane_id(), app.state().cockpit);
        }
        wh::InsightOptions iopts;
        iopts.handoff_index = &handoff_idx;
        app.state().insights = wh::evaluate_insights(space_mgr.snapshot_spaces(), mh, iopts);
    }

    wh::GitState sync_terminal_space_metadata(const std::string& pid, const std::string& cwd) {
        auto gs = wh::GroundTruthLedger::probe_git_state(cwd);
        std::string branch = gs.is_git_repo ? gs.branch : "no-git";
        std::string dir_name = (cwd == wh::home_directory()) ? "~" : space_display_name(cwd);
        wh::PaneSession ps;
        if (space_mgr.get_pane(pid, ps)) {
            wh::Space sp;
            if (space_mgr.get_space(ps.space_id, sp)) {
                bool has_llm_pane = false;
                for (const auto& p : sp.panes) {
                    if (p.agent_kind != "terminal") { has_llm_pane = true; break; }
                }
                if (!has_llm_pane) {
                    space_mgr.update_space_path(ps.space_id, cwd, dir_name, branch,
                                                static_cast<int>(gs.modified_files.size()),
                                                static_cast<int>(gs.added_files.size()));
                } else if (sp.repo_path == cwd) {
                    space_mgr.set_space_git_counts(ps.space_id,
                                                   static_cast<int>(gs.modified_files.size()),
                                                   static_cast<int>(gs.added_files.size()),
                                                   branch);
                }
            }
        }
        return gs;
    }

    static void set_cockpit_ctx_tokens(wh::CockpitSnapshot& cs, uint64_t used) {
        if (used == 0 || cs.ctx_hard_limit == 0) return;
        cs.ctx_used_tokens   = static_cast<uint32_t>(std::min<uint64_t>(used, cs.ctx_hard_limit));
        const float used_f   = static_cast<float>(cs.ctx_used_tokens);
        const uint32_t eff_l = std::max<uint32_t>(1u, cs.ctx_effective_limit);
        cs.ctx_pct           = std::min(100.0f, 100.0f * used_f / static_cast<float>(cs.ctx_hard_limit));
        cs.effective_ctx_pct = std::min(100.0f, 100.0f * used_f / static_cast<float>(eff_l));
        if (cs.effective_ctx_pct >= 90.0f)      cs.zone = wh::Zone::Red;
        else if (cs.effective_ctx_pct >= 75.0f) cs.zone = wh::Zone::Orange;
        else if (cs.effective_ctx_pct >= 60.0f) cs.zone = wh::Zone::Yellow;
        else                                    cs.zone = wh::Zone::Green;
    }

    static void merge_warpgrid_into_cockpit(wh::CockpitSnapshot& cs,
                                            const wh::warpgrid::WarpGridSnapshot& wg,
                                            bool live_active,
                                            uint64_t live_tokens,
                                            uint32_t base_ctx_tokens) {
        if (!wg.online) return;
        cs.warpgrid_connected = true;
        if (cs.backend_name.empty()) {
            cs.backend_name = wg.tc_dtype.empty() ? "warpgrid" : ("warpgrid/" + wg.tc_dtype);
        }
        cs.kv_blocks_used  = static_cast<uint32_t>(wg.kv_blocks_used);
        cs.kv_blocks_total = static_cast<uint32_t>(wg.kv_blocks_total);
        cs.kv_usage_pct    = wg.kv_usage_pct();
        cs.hicache_max_slots          = (wg.max_slots > 0) ? wg.max_slots : 1u;
        cs.hicache_token_capacity     = static_cast<uint32_t>(wg.hicache_token_capacity());
        cs.hicache_slot_token_budget  = static_cast<uint32_t>(wg.hicache_slot_token_budget());
        cs.hicache_tokens_used        = static_cast<uint32_t>(wg.kv_blocks_used * 64ULL);
        cs.hicache_usage_pct          = wg.kv_usage_pct();
        cs.hicache_safe_token_limit   = static_cast<uint32_t>(
            static_cast<double>(cs.hicache_slot_token_budget) * 0.80);
        cs.hicache_prefix_snapshots   = wg.prefix_snapshots;
        cs.hicache_kv_total_mib       = wg.kv_total_mib;
        cs.hicache_kv_bytes_per_token = wg.kv_bytes_per_token;
        cs.hicache_kv_compression     = wg.kv_compression_ratio;
        cs.hicache_kv_format          = wg.kv_format;
        cs.hicache_tier               = wg.hicache_tier_label();
        if (cs.hicache_usage_pct >= 80.0f ||
            (cs.hicache_safe_token_limit > 0 && cs.ctx_used_tokens >= cs.hicache_safe_token_limit)) {
            cs.hicache_pressure = 2;
        } else if (cs.hicache_usage_pct >= 70.0f) {
            cs.hicache_pressure = 1;
        } else {
            cs.hicache_pressure = 0;
        }
        cs.vram_used_mib   = wg.vram_used_mib;
        cs.gpu_temp_c      = wg.gpu_temp_c;
        cs.ttft_ms_p50     = wg.ttft_ms_p50;
        if (wg.decode_tps > 0.05f)  cs.decode_tok_s  = wg.decode_tps;
        if (wg.prefill_tps > 0.05f) cs.prefill_tok_s = wg.prefill_tps;
        if (wg.prefix_cache_hit_rate > 0.0f) {
            cs.cache_hit_pct = wg.prefix_cache_hit_rate * 100.0f;
        }
        if (wg.ssd_cache_enabled || wg.nvme_reads > 0) {
            cs.ssd_cache_enabled = true;
        }
        // Sync real server max_seq_len & HiCache safe slot budget so CTX/EFF bars match reality!
        if (wg.max_seq_len >= 2048u && cs.ctx_hard_limit != wg.max_seq_len) {
            cs.ctx_hard_limit = static_cast<uint32_t>(wg.max_seq_len);
            const uint32_t eff_cap = std::max<uint32_t>(2048u, (cs.ctx_hard_limit * 3u) / 4u);
            if (cs.ctx_effective_limit == 0 || cs.ctx_effective_limit > eff_cap) {
                cs.ctx_effective_limit = eff_cap;
            }
        }
        if (cs.hicache_safe_token_limit >= 2048u && cs.hicache_safe_token_limit < cs.ctx_effective_limit) {
            cs.ctx_effective_limit = cs.hicache_safe_token_limit;
        }
        // Compute live context tokens idempotently from immutable engine base_ctx_tokens
        // (NEVER accumulate live_tokens onto cs.ctx_used_tokens across UI ticks!).
        uint32_t live_ctx = base_ctx_tokens;
        if (live_active && live_tokens > 0) {
            const uint64_t cap = (cs.ctx_hard_limit > 0) ? static_cast<uint64_t>(cs.ctx_hard_limit) : 131072u;
            live_ctx = static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(live_ctx) + live_tokens, cap));
        }
        if (wg.slot_active && wg.slot_pos > live_ctx) {
            const uint64_t cap = (cs.ctx_hard_limit > 0) ? static_cast<uint64_t>(cs.ctx_hard_limit) : 131072u;
            live_ctx = static_cast<uint32_t>(std::min<uint64_t>(wg.slot_pos, cap));
        } else if (wg.kv_blocks_used > 0 && live_ctx < static_cast<uint32_t>(wg.kv_blocks_used * 64u) &&
                   base_ctx_tokens <= 512u) {
            // Reflect active KV residency on local WarpGrid when session just attached or turned
            const uint64_t cap = (cs.ctx_hard_limit > 0) ? static_cast<uint64_t>(cs.ctx_hard_limit) : 131072u;
            live_ctx = static_cast<uint32_t>(std::min<uint64_t>(wg.kv_blocks_used * 64u, cap));
        }
        set_cockpit_ctx_tokens(cs, live_ctx);
        // wg.*_total counters span the server's lifetime and every client, so session totals stay
        // with the engine (record_turn_usage).
    }

    // Single source for the live cockpit: engine snapshot, then tokens still streaming, then WarpGrid.
    // CockpitEngine locks internally, so this is safe while the turn worker runs.
    wh::CockpitSnapshot build_live_cockpit(wh::AgentEngine& eng, const std::string& pid, const std::string& ws_dir,
                                           const std::string& branch, const std::string& remote) {
        const auto& live = app.state().live;
        wh::CockpitSnapshot snap = eng.cockpit().snapshot();
        wh::ProfileKind pk = wh::ProfileKind::WarpGrid;
        if (auto pit = pane_profile_kinds.find(pid); pit != pane_profile_kinds.end()) pk = pit->second;
        enrich_cockpit_snapshot(snap, ws_dir, branch, remote, eng.config().endpoint, pk);

        const uint64_t streaming = (live.active && pid == live_turn_pid_) ? live.uncommitted_tokens : 0;
        snap.total_output_tokens += streaming;
        wh::warpgrid::WarpGridSnapshot wg;
        if (is_local_warpgrid_endpoint(eng.config().endpoint, pk)) {
            std::lock_guard<std::mutex> lk(wg_mu);
            wg = wg_cached_snap;
        }
        if (wg.online) {
            merge_warpgrid_into_cockpit(snap, wg, live.active, streaming, snap.ctx_used_tokens);
        } else if (streaming > 0) {
            set_cockpit_ctx_tokens(snap, snap.ctx_used_tokens + streaming);
        }
        return snap;
    }

    void sync_state() {
        auto& st = app.state();
        st.spaces             = build_space_views(space_mgr);
        st.active_pane_id     = space_mgr.active_pane_id();
        st.secondary_pane_id  = space_mgr.secondary_pane_id();
        st.default_profile_id = profile_mgr.default_profile_id();
        st.available_profiles = profile_mgr.list();
        // Always put active [Default] FIRST, then READY (✓) profiles, then unready profiles
        std::stable_sort(st.available_profiles.begin(), st.available_profiles.end(),
                         [&](const wh::AccountProfile& a, const wh::AccountProfile& b) {
                             const bool a_def = (!st.default_profile_id.empty() && a.id == st.default_profile_id);
                             const bool b_def = (!st.default_profile_id.empty() && b.id == st.default_profile_id);
                             if (a_def != b_def) return a_def;
                             if (a.detected_ready != b.detected_ready) return a.detected_ready;
                             return false;
                         });
        st.execution_mode     = static_cast<int>(current_exec_mode);
        st.gamification_badge = format_gamification_badge_now();

        auto term_it = terminal_pane_cwd.find(st.active_pane_id);
        if (term_it != terminal_pane_cwd.end()) {
            const std::string& cwd = term_it->second;
            auto gs = sync_terminal_space_metadata(st.active_pane_id, cwd);
            st.repo_name        = (cwd == wh::home_directory()) ? "~" : space_display_name(cwd);
            st.branch           = gs.is_git_repo ? gs.branch : "no-git";
            st.workspace_dir    = cwd;
            st.git_remote_label = detect_git_remote_label(cwd);
            apply_explorer_scan_collapsed_default(st, cwd, scan_workspace_explorer(cwd, gs));
            st.model_label      = "Terminal Shell ($)";
            st.smol_label.clear();
            st.messages         = pane_ui_messages[st.active_pane_id];
            st.pending_diffs.clear();
            st.cockpit.active_profile_label = "Shell Local";
            st.spaces           = build_space_views(space_mgr);
            return;
        }

        wh::AgentEngine* eng = active_engine();
        if (!eng) return;

        eng->cockpit().set_collie_status(
            collie_server.running() || collie_external_active,
            collie_server.is_phone_active(), collie_bound_desc);
        auto snap = eng->cockpit().snapshot();

        auto gs = eng->ledger().capture_git_state();
        const std::string ws_dir = eng->config().workspace_dir;
        const std::string branch = gs.is_git_repo ? gs.branch : "no-git";
        const std::string remote = detect_git_remote_label(ws_dir);
        wh::ProfileKind pk = wh::ProfileKind::WarpGrid;
        if (auto pit = pane_profile_kinds.find(st.active_pane_id); pit != pane_profile_kinds.end()) {
            pk = pit->second;
        }
        enrich_cockpit_snapshot(snap, ws_dir, branch, remote, eng->config().endpoint, pk);
        space_mgr.update_pane_cockpit(st.active_pane_id, snap);

        wh::PaneSession ps;
        if (space_mgr.get_pane(st.active_pane_id, ps)) {
            space_mgr.set_space_git_counts(ps.space_id,
                                           static_cast<int>(gs.modified_files.size()),
                                           static_cast<int>(gs.added_files.size()),
                                           branch);
            wh::Space sp;
            if (space_mgr.get_space(ps.space_id, sp)) {
                st.repo_name = sp.name;
            }
        } else {
            st.repo_name = space_display_name(ws_dir);
        }

        st.branch           = branch;
        st.workspace_dir    = ws_dir;
        st.git_remote_label = remote;
        st.model_label      = eng->config().model_name.empty() ? snap.model_name : eng->config().model_name;
        st.smol_label       = eng->config().smol_model.empty() ? "smol:auto" : eng->config().smol_model;
        apply_explorer_scan_collapsed_default(st, ws_dir, scan_workspace_explorer(ws_dir, gs));
        seed_file_watches(ws_dir, st.files);
        st.steps            = eng->ledger().plan_steps();
        st.checkpoints      = eng->ledger().checkpoints();
        sync_engine_history_into_ui(st.active_pane_id, eng);
        st.messages         = pane_ui_messages[st.active_pane_id];
        st.pending_diffs.clear();
        for (const auto& d : eng->pending_diffs()) {
            const bool has_pending_hunk = std::any_of(d.hunks.begin(), d.hunks.end(), [](const wh::DiffHunk& h) {
                return h.decision == wh::HunkDecision::Pending;
            });
            if (!d.applied || has_pending_hunk) {
                st.pending_diffs.push_back(d);
            }
        }
        st.cockpit          = build_live_cockpit(*eng, st.active_pane_id, ws_dir, branch, remote);
        st.spaces           = build_space_views(space_mgr);

        if (!st.secondary_pane_id.empty()) {
            auto sit = pane_engines.find(st.secondary_pane_id);
            wh::PaneSession sps;
            if (sit != pane_engines.end() && sit->second && space_mgr.get_pane(st.secondary_pane_id, sps)) {
                wh::Space ssp;
                std::string sp_name = space_mgr.get_space(sps.space_id, ssp) ? ssp.name : sps.space_id;
                st.secondary_pane_title = sp_name + " · " + sps.name;
                st.secondary_messages   = sit->second->history();
            }
        }
    }

    static std::string short_model_pane_name(const std::string& model_id) {
        size_t sl = model_id.rfind('/');
        std::string tail = (sl == std::string::npos) ? model_id : model_id.substr(sl + 1);
        if (tail.size() > 16) tail = tail.substr(0, 16);
        return tail.empty() ? "Model" : tail;
    }

    static std::string badge_for_model(const std::string& model_id, wh::ProfileKind pk, bool vision_hint = false) {
        if (pk == wh::ProfileKind::ClaudeCli || pk == wh::ProfileKind::CodexCli || pk == wh::ProfileKind::AgyCli) {
            return "CLI";
        }
        auto mok = wh::infer_model_output_kind(model_id);
        if (mok == wh::MediaOutputKind::Image) return "IMG";
        if (mok == wh::MediaOutputKind::Video) return "VID";
        if (vision_hint) return "VIS";
        return "TXT";
    }

    void refresh_model_picker_items(bool probe_remote) {
        std::vector<wh::tui::ModelPickerItem> items;
        std::set<std::string> seen_key;
        auto push_item = [&](const wh::tui::ModelPickerItem& it) {
            std::string k = it.profile_id + "|" + it.model_id;
            if (seen_key.insert(k).second) items.push_back(it);
        };

        auto profiles = profile_mgr.list();
        if (probe_remote) {
            live_remote_models_cache.clear();
            for (const auto& p : profiles) {
                if (p.kind == wh::ProfileKind::ClaudeCli || p.kind == wh::ProfileKind::CodexCli ||
                    p.kind == wh::ProfileKind::AgyCli) continue;
                if (!p.detected_ready) continue;
                std::string ep = p.endpoint;
                if (ep.empty() && p.kind == wh::ProfileKind::OpenRouter) ep = wh::kDefaultOpenRouterEndpoint;
                if (ep.empty() && p.kind == wh::ProfileKind::DeepInfra)  ep = wh::kDefaultDeepInfraEndpoint;
                if (ep.empty()) continue;
                std::string key = wh::resolve_profile_api_key(p);
                auto pr = wh::probe_remote_models(ep, key, p.id, p.label.empty() ? p.id : p.label, 1500);
                if (pr.ok) {
                    size_t cap = std::min<size_t>(pr.models.size(), 60);
                    for (size_t i = 0; i < cap; ++i) {
                        const auto& rm = pr.models[i];
                        live_remote_models_cache.push_back({
                            p.id, p.label.empty() ? p.id : p.label, rm.id,
                            badge_for_model(rm.id, p.kind, rm.supports_vision),
                            true, rm.context_length
                        });
                    }
                }
            }
        }
        for (const auto& lm : live_remote_models_cache) push_item(lm);

        auto normalize_catalog_model = [](const std::string& prof_id, const std::string& raw_id) -> std::string {
            if (prof_id == "nuvem-aistudio" && raw_id.rfind("google/", 0) == 0) {
                return raw_id.substr(7);
            }
            if (prof_id == "nuvem-anthropic" && raw_id.rfind("anthropic/", 0) == 0) {
                return raw_id.substr(10);
            }
            if (prof_id == "nuvem-openai" && raw_id.rfind("openai/", 0) == 0) {
                return raw_id.substr(7);
            }
            return raw_id;
        };

        for (const auto& p : profiles) {
            std::string mid = normalize_catalog_model(p.id, p.model.empty() ? "auto" : p.model);
            push_item({p.id, p.label.empty() ? p.id : p.label, mid,
                       badge_for_model(mid, p.kind), p.detected_ready, p.ctx_hard_limit});
        }

        const wh::AccountProfile* p_di = profile_mgr.get("nuvem-deepinfra");
        const wh::AccountProfile* p_or = profile_mgr.get("nuvem-openrouter");
        const wh::AccountProfile* p_ai = profile_mgr.get("nuvem-aistudio");
        const wh::AccountProfile* p_an = profile_mgr.get("nuvem-anthropic");
        const wh::AccountProfile* p_oa = profile_mgr.get("nuvem-openai");
        for (const auto& spec : wh::builtin_model_catalog()) {
            if (spec.provider_hint == "deepinfra" && p_di) {
                push_item({p_di->id, p_di->label, spec.id, badge_for_model(spec.id, p_di->kind),
                           p_di->detected_ready, spec.context_window});
            } else if (spec.provider_hint == "openrouter" && p_or) {
                push_item({p_or->id, p_or->label, spec.id, badge_for_model(spec.id, p_or->kind),
                           p_or->detected_ready, spec.context_window});
            } else if (spec.provider_hint == "google" && p_ai) {
                std::string mid = normalize_catalog_model(p_ai->id, spec.id);
                push_item({p_ai->id, p_ai->label, mid, badge_for_model(mid, p_ai->kind),
                           p_ai->detected_ready, spec.context_window});
            } else if (spec.provider_hint == "anthropic" && p_an) {
                std::string mid = normalize_catalog_model(p_an->id, spec.id);
                push_item({p_an->id, p_an->label, mid, badge_for_model(mid, p_an->kind),
                           p_an->detected_ready, spec.context_window});
            } else if (spec.provider_hint == "openai" && p_oa) {
                std::string mid = normalize_catalog_model(p_oa->id, spec.id);
                push_item({p_oa->id, p_oa->label, mid, badge_for_model(mid, p_oa->kind),
                           p_oa->detected_ready, spec.context_window});
            }
        }
        if (p_di) {
            push_item({p_di->id, p_di->label, "black-forest-labs/FLUX-1-schnell", "IMG", p_di->detected_ready, 0});
            push_item({p_di->id, p_di->label, "black-forest-labs/FLUX-1.1-pro", "IMG", p_di->detected_ready, 0});
            push_item({p_di->id, p_di->label, "Wan-AI/Wan2.2-T2V-A14B", "VID", p_di->detected_ready, 0});
        }
        if (p_or) {
            push_item({p_or->id, p_or->label, "deepseek/deepseek-r1", "TXT", p_or->detected_ready, 163840});
            push_item({p_or->id, p_or->label, "google/gemini-2.5-flash-image-preview", "IMG", p_or->detected_ready, 32768});
            push_item({p_or->id, p_or->label, "openai/gpt-image-1", "IMG", p_or->detected_ready, 0});
        }

        // Always put READY (authenticated) models FIRST, with the currently active model on top!
        const std::string active_model = app.state().model_label;
        const std::string active_prof  = app.state().cockpit.active_profile_id;
        std::stable_sort(items.begin(), items.end(), [&](const auto& a, const auto& b) {
            const bool a_cur = (!active_model.empty() && a.model_id == active_model &&
                                (active_prof.empty() || a.profile_id == active_prof));
            const bool b_cur = (!active_model.empty() && b.model_id == active_model &&
                                (active_prof.empty() || b.profile_id == active_prof));
            if (a_cur != b_cur) return a_cur;
            if (a.ready != b.ready) return a.ready;
            return false;
        });

        app.state().model_picker_items = std::move(items);
    }

    void refresh_memory_view() {
        std::string ws = app.state().workspace_dir.empty() ? cfg.workspace_dir : app.state().workspace_dir;
        shared_memory.open(ws);
        auto st_mem = shared_memory.stats();
        app.state().memory_global_count  = st_mem.global_active;
        app.state().memory_project_count = st_mem.project_active;
        app.state().memory_items.clear();
        for (const auto& e : shared_memory.list_entries(false)) {
            app.state().memory_items.push_back({
                e.id,
                (e.scope == wh::MemoryScope::Global) ? "GLOBAL" : "PROJ",
                e.category, e.title, e.content, e.pinned, e.source_model
            });
        }
    }

    std::string active_workspace_dir() const {
        const std::string& st_ws = app.state().workspace_dir;
        if (!st_ws.empty() && (st_ws != "." || cfg.workspace_dir.empty() || cfg.workspace_dir == ".")) {
            return st_ws;
        }
        return cfg.workspace_dir;
    }

    void init_ui_state() {
        app.state().layout = cfg.layout;
        app.state().sync_from_layout();
        if (!cfg.workspace_dir.empty() &&
            (app.state().workspace_dir.empty() || app.state().workspace_dir == ".")) {
            app.state().workspace_dir = cfg.workspace_dir;
        }
        app.state().execution_mode = static_cast<int>(current_exec_mode);
        app.set_theme(cfg.theme);
        refresh_integrations();
        refresh_project_candidates();
        refresh_model_picker_items(false);
        refresh_memory_view();
        load_workspace_input_history(cfg.workspace_dir);
        if (wh::AgentEngine* eng = active_engine()) {
            eng->cockpit().update_machine_health(wh::sample_machine_health());
            eng->cockpit().set_collie_status(
                collie_server.running() || collie_external_active,
                collie_server.is_phone_active(), collie_bound_desc);
        }
        sync_state();
        app.state().focused_pane = 3; // Start directly in Composer so typing/Enter/arrows work immediately!
        {
            std::string ready_summary = disc.summary;
            if (const auto* def_p = profile_mgr.get(profile_mgr.default_profile_id());
                def_p != nullptr && def_p->detected_ready) {
                ready_summary = def_p->label + " · " + def_p->model + " (" + def_p->status_hint + ")";
            }
            app.state().terminal_logs.push_back(
                "[mako] Pronto · " + ready_summary + " · F6/Alt+M Modelo · F4 Contas · Shift+Tab Modo · Ctrl+Q Sair");
        }
        const bool default_ready = [&]() {
            if (const auto* dp = profile_mgr.get(profile_mgr.default_profile_id())) {
                return dp->detected_ready;
            }
            return false;
        }();
        if (!default_ready && disc.ready_count == 0 && opts.endpoint.empty() && !opts.mock_mode) {
            app.state().setup_modal_visible = true;
        }
    }

    // ------------------------------------------------------------------------
    // Async Non-Blocking Turn & Shell Execution
    // ------------------------------------------------------------------------

    void join_previous_worker_if_done() {
        if (turn_worker_.joinable() && !turn_running_.load(std::memory_order_acquire)) {
            turn_worker_.join();
        }
    }

    void start_async_llm_turn(const std::string& pid, const std::string& text, bool from_remote = false) {
        if (turn_running_.load(std::memory_order_acquire)) {
            app.state().status_flash = "Turno em andamento (Esc para cancelar)";
            return;
        }
        join_previous_worker_if_done();

        auto it = pane_engines.find(pid);
        if (it == pane_engines.end() || !it->second) return;
        wh::AgentEngine* eng = it->second.get();

        auto& st = app.state();
        if (!from_remote) {
            st.input_buffer.clear();
            st.input_cursor = 0;
        }

        // Immediately show user prompt + Pac-Man bar on VERY NEXT FRAME (<16 ms)!
        pane_has_optimistic_user[pid] = true;
        append_chat_message(pid, wh::Role::User, text, /*mirror_to_space=*/!from_remote);
        st.supervisor_alert.clear();
        st.live.active = true;
        st.live.phase = "lendo prompt";
        st.live.active_tool.clear();
        st.live.live_tokens = 0;
        st.live.live_tok_s = 0.0f;
        st.live.elapsed_sec = 0.0;
        st.live.streaming_reasoning.clear();
        st.live.streaming_content.clear();
        st.supervisor_alert.clear();
        space_mgr.set_pane_state(pid, wh::PaneState::Working);
        emit_collie_beacon_async("working", compact_snippet(text, 80), store_session_id, eng->config().workspace_dir);

        turn_cancel_.store(false, std::memory_order_release);
        turn_running_.store(true, std::memory_order_release);

        const auto started_tp = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_ = SharedTurnState{};
            shared_turn_.pane_id    = pid;
            shared_turn_.phase      = "lendo prompt";
            shared_turn_.started_at = started_tp;
        }

        const bool use_local_wg = active_pane_uses_local_warpgrid();
        const std::string prompt_copy = text;

        turn_worker_ = std::thread([this, eng, pid, prompt_copy, started_tp, use_local_wg]() {
            ttsr_engine.reset_stream_position();
            std::vector<wh::supervisor::ToolCallRecord> turn_tool_records;
            std::vector<std::string> touched_files;
            uint32_t turn_tests = 0;
            uint32_t turn_tests_green = 0;
            int last_test_rc = -1;
            bool had_edit = false;
            bool test_after_edit = false;
            uint64_t peak_live_tokens = 0;
            float last_live_tps = 0.0f;
            std::string worker_ttsr_alert;

            // Collie durable-wire v1 live streaming & structured tool item state
            const bool emit_collie_live = collie_server.running();
            std::string collie_think_id;
            std::string collie_think_acc;
            bool        collie_think_open = false;
            int64_t     collie_last_think_ms = 0;
            std::string collie_reply_id;
            std::string collie_reply_acc;
            bool        collie_reply_open = false;
            int64_t     collie_last_reply_ms = 0;
            std::mutex  collie_tool_mu;
            std::map<std::string, std::string> collie_tool_ids;
            std::map<std::string, std::string> collie_tool_summaries;
            bool        collie_reply_finalized = false;

            auto finalize_collie_think = [&]() {
                if (emit_collie_live && collie_think_open && !collie_think_id.empty()) {
                    space_mgr.upsert_pane_item(pid, collie_think_id, "thinking", collie_think_acc, /*partial=*/false);
                    collie_think_open = false;
                }
            };
            auto finalize_collie_reply = [&]() {
                if (emit_collie_live && (collie_reply_open || !collie_reply_acc.empty())) {
                    if (collie_reply_id.empty()) {
                        collie_reply_id = "reply-" + collie_runtime_nonce_ + "-" +
                                          std::to_string(collie_item_seq_.fetch_add(1) + 1);
                    }
                    const std::string kind =
                        wh::collie_detail::has_markdown_syntax(collie_reply_acc) ? "markdown" : "reply";
                    space_mgr.upsert_pane_item(pid, collie_reply_id, kind, collie_reply_acc, /*partial=*/false);
                    collie_reply_open = false;
                    collie_reply_finalized = true;
                }
            };

            wh::AgentEngine::TurnCallbacks cb;
            cb.cancel_flag = &turn_cancel_;

            // Live STEPS auto-tracking + auto-checkpoint before first write/edit in turn
            bool model_managed_steps = false;
            bool auto_ckpt_done = false;
            std::vector<wh::PlanStep> auto_steps = eng->ledger().plan_steps();
            if (auto_steps.size() >= 12) {
                auto_steps.erase(auto_steps.begin(), auto_steps.begin() + static_cast<std::ptrdiff_t>(auto_steps.size() - 8));
            }
            const std::string turn_step_id = "turn-" + std::to_string(steady_now_ms());
            {
                wh::PlanStep ps;
                ps.id     = turn_step_id;
                ps.title  = compact_snippet(prompt_copy, 34);
                ps.status = wh::StepStatus::InProgress;
                auto_steps.push_back(std::move(ps));
                eng->ledger().set_plan_steps(auto_steps);
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.live_steps     = auto_steps;
                shared_turn_.has_live_steps = true;
            }

            cb.on_reasoning_delta = [this, pid, emit_collie_live, &collie_think_id,
                                     &collie_think_acc, &collie_think_open, &collie_last_think_ms](const std::string& delta) {
                if (emit_collie_live && !delta.empty()) {
                    collie_think_acc += delta;
                    if (collie_think_id.empty()) {
                        collie_think_id = "th-" + collie_runtime_nonce_ + "-" +
                                          std::to_string(collie_item_seq_.fetch_add(1) + 1);
                    }
                    const int64_t now = steady_now_ms();
                    if (!collie_think_open || (now - collie_last_think_ms >= 250)) {
                        space_mgr.upsert_pane_item(pid, collie_think_id, "thinking", collie_think_acc, /*partial=*/true);
                        collie_think_open = true;
                        collie_last_think_ms = now;
                    }
                }
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.streaming_reasoning += delta;
                if (shared_turn_.streaming_reasoning.size() > 600) {
                    shared_turn_.streaming_reasoning = utf8_tail_bounded(shared_turn_.streaming_reasoning, 600);
                }
                shared_turn_.phase = "pensando";
            };

            cb.on_content_delta = [this, pid, emit_collie_live, &worker_ttsr_alert, &finalize_collie_think,
                                   &collie_reply_id, &collie_reply_acc, &collie_reply_open,
                                   &collie_last_reply_ms](const std::string& delta) {
                if (emit_collie_live && !delta.empty()) {
                    finalize_collie_think();
                    collie_reply_acc += delta;
                    if (collie_reply_id.empty()) {
                        collie_reply_id = "reply-" + collie_runtime_nonce_ + "-" +
                                          std::to_string(collie_item_seq_.fetch_add(1) + 1);
                    }
                    const int64_t now = steady_now_ms();
                    if (!collie_reply_open || (now - collie_last_reply_ms >= 250)) {
                        const std::string kind =
                            wh::collie_detail::has_markdown_syntax(collie_reply_acc) ? "markdown" : "reply";
                        space_mgr.upsert_pane_item(pid, collie_reply_id, kind, collie_reply_acc, /*partial=*/true);
                        collie_reply_open = true;
                        collie_last_reply_ms = now;
                    }
                }
                // Linear-time TTSR scan (< 1 us/chunk)
                auto matches = ttsr_engine.feed_chunk(delta);
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.streaming_content += delta;
                shared_turn_.phase = "gerando";
                if (!matches.empty()) {
                    const auto& m = matches.front();
                    worker_ttsr_alert = "[⚠ TTSR " + m.rule_id + "] " + compact_snippet(m.injection_text, 96);
                    shared_turn_.ttsr_alert = worker_ttsr_alert;
                    shared_turn_.pending_logs.push_back(worker_ttsr_alert);
                }
            };

            cb.on_live_tokens = [this, &peak_live_tokens, &last_live_tps](const wh::LiveTokenStats& stats) {
                std::lock_guard<std::mutex> lk(turn_mu_);
                if (stats.phase == "prefill") { // a new LLM round begins
                    shared_turn_.round_started_at = std::chrono::steady_clock::now();
                    shared_turn_.live_tok_s       = 0.0f;
                }
                shared_turn_.live_tokens = stats.total_tokens;
                // Tool phases come after the engine booked the round; sub-agent tokens are not this session's.
                shared_turn_.uncommitted_tokens =
                    (stats.phase == "thinking" || stats.phase == "generating") ? stats.total_tokens : 0;
                if (stats.total_tokens > peak_live_tokens) peak_live_tokens = stats.total_tokens;
                if (stats.tok_per_sec > 0.05f) {
                    shared_turn_.live_tok_s = stats.tok_per_sec;
                    last_live_tps = stats.tok_per_sec;
                }
                shared_turn_.elapsed_sec = static_cast<double>(stats.elapsed_ms) / 1000.0;
                shared_turn_.phase       = map_engine_phase_pt(stats.phase);
                if (!stats.active_tool.empty()) {
                    shared_turn_.active_tool = stats.active_tool;
                }
            };

            cb.on_tool_start = [this, eng, pid, emit_collie_live, &turn_tool_records, &touched_files, &had_edit,
                                &model_managed_steps, &auto_ckpt_done, &auto_steps,
                                &finalize_collie_think, &finalize_collie_reply,
                                &collie_think_id, &collie_think_acc, &collie_reply_id, &collie_reply_acc,
                                &collie_tool_mu, &collie_tool_ids, &collie_tool_summaries](const wh::ToolCall& tc) {
                if (emit_collie_live) {
                    finalize_collie_think();
                    collie_think_id.clear();
                    collie_think_acc.clear();
                    finalize_collie_reply();
                    collie_reply_id.clear();
                    collie_reply_acc.clear();
                    const std::string tid = "tool-" + collie_runtime_nonce_ + "-" +
                                            std::to_string(collie_item_seq_.fetch_add(1) + 1);
                    const std::string tsum = tc.name + " " + compact_snippet(tc.arguments_json, 120);
                    {
                        std::lock_guard<std::mutex> tlk(collie_tool_mu);
                        if (!tc.id.empty()) collie_tool_ids[tc.id] = tid;
                        collie_tool_ids["name:" + tc.name] = tid;
                        collie_tool_summaries[tid] = tsum;
                    }
                    space_mgr.upsert_pane_tool_item(pid, tid, tc.name, tsum, "running", "");
                }
                wh::supervisor::ToolCallRecord rec;
                rec.tool_name = tc.name;
                rec.raw_args  = tc.arguments_json;
                wh::Json parsed;
                if (wh::Json::try_parse(tc.arguments_json, parsed) && parsed.is_object()) {
                    if (parsed.has("path") && parsed.get("path").is_string())           rec.target_path = parsed.get("path").as_str();
                    else if (parsed.has("file_path") && parsed.get("file_path").is_string()) rec.target_path = parsed.get("file_path").as_str();
                    else if (parsed.has("file") && parsed.get("file").is_string())      rec.target_path = parsed.get("file").as_str();
                    if (parsed.has("cmd") && parsed.get("cmd").is_string())             rec.command = parsed.get("cmd").as_str();
                    else if (parsed.has("command") && parsed.get("command").is_string()) rec.command = parsed.get("command").as_str();
                } else if (!tc.arguments_json.empty()) {
                    rec.is_json_malformed = true;
                }
                rec.is_write = (tc.name == "edit_file" || tc.name == "edit_file_hashline" || tc.name == "write_file");
                const bool shell_inspects =
                    tc.name == "run_command" && wh::is_inspection_shell_command(rec.command);
                rec.is_read  = (tc.name == "read_file" || tc.name == "read_file_hashline" ||
                                tc.name == "list_files" || tc.name == "grep_search" || shell_inspects);
                // `cat tests/foo.js` mentions "test" but runs none.
                rec.is_test  = (tc.name == "run_command" && !shell_inspects && is_test_shell_command(rec.command));

                // Auto-checkpoint once per turn before the first file mutation!
                std::string auto_ckpt_log;
                if (rec.is_write && !auto_ckpt_done) {
                    auto_ckpt_done = true;
                    const std::string tgt = !rec.target_path.empty() ? rec.target_path : tc.name;
                    const std::string ck_label = "auto: pre-" + compact_snippet(tgt, 22);
                    (void)create_workspace_checkpoint(eng, ck_label, &auto_ckpt_log);
                }

                // Live STEPS tracking
                if (tc.name == "update_steps") {
                    model_managed_steps = true;
                } else if (!model_managed_steps) {
                    std::string step_lbl = tc.name;
                    if (!rec.target_path.empty()) step_lbl += " " + compact_snippet(rec.target_path, 20);
                    else if (!rec.command.empty()) step_lbl += " " + compact_snippet(rec.command, 20);
                    wh::PlanStep ps;
                    ps.id     = !tc.id.empty() ? tc.id : ("tool-" + std::to_string(auto_steps.size() + 1));
                    ps.title  = std::move(step_lbl);
                    ps.status = wh::StepStatus::InProgress;
                    if (auto_steps.size() >= 14) auto_steps.erase(auto_steps.begin());
                    auto_steps.push_back(std::move(ps));
                    eng->ledger().set_plan_steps(auto_steps);
                }

                if (rec.is_write) {
                    had_edit = true;
                    if (!rec.target_path.empty()) touched_files.push_back(rec.target_path);
                }
                turn_tool_records.push_back(std::move(rec));

                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.phase       = "tool";
                shared_turn_.active_tool = tc.name;
                if (!model_managed_steps) {
                    shared_turn_.live_steps     = auto_steps;
                    shared_turn_.has_live_steps = true;
                }
                if (!auto_ckpt_log.empty()) {
                    shared_turn_.live_checkpoints     = eng->ledger().checkpoints();
                    shared_turn_.has_live_checkpoints = true;
                    shared_turn_.pending_logs.push_back(auto_ckpt_log);
                }
                shared_turn_.pending_logs.push_back(
                    "[tool] ▶ " + tc.name + "(" + compact_snippet(tc.arguments_json, 72) + ")");
            };

            cb.on_tool_done = [this, eng, pid, emit_collie_live, &turn_tool_records, &turn_tests, &turn_tests_green,
                               &last_test_rc, &had_edit, &test_after_edit,
                               &model_managed_steps, &auto_steps,
                               &collie_tool_mu, &collie_tool_ids, &collie_tool_summaries](const wh::ToolResult& tr) {
                if (emit_collie_live) {
                    std::string tid;
                    std::string tsum;
                    {
                        std::lock_guard<std::mutex> tlk(collie_tool_mu);
                        auto it = !tr.call_id.empty() ? collie_tool_ids.find(tr.call_id) : collie_tool_ids.end();
                        if (it == collie_tool_ids.end()) it = collie_tool_ids.find("name:" + tr.name);
                        tid = (it != collie_tool_ids.end())
                                  ? it->second
                                  : ("tool-" + collie_runtime_nonce_ + "-" +
                                     std::to_string(collie_item_seq_.fetch_add(1) + 1));
                        auto sit = collie_tool_summaries.find(tid);
                        tsum = (sit != collie_tool_summaries.end()) ? sit->second : tr.name;
                    }
                    const bool denied = (tr.exit_code == 3 && tr.output.find("Denied") != std::string::npos);
                    const std::string st = denied ? "denied" : (tr.exit_code != 0 ? "failed" : "done");
                    space_mgr.upsert_pane_tool_item(pid, tid, tr.name, tsum, st, tr.output);
                }
                if (!turn_tool_records.empty() && turn_tool_records.back().tool_name == tr.name) {
                    auto& rec = turn_tool_records.back();
                    rec.exit_code     = tr.exit_code;
                    rec.has_exit_code = true;
                    if (rec.is_test) {
                        ++turn_tests;
                        last_test_rc = tr.exit_code;
                        if (tr.exit_code == 0) ++turn_tests_green;
                        if (had_edit) test_after_edit = true;
                    }
                }
                std::vector<wh::PlanStep> updated_steps;
                if (tr.name == "update_steps" || model_managed_steps) {
                    updated_steps = eng->ledger().plan_steps();
                } else {
                    for (auto it = auto_steps.rbegin(); it != auto_steps.rend(); ++it) {
                        if (it->status == wh::StepStatus::InProgress &&
                            ((!tr.call_id.empty() && it->id == tr.call_id) ||
                             it->title.rfind(tr.name, 0) == 0)) {
                            it->status = (tr.exit_code == 0) ? wh::StepStatus::Done : wh::StepStatus::Failed;
                            break;
                        }
                    }
                    eng->ledger().set_plan_steps(auto_steps);
                    updated_steps = auto_steps;
                }
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.live_steps     = std::move(updated_steps);
                shared_turn_.has_live_steps = true;
                shared_turn_.pending_logs.push_back(
                    std::string("[tool] ") + (tr.exit_code == 0 ? "✓ " : "✖ ") + tr.name +
                    " (exit=" + std::to_string(tr.exit_code) + ", " +
                    std::to_string(tr.output.size()) + " B)");
            };

            cb.on_pending_diff = [this](const wh::FileDiff& diff) {
                std::lock_guard<std::mutex> lk(turn_mu_);
                const bool has_pending_hunk = std::any_of(diff.hunks.begin(), diff.hunks.end(), [](const wh::DiffHunk& h) {
                    return h.decision == wh::HunkDecision::Pending;
                });
                if (diff.applied && !has_pending_hunk) {
                    const std::string note = "[diff-ok] Arquivo salvo: " + diff.path + " (+" +
                                             std::to_string(diff.added) + " -" +
                                             std::to_string(diff.removed) + ") · +15 XP";
                    shared_turn_.pending_logs.push_back(note);
                    shared_turn_.pending_skill_notices.push_back(note);
                } else {
                    shared_turn_.live_pending_diffs.push_back(diff);
                    shared_turn_.has_live_diffs = true;
                }
            };

            cb.on_log = [this](const std::string& line) {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.pending_logs.push_back(line);
                const bool surface_in_chat =
                    (line.rfind("[skills] ", 0) == 0) ||
                    (line.rfind("[squad] ", 0) == 0) ||
                    (line.rfind("[agente:", 0) == 0) ||
                    (line.rfind("[subagent:", 0) == 0) ||
                    (line.rfind("[HiCache-N2] ", 0) == 0) ||
                    (line.rfind("[N2-handoff] ", 0) == 0) ||
                    (line.rfind("[missao] ", 0) == 0);
                if (surface_in_chat) {
                    shared_turn_.pending_skill_notices.push_back(line);
                }
                if (line.rfind("[agente:architect]", 0) == 0) {
                    shared_turn_.phase = "arquiteto planejando";
                } else if (line.rfind("[agente:builder]", 0) == 0) {
                    shared_turn_.phase = "builder construindo";
                } else if (line.rfind("[agente:verifier]", 0) == 0) {
                    shared_turn_.phase = "verificador auditando";
                }
            };

            cb.on_approval_request = [this, pid, ws_dir = eng->config().workspace_dir](const wh::ApprovalRequest& req) -> wh::ApprovalDecision {
                std::string ask_title = "Aprovar " + req.tool_name +
                                        (req.mode_label.empty() ? "" : (" [" + req.mode_label + "]"));
                std::string ask_body = req.target;
                if (!req.reason.empty()) {
                    if (!ask_body.empty()) ask_body += "\n";
                    ask_body += req.reason;
                }
                const std::string ask_id = space_mgr.open_pane_ask(
                    pid, "permission", ask_title, ask_body,
                    {"Permitir 1x", "Permitir na sessao", "Negar"});
                emit_collie_beacon_async("blocked", ask_title, store_session_id, ws_dir);

                wh::ApprovalDecision dec = wh::ApprovalDecision::Deny;
                std::string leftover_ask;
                {
                    std::unique_lock<std::mutex> lk(turn_mu_);
                    shared_turn_.pending_approval_req       = req;
                    shared_turn_.pending_approval_ask_id    = ask_id;
                    shared_turn_.pending_approval_pane_id   = pid;
                    shared_turn_.approval_pending           = true;
                    shared_turn_.approval_resolved          = false;
                    shared_turn_.approval_resolved_remotely = false;
                    shared_turn_.pending_approval_decision  = wh::ApprovalDecision::Deny;
                    shared_turn_.phase                      = "aguardando aprovacao";
                    shared_turn_.active_tool                = req.tool_name;
                    approval_cv_.wait(lk, [this]() {
                        return shared_turn_.approval_resolved ||
                               turn_cancel_.load(std::memory_order_acquire) ||
                               app_exiting_.load(std::memory_order_acquire);
                    });
                    shared_turn_.approval_pending = false;
                    leftover_ask = std::move(shared_turn_.pending_approval_ask_id);
                    shared_turn_.pending_approval_pane_id.clear();
                    if (!turn_cancel_.load(std::memory_order_acquire) &&
                        !app_exiting_.load(std::memory_order_acquire)) {
                        dec = shared_turn_.pending_approval_decision;
                    }
                }
                if (!leftover_ask.empty()) {
                    (void)space_mgr.answer_pane_ask(
                        pid, leftover_ask,
                        dec == wh::ApprovalDecision::AllowOnce          ? "Permitir 1x"
                        : dec == wh::ApprovalDecision::AllowSessionTool ? "Permitir na sessao"
                                                                        : "Negar");
                }
                if (dec != wh::ApprovalDecision::Deny) {
                    emit_collie_beacon_async("working", req.tool_name, store_session_id, ws_dir);
                }
                return dec;
            };

            // Approved edits in MANUAL (gated by ApprovalModal) & AUTO persist immediately to disk.
            // PLAN mode remains preview-only (and mutating tools are blocked by SafetyPolicy anyway).
            const bool preview_edits = (eng->execution_mode() == wh::AgentExecutionMode::Plan);
            // H7: Pass -1 so AgentEngine honors configurable max_tool_rounds (TOML / --max-tool-rounds, default 32).
            const wh::CockpitSnapshot before = eng->cockpit().snapshot();
            wh::AgentEngine::TurnResult res = eng->run_turn(prompt_copy, cb, /*max_tool_rounds=*/-1, preview_edits);
            finalize_collie_think();
            finalize_collie_reply();
            const double wall_sec =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started_tp).count();

            // Finalize auto-step status for this turn unless model explicitly called update_steps
            if (!model_managed_steps) {
                for (auto& s : auto_steps) {
                    if (s.id == turn_step_id && s.status == wh::StepStatus::InProgress) {
                        s.status = res.ok ? wh::StepStatus::Done : wh::StepStatus::Failed;
                    }
                }
                eng->ledger().set_plan_steps(auto_steps);
            }

            // 1. Live L1-L7 SupervisorFunnel evaluation (< 12 us) + shadow JSONL log
            wh::supervisor::SupervisorTurnEvent sev;
            sev.turn_index        = supervisor_turn_seq.fetch_add(1) + 1;
            sev.elapsed_wall_sec  = wall_sec;
            // The funnel accumulates per-turn deltas; the cockpit counters are already session totals.
            auto delta = [](uint64_t now, uint64_t then) { return now > then ? now - then : 0; };
            sev.input_tokens      = delta(res.cockpit.total_reread_tokens, before.total_reread_tokens);
            sev.cache_read_tokens = delta(res.cockpit.total_cached_tokens, before.total_cached_tokens);
            sev.output_tokens     = delta(res.cockpit.total_output_tokens, before.total_output_tokens);
            sev.cumulative_cost_usd = res.cockpit.session_cost_usd;
            sev.assistant_text    = res.assistant_text;
            sev.tool_calls        = turn_tool_records;
            if (res.ok && turn_tool_records.empty() && res.assistant_text.size() >= 80) {
                sev.delta_progress = 0.6;
            }
            sev.evidence.has_test_run              = (turn_tests > 0);
            sev.evidence.last_test_exit_code       = last_test_rc;
            sev.evidence.last_test_after_last_edit = test_after_edit;
            sev.evidence.git_tree_changed          = had_edit;
            sev.evidence.edits_since_start         = had_edit ? 1 : 0;
            sev.evidence.tests_run_since_start     = turn_tests;
            sev.evidence.touched_files             = touched_files;
            if (use_local_wg) {
                std::lock_guard<std::mutex> wlk(wg_mu);
                if (wg_cached_snap.online) {
                    sev.warpgrid     = wg_cached_snap;
                    sev.has_warpgrid = true;
                }
            }
            auto sdec = supervisor_funnel.evaluate(sev);
            (void)shadow_recorder.record_decision(sdec);

            std::string sup_alert = worker_ttsr_alert;
            if (sdec.is_alert() && sdec.triggered_layer != wh::supervisor::SupervisorLayer::None) {
                sup_alert = "[⚠ Supervisor " + std::string(wh::supervisor::layer_name(sdec.triggered_layer)) +
                            "] " + compact_snippet(sdec.reason.empty() ? sdec.signal_code : sdec.reason, 110);
            }

            // 2. Live GamificationEngine update (strictly efficiency-only)
            std::string gbadge;
            {
                std::lock_guard<std::mutex> mlk(state_meta_mu_);
                if (sdec.triggered_layer == wh::supervisor::SupervisorLayer::L2 ||
                    res.cockpit.verdict == wh::CockpitVerdict::Loop) {
                    ++gamify_loop_events;
                }
                gamify_total_tests      += turn_tests;
                gamify_first_pass_tests += turn_tests_green;

                const uint64_t new_cached = (res.cockpit.total_cached_tokens > gamify_last_cached_tok)
                                                ? (res.cockpit.total_cached_tokens - gamify_last_cached_tok)
                                                : 0;
                gamify_last_cached_tok = res.cockpit.total_cached_tokens;
                if (new_cached > 0) gamification.record_cache_hit(new_cached);

                const uint64_t new_pruned = (res.cockpit.artifacts_pruned > gamify_last_pruned_cnt)
                                                ? (res.cockpit.artifacts_pruned - gamify_last_pruned_cnt)
                                                : 0;
                gamify_last_pruned_cnt = res.cockpit.artifacts_pruned;
                if (new_pruned > 0) {
                    const uint64_t est_saved = new_pruned * 1500u;
                    gamify_tokens_saved_cum += est_saved;
                    gamification.record_avoided_prefill(est_saved);
                }
                if (turn_tests > 0 && turn_tests == turn_tests_green) {
                    gamification.record_verified_milestone(
                        wh::ecosystem::MilestoneKind::TestsPassedFirstTry, true,
                        "turn-" + std::to_string(sev.turn_index), steady_now_ms());
                }

                const double cache_rate = std::clamp(static_cast<double>(res.cockpit.cache_hit_pct) / 100.0, 0.0, 1.0);
                const uint64_t total_saved = gamification.savings_ledger().tokens_saved;
                const uint64_t denom_tok = std::max<uint64_t>(1u, res.cockpit.total_input_tokens + total_saved);
                wh::ecosystem::EfficiencyMetrics em;
                em.cache_hit_rate             = cache_rate;
                em.tokens_saved_ratio         = std::clamp(static_cast<double>(total_saved) / static_cast<double>(denom_tok), 0.0, 1.0);
                em.loop_free_ratio            = wh::ecosystem::EfficiencyMetrics::compute_loop_free_ratio(gamify_loop_events);
                em.first_pass_test_green_rate = (gamify_total_tests > 0)
                                                    ? (static_cast<double>(gamify_first_pass_tests) / static_cast<double>(gamify_total_tests))
                                                    : 1.0;
                em.total_tokens_burned        = res.cockpit.total_input_tokens + res.cockpit.total_output_tokens;
                em.turn_count                 = sev.turn_index;
                em.loop_events                = gamify_loop_events;
                gamification.update_metrics(em);
                gbadge = gamification.format_statusbar(steady_now_ms());
            }

            // 3. Persist turn summary into local MakoStore (.mako/mako.db WAL)
            if (mako_store.is_open()) {
                std::lock_guard<std::mutex> mlk(state_meta_mu_);
                wh::storage::TurnRecord urec;
                urec.session_id  = store_session_id;
                urec.parent_id   = store_last_turn_id;
                urec.role        = "user";
                urec.content     = prompt_copy;
                urec.token_count = static_cast<int64_t>(std::max<size_t>(1, prompt_copy.size() / 4));
                urec.created_ms  = steady_now_ms();
                wh::storage::TurnRecord saved_u;
                if (mako_store.append_turn(urec, &saved_u)) {
                    store_last_turn_id = saved_u.id;
                }

                wh::storage::TurnRecord arec;
                arec.session_id  = store_session_id;
                arec.parent_id   = store_last_turn_id;
                arec.role        = "assistant";
                arec.content     = res.ok ? res.assistant_text : ("[error] " + res.error);
                arec.token_count = static_cast<int64_t>(peak_live_tokens > 0 ? peak_live_tokens : res.cockpit.total_output_tokens);
                arec.created_ms  = steady_now_ms();
                wh::storage::TurnRecord saved_a;
                if (mako_store.append_turn(arec, &saved_a)) {
                    store_last_turn_id = saved_a.id;
                    write_last_session_pointer(mako_store_ws, store_session_id, store_last_turn_id);
                    const std::string ws_canon = canonical_ws_path(mako_store_ws);
                    if (!ws_canon.empty()) {
                        wh::storage::TurnRecord ws_ptr;
                        ws_ptr.session_id  = tui_workspace_meta_key(ws_canon);
                        ws_ptr.role        = "meta";
                        ws_ptr.content     = store_session_id;
                        ws_ptr.artifact_id = ws_canon;
                        ws_ptr.created_ms  = steady_now_ms();
                        (void)mako_store.append_turn(ws_ptr);
                    }
                }
            }

            float final_tps = (res.cockpit.decode_tok_s > 0.05f) ? res.cockpit.decode_tok_s : last_live_tps;
            uint64_t final_toks = (peak_live_tokens > 0) ? peak_live_tokens : res.cockpit.total_output_tokens;

            {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.finished_result             = std::move(res);
                shared_turn_.finished_supervisor_alert   = std::move(sup_alert);
                shared_turn_.finished_gamification_badge = gbadge;
                shared_turn_.finished_tok_s              = final_tps;
                shared_turn_.finished_tokens             = final_toks;
                shared_turn_.collie_reply_finalized      = collie_reply_finalized;
                shared_turn_.turn_finished               = true;
                shared_turn_.approval_pending            = false;
            }
            turn_running_.store(false, std::memory_order_release);
        });
    }

    void start_async_shell_command(const std::string& pid,
                                   const std::string& cmd,
                                   const std::string& cwd,
                                   bool require_approval,
                                   const std::string& reason,
                                   const std::string& mode_label) {
        if (turn_running_.load(std::memory_order_acquire)) {
            app.state().status_flash = "Turno em andamento (Esc para cancelar)";
            return;
        }
        join_previous_worker_if_done();

        auto& st = app.state();
        st.input_buffer.clear();
        st.input_cursor = 0;

        append_chat_message(pid, wh::Role::User, "$ " + cmd);
        st.live.active = true;
        st.live.phase  = require_approval ? "aguardando aprovacao" : "tool";
        st.live.active_tool = "shell";
        st.live.live_tokens = 0;
        st.live.live_tok_s  = 0.0f;
        st.live.elapsed_sec = 0.0;
        st.live.streaming_reasoning.clear();
        st.live.streaming_content.clear();
        space_mgr.set_pane_state(pid, wh::PaneState::Working);

        turn_cancel_.store(false, std::memory_order_release);
        turn_running_.store(true, std::memory_order_release);

        const auto started_tp = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_ = SharedTurnState{};
            shared_turn_.pane_id       = pid;
            shared_turn_.is_shell_task = true;
            shared_turn_.shell_cmd     = cmd;
            shared_turn_.shell_cwd     = cwd;
            shared_turn_.phase         = require_approval ? "aguardando aprovacao" : "tool";
            shared_turn_.active_tool   = "shell";
            shared_turn_.started_at    = started_tp;
        }

        turn_worker_ = std::thread([this, pid, cmd, cwd, require_approval, reason, mode_label]() {
            if (require_approval) {
                wh::ApprovalRequest req;
                req.tool_name  = "shell";
                req.target     = "/" + cmd;
                req.reason     = "Pasta: " + cwd + " · " + reason;
                req.mode_label = mode_label;
                std::string ask_title = "Aprovar shell [" + mode_label + "]";
                std::string ask_body  = req.target + "\n" + req.reason;
                const std::string ask_id = space_mgr.open_pane_ask(
                    pid, "permission", ask_title, ask_body,
                    {"Permitir 1x", "Permitir na sessao", "Negar"});
                emit_collie_beacon_async("blocked", ask_title, store_session_id, cwd);

                wh::ApprovalDecision dec = wh::ApprovalDecision::Deny;
                std::string leftover_ask;
                {
                    std::unique_lock<std::mutex> lk(turn_mu_);
                    shared_turn_.pending_approval_req       = req;
                    shared_turn_.pending_approval_ask_id    = ask_id;
                    shared_turn_.pending_approval_pane_id   = pid;
                    shared_turn_.approval_pending           = true;
                    shared_turn_.approval_resolved          = false;
                    shared_turn_.approval_resolved_remotely = false;
                    shared_turn_.pending_approval_decision  = wh::ApprovalDecision::Deny;
                    shared_turn_.phase                      = "aguardando aprovacao";
                    approval_cv_.wait(lk, [this]() {
                        return shared_turn_.approval_resolved ||
                               turn_cancel_.load(std::memory_order_acquire) ||
                               app_exiting_.load(std::memory_order_acquire);
                    });
                    shared_turn_.approval_pending = false;
                    leftover_ask = std::move(shared_turn_.pending_approval_ask_id);
                    shared_turn_.pending_approval_pane_id.clear();
                    if (!turn_cancel_.load(std::memory_order_acquire) &&
                        !app_exiting_.load(std::memory_order_acquire)) {
                        dec = shared_turn_.pending_approval_decision;
                    }
                }
                if (!leftover_ask.empty()) {
                    (void)space_mgr.answer_pane_ask(
                        pid, leftover_ask,
                        dec == wh::ApprovalDecision::AllowOnce          ? "Permitir 1x"
                        : dec == wh::ApprovalDecision::AllowSessionTool ? "Permitir na sessao"
                                                                        : "Negar");
                }
                if (dec == wh::ApprovalDecision::Deny) {
                    std::lock_guard<std::mutex> lk(turn_mu_);
                    shared_turn_.finished_shell_exit  = 3;
                    shared_turn_.finished_shell_reply =
                        "$ " + cmd + "  [" + cwd + "]\n[negado pelo usuario — comando nao executado]";
                    shared_turn_.turn_finished = true;
                    turn_running_.store(false, std::memory_order_release);
                    return;
                }
                emit_collie_beacon_async("working", cmd, store_session_id, cwd);
                auto eng_it = pane_engines.find(pid);
                if (auto* sh_eng = eng_it != pane_engines.end() ? eng_it->second.get() : active_engine()) {
                    std::string ck_log;
                    (void)create_workspace_checkpoint(sh_eng, "auto: pre-" + compact_snippet(cmd, 20), &ck_log);
                    if (!ck_log.empty()) {
                        std::lock_guard<std::mutex> lk(turn_mu_);
                        shared_turn_.live_checkpoints     = sh_eng->ledger().checkpoints();
                        shared_turn_.has_live_checkpoints = true;
                        shared_turn_.pending_logs.push_back(ck_log);
                    }
                }
            }

            {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.phase = "tool";
                shared_turn_.active_tool = "shell";
            }
            auto res = run_shell_command_portable(cmd, cwd, 30000);
            std::string body = res.stdout_data;
            if (!res.stderr_data.empty()) {
                if (!body.empty() && body.back() != '\n') body.push_back('\n');
                body += res.stderr_data;
            }
            if (body.size() > 8192) body = body.substr(0, 8192) + "\n... [truncado]";
            std::ostringstream oss;
            oss << "$ " << cmd << "  [" << cwd << "]";
            if (!body.empty()) {
                oss << "\n" << body;
                if (body.back() != '\n') oss << "\n";
            } else {
                oss << "\n";
            }
            oss << "(exit " << res.exit_code << " · 0 tokens LLM)";

            {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.finished_shell_exit  = res.exit_code;
                shared_turn_.finished_shell_reply = oss.str();
                shared_turn_.turn_finished        = true;
            }
            turn_running_.store(false, std::memory_order_release);
        });
    }

    wh::ApprovalDecision request_interactive_approval_from_worker(const std::string& pid,
                                                                  const std::string& ws_dir,
                                                                  const wh::ApprovalRequest& req) {
        std::string ask_title = "Aprovar " + req.tool_name +
                                (req.mode_label.empty() ? "" : (" [" + req.mode_label + "]"));
        std::string ask_body = req.target;
        if (!req.reason.empty()) {
            if (!ask_body.empty()) ask_body += "\n";
            ask_body += req.reason;
        }
        const std::string ask_id = space_mgr.open_pane_ask(
            pid, "permission", ask_title, ask_body,
            {"Permitir 1x", "Permitir na sessao", "Negar"});
        emit_collie_beacon_async("blocked", ask_title, store_session_id, ws_dir);

        wh::ApprovalDecision dec = wh::ApprovalDecision::Deny;
        std::string leftover_ask;
        {
            std::unique_lock<std::mutex> lk(turn_mu_);
            shared_turn_.pending_approval_req       = req;
            shared_turn_.pending_approval_ask_id    = ask_id;
            shared_turn_.pending_approval_pane_id   = pid;
            shared_turn_.approval_pending           = true;
            shared_turn_.approval_resolved          = false;
            shared_turn_.approval_resolved_remotely = false;
            shared_turn_.pending_approval_decision  = wh::ApprovalDecision::Deny;
            shared_turn_.phase                      = "aguardando aprovacao";
            shared_turn_.active_tool                = req.tool_name;
            approval_cv_.wait(lk, [this]() {
                return shared_turn_.approval_resolved ||
                       turn_cancel_.load(std::memory_order_acquire) ||
                       app_exiting_.load(std::memory_order_acquire);
            });
            shared_turn_.approval_pending = false;
            leftover_ask = std::move(shared_turn_.pending_approval_ask_id);
            shared_turn_.pending_approval_pane_id.clear();
            if (!turn_cancel_.load(std::memory_order_acquire) &&
                !app_exiting_.load(std::memory_order_acquire)) {
                dec = shared_turn_.pending_approval_decision;
            }
        }
        if (!leftover_ask.empty()) {
            (void)space_mgr.answer_pane_ask(
                pid, leftover_ask,
                dec == wh::ApprovalDecision::AllowOnce          ? "Permitir 1x"
                : dec == wh::ApprovalDecision::AllowSessionTool ? "Permitir na sessao"
                                                                : "Negar");
        }
        if (dec != wh::ApprovalDecision::Deny) {
            emit_collie_beacon_async("working", req.tool_name, store_session_id, ws_dir);
        }
        return dec;
    }

    void start_async_subagent_task(const std::string& pid,
                                   wh::AgentEngine* eng,
                                   const std::string& prompt) {
        if (!eng) return;
        if (turn_running_.load(std::memory_order_acquire)) {
            app.state().status_flash = "Turno em andamento (Esc para cancelar)";
            append_chat_message(pid, wh::Role::Assistant,
                                "[subagent] turno em andamento (pressione Esc para cancelar antes de iniciar outro).");
            return;
        }
        join_previous_worker_if_done();

        auto& st = app.state();
        st.live.active = true;
        st.live.phase  = "subagent";
        st.live.active_tool = "subagent";
        st.live.live_tokens = 0;
        st.live.live_tok_s  = 0.0f;
        st.live.elapsed_sec = 0.0;
        st.live.streaming_reasoning.clear();
        st.live.streaming_content.clear();
        space_mgr.set_pane_state(pid, wh::PaneState::Working);

        wh::HarnessConfig sub_cfg = eng->config();
        sub_cfg.execution_mode = current_exec_mode;
        sub_cfg.security_mode  = cfg.security_mode;
        auto sub_provider      = eng->provider();
        const int sub_rounds   = std::min(eng->max_tool_rounds(), 16);
        const std::string ws_dir = sub_cfg.workspace_dir;
        emit_collie_beacon_async("working", "subagent: " + compact_snippet(prompt, 64), store_session_id, ws_dir);

        turn_cancel_.store(false, std::memory_order_release);
        turn_running_.store(true, std::memory_order_release);

        const auto started_tp = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_ = SharedTurnState{};
            shared_turn_.pane_id          = pid;
            shared_turn_.is_subagent_task = true;
            shared_turn_.phase            = "subagent";
            shared_turn_.active_tool      = "subagent";
            shared_turn_.started_at       = started_tp;
        }

        turn_worker_ = std::thread([this, pid, prompt, sub_cfg, sub_provider, sub_rounds, ws_dir]() {
            wh::SubagentTask task;
            task.id = "tui_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() % 1000000);
            task.prompt          = prompt;
            task.max_tool_rounds = sub_rounds;
            task.keep_worktree   = false;
            task.cancel_flag     = &turn_cancel_;
            task.on_approval_request = [this, pid, ws_dir](const wh::ApprovalRequest& req) -> wh::ApprovalDecision {
                return request_interactive_approval_from_worker(pid, ws_dir, req);
            };

            wh::AgentTurnCallbacks cb;
            cb.cancel_flag         = &turn_cancel_;
            cb.on_approval_request = task.on_approval_request;
            cb.on_reasoning_delta  = [this](const std::string& delta) {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.streaming_reasoning += delta;
                if (shared_turn_.streaming_reasoning.size() > 600) {
                    shared_turn_.streaming_reasoning = utf8_tail_bounded(shared_turn_.streaming_reasoning, 600);
                }
                shared_turn_.phase = "subagent";
            };
            cb.on_content_delta = [this](const std::string& delta) {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.streaming_content += delta;
                shared_turn_.phase = "subagent";
            };
            cb.on_tool_start = [this](const wh::ToolCall& tc) {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.phase       = "subagent";
                shared_turn_.active_tool = "subagent:" + tc.name;
                shared_turn_.pending_logs.push_back(
                    "[subagent] ▶ " + tc.name + "(" + compact_snippet(tc.arguments_json, 72) + ")");
            };
            cb.on_tool_done = [this](const wh::ToolResult& tr) {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.pending_logs.push_back(
                    std::string("[subagent] ") + (tr.exit_code == 0 ? "✓ " : "✖ ") + tr.name +
                    " (exit=" + std::to_string(tr.exit_code) + ", " +
                    std::to_string(tr.output.size()) + " B)");
            };
            cb.on_log = [this](const std::string& line) {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.pending_logs.push_back("[subagent] " + line);
            };

            auto res = wh::WorktreeSubagentRunner::run(task, sub_cfg, sub_provider, cb);

            std::ostringstream oss;
            oss << "[subagent " << res.id << " · " << (res.ok ? "OK" : "ERR")
                << " · tools=" << res.tool_calls << " · " << static_cast<int>(res.elapsed_ms) << "ms]";
            if (!res.error.empty()) oss << "\nErro: " << res.error;
            if (!res.git_diff_stat.empty()) oss << "\nDiff:\n" << res.git_diff_stat;
            if (!res.patch_path.empty()) {
                oss << "\nPatch salvo: " << res.patch_path
                    << "\n(aplique com: git apply " << res.patch_path << ")";
            }
            if (!res.assistant_output.empty()) oss << "\n" << res.assistant_output;

            {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.finished_subagent_ok      = res.ok;
                shared_turn_.finished_subagent_reply   = oss.str();
                shared_turn_.finished_subagent_summary =
                    "subagent " + res.id + (res.ok ? " OK" : " ERR");
                shared_turn_.turn_finished             = true;
                shared_turn_.approval_pending          = false;
            }
            turn_running_.store(false, std::memory_order_release);
        });
    }

    void start_async_specialist_subagent(const std::string& pid,
                                         wh::AgentEngine* eng,
                                         const std::string& role,
                                         const std::string& task_prompt,
                                         bool force_read_only) {
        if (!eng) return;
        if (turn_running_.load(std::memory_order_acquire)) {
            app.state().status_flash = "Turno em andamento (Esc para cancelar)";
            append_chat_message(pid, wh::Role::Assistant,
                                "[subagent] turno em andamento (pressione Esc para cancelar antes de iniciar outro).");
            return;
        }
        join_previous_worker_if_done();

        auto& st = app.state();
        st.live.active = true;
        st.live.phase  = "subagent";
        st.live.active_tool = "subagent:" + role;
        st.live.live_tokens = 0;
        st.live.live_tok_s  = 0.0f;
        st.live.elapsed_sec = 0.0;
        st.live.streaming_reasoning.clear();
        st.live.streaming_content.clear();
        space_mgr.set_pane_state(pid, wh::PaneState::Working);

        const std::string ws_dir = eng->config().workspace_dir;
        emit_collie_beacon_async("working", "specialist:" + role + " " + compact_snippet(task_prompt, 56),
                                 store_session_id, ws_dir);

        turn_cancel_.store(false, std::memory_order_release);
        turn_running_.store(true, std::memory_order_release);

        const auto started_tp = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_ = SharedTurnState{};
            shared_turn_.pane_id          = pid;
            shared_turn_.is_subagent_task = true;
            shared_turn_.phase            = "subagent";
            shared_turn_.active_tool      = "subagent:" + role;
            shared_turn_.started_at       = started_tp;
        }

        turn_worker_ = std::thread([this, pid, eng, role, task_prompt, force_read_only, ws_dir]() {
            wh::AgentTurnCallbacks cb;
            cb.cancel_flag = &turn_cancel_;
            cb.on_approval_request = [this, pid, ws_dir](const wh::ApprovalRequest& req) -> wh::ApprovalDecision {
                return request_interactive_approval_from_worker(pid, ws_dir, req);
            };
            cb.on_log = [this](const std::string& line) {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.pending_logs.push_back(line);
                if (line.rfind("[skills] ", 0) == 0) {
                    shared_turn_.pending_skill_notices.push_back(line);
                }
            };

            auto res = eng->run_specialist_subagent(role, task_prompt, force_read_only, cb);

            std::ostringstream oss;
            oss << "[subagent:" << res.role
                << " · " << (res.read_only ? "read-only" : "worktree")
                << " · " << (res.ok ? "OK" : "ERR")
                << " · tools=" << res.tool_calls
                << " · ctx=" << res.tokens_used << " tok]";
            if (!res.error.empty()) oss << "\nErro: " << res.error;
            if (!res.git_diff_stat.empty()) oss << "\nDiff:\n" << res.git_diff_stat;
            if (!res.patch_path.empty()) {
                oss << "\nPatch salvo: " << res.patch_path
                    << "\n(aplique com: git apply " << res.patch_path << ")";
            }
            if (!res.output.empty()) oss << "\n" << res.output;

            {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.finished_subagent_ok      = res.ok;
                shared_turn_.finished_subagent_reply   = oss.str();
                shared_turn_.finished_subagent_summary =
                    "subagent:" + res.role + (res.ok ? " OK" : " ERR");
                shared_turn_.turn_finished             = true;
                shared_turn_.approval_pending          = false;
            }
            turn_running_.store(false, std::memory_order_release);
        });
    }

    void start_async_harness2_evolve(const std::string& pid,
                                     wh::AgentEngine* eng,
                                     const std::string& probe_task) {
        if (!eng) return;
        if (turn_running_.load(std::memory_order_acquire)) {
            app.state().status_flash = "Turno em andamento (Esc para cancelar)";
            append_chat_message(pid, wh::Role::Assistant,
                                "[harness2] turno em andamento (pressione Esc para cancelar antes de rodar evolve).");
            return;
        }
        join_previous_worker_if_done();

        auto& st = app.state();
        st.live.active = true;
        st.live.phase  = "subagent";
        st.live.active_tool = "harness2:evolve";
        st.live.live_tokens = 0;
        st.live.live_tok_s  = 0.0f;
        st.live.elapsed_sec = 0.0;
        st.live.streaming_reasoning.clear();
        st.live.streaming_content.clear();
        space_mgr.set_pane_state(pid, wh::PaneState::Working);

        const std::string ws_dir = eng->config().workspace_dir;
        emit_collie_beacon_async("working", "harness2:evolve " + compact_snippet(probe_task, 52),
                                 store_session_id, ws_dir);

        turn_cancel_.store(false, std::memory_order_release);
        turn_running_.store(true, std::memory_order_release);

        const auto started_tp = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_ = SharedTurnState{};
            shared_turn_.pane_id          = pid;
            shared_turn_.is_subagent_task = true;
            shared_turn_.phase            = "subagent";
            shared_turn_.active_tool      = "harness2:evolve";
            shared_turn_.started_at       = started_tp;
        }

        turn_worker_ = std::thread([this, eng, probe_task]() {
            wh::AgentTurnCallbacks cb;
            cb.cancel_flag = &turn_cancel_;
            cb.on_log = [this](const std::string& line) {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.pending_logs.push_back(line);
                if (line.rfind("[skills] ", 0) == 0) {
                    shared_turn_.pending_skill_notices.push_back(line);
                }
            };

            auto evo = eng->run_propose_probe_compose(probe_task, cb);

            {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.finished_subagent_ok      = evo.ok;
                shared_turn_.finished_subagent_reply   = evo.report;
                shared_turn_.finished_subagent_summary =
                    "harness2 evolve (" + evo.winner + ")";
                shared_turn_.turn_finished             = true;
                shared_turn_.approval_pending          = false;
            }
            turn_running_.store(false, std::memory_order_release);
        });
    }

    void run_terminal_pane_command(const std::string& pid, const std::string& text) {
        auto term_it = terminal_pane_cwd.find(pid);
        if (term_it == terminal_pane_cwd.end()) return;
        std::string cmd = wh::trim_ws(text);
        if (cmd.empty()) return;
        if (cfg.security_mode != wh::SecurityMode::Standard) {
            append_chat_message(pid, wh::Role::Assistant,
                                "Blocked by security mode (" +
                                    std::string(wh::security_mode_name(cfg.security_mode)) +
                                    "): interactive shell execution disabled.");
            space_mgr.set_pane_state(pid, wh::PaneState::Blocked);
            sync_state();
            return;
        }
        append_chat_message(pid, wh::Role::User, "$ " + cmd);
        const std::string old_cwd = term_it->second;
        space_mgr.set_pane_state(pid, wh::PaneState::Working);

        std::map<std::string, std::string> term_env;
        auto prev_it = terminal_pane_prev_cwd.find(pid);
        if (prev_it != terminal_pane_prev_cwd.end() && !prev_it->second.empty()) {
            term_env["OLDPWD"] = prev_it->second;
        }

        static constexpr const char* kCwdMarker = "__CGHAR_CWD__=";
#ifdef _WIN32
        std::string wrapped = cmd + " & echo __CGHAR_CWD__=%CD%";
        auto res = wh::run_process_isolated("cmd.exe", {"/C", wrapped}, old_cwd, term_env, {}, "", nullptr, 30000);
#else
        std::string wrapped = cmd + "\n__cghar_rc=$?\nprintf '\\n__CGHAR_CWD__=%s\\n' \"$PWD\"\nexit $__cghar_rc";
        auto res = wh::run_process_isolated("/bin/sh", {"-c", wrapped}, old_cwd, term_env, {}, "", nullptr, 30000);
#endif

        std::string out_clean = res.stdout_data;
        std::string tracked_cwd;
        size_t mpos = out_clean.rfind(kCwdMarker);
        if (mpos != std::string::npos) {
            size_t val_start = mpos + std::strlen(kCwdMarker);
            size_t val_end = out_clean.find_first_of("\r\n", val_start);
            tracked_cwd = (val_end == std::string::npos)
                              ? out_clean.substr(val_start)
                              : out_clean.substr(val_start, val_end - val_start);
            size_t erase_from = (mpos > 0 && out_clean[mpos - 1] == '\n') ? (mpos - 1) : mpos;
            out_clean.erase(erase_from);
        }

        bool cwd_changed = false;
        if (!tracked_cwd.empty()) {
            std::error_code ec;
            auto canon = std::filesystem::weakly_canonical(std::filesystem::path(tracked_cwd), ec);
            std::string next_cwd = (!ec && !canon.empty()) ? canon.string() : tracked_cwd;
            if (std::filesystem::is_directory(next_cwd, ec) && next_cwd != old_cwd) {
                terminal_pane_prev_cwd[pid] = old_cwd;
                term_it->second = next_cwd;
                cwd_changed = true;
            }
        }

        auto gs = sync_terminal_space_metadata(pid, term_it->second);
        if (cwd_changed) {
            app.state().terminal_logs.push_back(
                "[term] diretorio -> " + term_it->second +
                (gs.is_git_repo ? (" [" + gs.branch + "]") : ""));
        }

        std::string reply = out_clean;
        if (!res.stderr_data.empty()) {
            if (!reply.empty() && reply.back() != '\n') reply.push_back('\n');
            reply += res.stderr_data;
        }
        if (reply.empty()) {
            if (cwd_changed) {
                reply = "cwd -> " + term_it->second + (gs.is_git_repo ? ("  [" + gs.branch + "]") : "");
            } else {
                reply = "(exit " + std::to_string(res.exit_code) + ")";
            }
        }
        if (reply.size() > 8192) reply = reply.substr(0, 8192) + "\n... [truncado]";
        space_mgr.set_pane_state(pid, res.exit_code == 0 ? wh::PaneState::Done : wh::PaneState::Blocked);
        append_chat_message(pid, wh::Role::Assistant, reply);
        sync_state();
    }

    // ------------------------------------------------------------------------
    // Directory Change Helper (used by Sidebar Explorer & /cd)
    // ------------------------------------------------------------------------

    bool change_active_directory(const std::string& target, std::string* err_out = nullptr) {
        const std::string cur_dir = app.state().workspace_dir.empty() ? cfg.workspace_dir : app.state().workspace_dir;
        std::string raw = wh::trim_ws(target);
        if (raw.empty() || raw == "~") raw = wh::home_directory();
        else if (raw.rfind("~/", 0) == 0) raw = wh::expand_user_path(raw);

        std::filesystem::path candidate(raw);
        if (candidate.is_relative()) {
            candidate = std::filesystem::path(cur_dir) / candidate;
        }
        std::error_code ec;
        auto canon = std::filesystem::weakly_canonical(candidate, ec);
        std::string new_dir = (!ec && !canon.empty()) ? canon.string() : candidate.lexically_normal().string();
        if (!std::filesystem::is_directory(new_dir, ec) || ec) {
            if (err_out) *err_out = "Diretorio invalido: " + target;
            app.state().status_flash = "Pasta invalida: " + target;
            return false;
        }

        const std::string active_pid = space_mgr.active_pane_id();
        auto term_it = terminal_pane_cwd.find(active_pid);
        if (term_it != terminal_pane_cwd.end()) {
            terminal_pane_prev_cwd[active_pid] = term_it->second;
            term_it->second = new_dir;
        } else if (wh::AgentEngine* eng = active_engine()) {
            eng->set_workspace_dir(new_dir);
        }

        auto gs = wh::GroundTruthLedger::probe_git_state(new_dir);
        const std::string branch   = gs.is_git_repo ? gs.branch : "no-git";
        const std::string dir_name = (new_dir == wh::home_directory()) ? "~" : space_display_name(new_dir);
        const std::string remote   = detect_git_remote_label(new_dir);

        wh::PaneSession ps;
        if (space_mgr.get_pane(active_pid, ps)) {
            space_mgr.update_space_path(ps.space_id, new_dir, dir_name, branch,
                                        static_cast<int>(gs.modified_files.size()),
                                        static_cast<int>(gs.added_files.size()));
        }

        auto& st = app.state();
        st.workspace_dir    = new_dir;
        st.repo_name        = dir_name;
        st.branch           = branch;
        st.git_remote_label = remote;
        st.selected_file_idx = 0;
        st.explorer_scroll   = 0;
        last_explorer_ws_.clear(); // force fresh Windows-Explorer all-collapsed view on cd
        apply_explorer_scan_collapsed_default(st, new_dir, scan_workspace_explorer(new_dir, gs));
        st.spaces            = build_space_views(space_mgr);
        st.status_flash      = "Pasta -> " + new_dir;
        st.terminal_logs.push_back("[dir] " + new_dir + " [" + branch + "] · " + remote);

        init_mako_store_and_supervisor(new_dir);
        load_workspace_input_history(new_dir);
        seed_file_watches(new_dir, st.files);
        return true;
    }

    // ------------------------------------------------------------------------
    // Slash Command & Direct Shell Router (0 LLM tokens!)
    // ------------------------------------------------------------------------

    bool handle_slash_command(const std::string& active_pid, const std::string& trimmed) {
        if (trimmed.empty() || (trimmed[0] != '/' && trimmed[0] != '!')) return false;
        wh::AgentEngine* eng = active_engine();
        std::string cwd = app.state().workspace_dir.empty() ? cfg.workspace_dir : app.state().workspace_dir;
        if (trimmed[0] == '!' && active_pid != space_mgr.active_pane_id()) {
            // A phone can address a pane that is not on screen: run in that pane's folder, not in this one.
            auto pit = pane_engines.find(active_pid);
            if (pit == pane_engines.end() || !pit->second) {
                append_chat_message(active_pid, wh::Role::Assistant, "[shell bloqueado] Painel sem pasta de trabalho ativa");
                return true;
            }
            cwd = pit->second->config().workspace_dir;
        }

        // Split command word and remainder
        size_t sp = trimmed.find_first_of(" \t");
        std::string cmd_word = lower_copy(sp == std::string::npos ? trimmed : trimmed.substr(0, sp));
        std::string rest     = (sp == std::string::npos) ? "" : wh::trim_ws(trimmed.substr(sp + 1));

        // 1. UI Modals
        if (cmd_word == "/clear" || cmd_word == "/reset" || cmd_word == "/new") {
            if (turn_running_.load(std::memory_order_acquire)) {
                app.state().status_flash = "Aguarde ou pressione Esc para cancelar antes de /clear";
                return true;
            }
            pane_ui_messages[active_pid].clear();
            pane_synced_history_n[active_pid] = 0;
            pane_has_optimistic_user[active_pid] = false;
            if (eng) {
                eng->restore_history({});
            }
            app.state().messages.clear();
            app.state().chat_scroll = 0;
            app.state().status_flash = "✓ Chat limpo (novo contexto iniciado)";
            app.state().terminal_logs.push_back("[mako] /clear — historico do chat limpo (contexto zerado)");
            sync_state();
            return true;
        }
        if (cmd_word == "/logs") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            const auto& logs = app.state().terminal_logs;
            if (logs.empty()) {
                append_chat_message(active_pid, wh::Role::Assistant, "(sem logs internos nesta sessao)");
            } else {
                size_t start = logs.size() > 25 ? (logs.size() - 25) : 0;
                std::ostringstream oss;
                oss << "Logs recentes do MAKO (" << (logs.size() - start) << "/" << logs.size() << "):";
                for (size_t i = start; i < logs.size(); ++i) {
                    oss << "\n  " << logs[i];
                }
                append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            }
            return true;
        }
        if (cmd_word == "/setup") {
            app.open_setup_modal();
            return true;
        }
        if (cmd_word == "/fk" || cmd_word == "/agenfk") {
            refresh_agenfk_board();
            app.open_agenfk_modal();
            return true;
        }
        if (cmd_word == "/memory" || cmd_word == "/mem") {
            refresh_memory_view();
            app.open_memory_modal();
            return true;
        }
        if (cmd_word == "/models" || cmd_word == "/model") {
            refresh_model_picker_items(false);
            if (!rest.empty()) {
                std::string qlow = lower_copy(rest);
                int exact_idx = -1;
                std::vector<int> ready_matches;
                const auto& items = app.state().model_picker_items;
                for (int i = 0; i < static_cast<int>(items.size()); ++i) {
                    std::string mlow = lower_copy(items[static_cast<size_t>(i)].model_id);
                    if (mlow == qlow) {
                        exact_idx = i;
                        if (items[static_cast<size_t>(i)].ready) break;
                    }
                    if (items[static_cast<size_t>(i)].ready && mlow.find(qlow) != std::string::npos) {
                        ready_matches.push_back(i);
                    }
                }
                int chosen_idx = (exact_idx >= 0) ? exact_idx
                                                  : (ready_matches.size() == 1 ? ready_matches.front() : -1);
                if (chosen_idx >= 0 && app.on_open_model_pane) {
                    const auto& it = items[static_cast<size_t>(chosen_idx)];
                    app.on_open_model_pane(it.profile_id, it.model_id);
                    append_chat_message(active_pid, wh::Role::Assistant,
                                        "Modelo alterado para **" + app.state().model_label + "** (" +
                                            it.provider_label + ").");
                    return true;
                }
                app.open_model_picker_modal();
                app.state().model_picker_query = rest;
                app.state().model_picker_sel   = 0;
                return true;
            }
            app.open_model_picker_modal();
            return true;
        }
        if (cmd_word == "/connect" || cmd_word == "/server") {
            if (rest.empty()) {
                app.open_add_server_modal();
                return true;
            }
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (app.on_add_remote_server) app.on_add_remote_server(rest);
            append_chat_message(active_pid, wh::Role::Assistant,
                                app.state().status_flash.empty() ? ("[server] configurado: " + rest)
                                                                 : app.state().status_flash);
            return true;
        }

        // 2. /mode [plan|manual|auto|full-auto]
        if (cmd_word == "/mode") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (rest.empty()) {
                append_chat_message(
                    active_pid, wh::Role::Assistant,
                    "Modo atual: [" + std::string(wh::execution_mode_name(current_exec_mode)) + "]\n"
                    "  • plan      — somente leitura (planejamento/analise)\n"
                    "  • manual    — pede aprovacao antes de editar arquivos ou rodar comandos\n"
                    "  • auto      — Full Auto: edita e executa comandos seguros sem perguntar (so pede aprovacao em destrutivos como rm -rf)\n"
                    "Atalhos: Shift+Tab · clique em [MANUAL]/[MODO:...] · /mode auto · ou [safety] mode = \"auto\" em warp-harness.toml");
                return true;
            }
            std::string arg = lower_copy(rest);
            int m = -1;
            if (arg == "plan" || arg == "0")                                       m = 0;
            else if (arg == "manual" || arg == "1")                                m = 1;
            else if (arg == "auto" || arg == "full" || arg == "full-auto" || arg == "2") m = 2;
            if (m < 0) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "Modo desconhecido '" + rest + "'. Use: /mode plan | manual | auto");
                return true;
            }
            app.set_execution_mode(m);
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "Modo alterado -> [" + std::string(wh::execution_mode_name(current_exec_mode)) +
                    "] · Disciplina: " + gamification.current_identity().icon + " " +
                    gamification.current_identity().name +
                    (app.state().gamification_badge.empty() ? "" : ("\n" + app.state().gamification_badge)));
            return true;
        }

        // 3. /gamify [off|minimal|full]
        if (cmd_word == "/gamify") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (rest.empty()) {
                append_chat_message(
                    active_pid, wh::Role::Assistant,
                    "Gamification atual: " +
                        std::string(wh::ecosystem::gamification_mode_name(gamification.mode())) +
                        "\nBadge: " + (app.state().gamification_badge.empty() ? "(off)" : app.state().gamification_badge) +
                        "\nUso: /gamify off | minimal | full");
                return true;
            }
            std::string arg = lower_copy(rest);
            if (arg != "off" && arg != "minimal" && arg != "full") {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "Modo desconhecido '" + rest + "'. Use: /gamify off | minimal | full");
                return true;
            }
            auto gm = wh::ecosystem::parse_gamification_mode(arg);
            {
                std::lock_guard<std::mutex> mlk(state_meta_mu_);
                gamification.set_mode(gm);
            }
            app.state().gamification_badge = format_gamification_badge_now();
            app.state().status_flash = "Gamification -> " + std::string(wh::ecosystem::gamification_mode_name(gm));
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "Gamification -> " + std::string(wh::ecosystem::gamification_mode_name(gm)) +
                    (app.state().gamification_badge.empty() ? " (badge oculto)" : ("\n" + app.state().gamification_badge)));
            return true;
        }

        // 4. /cd [dir]
        if (cmd_word == "/cd") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            std::string dir_arg = rest.empty() ? "~" : rest;
            std::string cerr;
            if (change_active_directory(dir_arg, &cerr)) {
                const auto& st = app.state();
                append_chat_message(
                    active_pid, wh::Role::Assistant,
                    "cwd -> " + st.workspace_dir + "\nRepo: " + st.repo_name + " [" + st.branch + "] · Remote: " +
                        st.git_remote_label);
            } else {
                append_chat_message(active_pid, wh::Role::Assistant, "[cd] " + cerr);
            }
            return true;
        }

        // 5. /skills | /skill [name [extra]]
        if (cmd_word == "/skills" || (cmd_word == "/skill" && rest.empty())) {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            auto skills = eng ? eng->skills() : wh::discover_skills(cwd);
            std::ostringstream oss;
            oss << "Progressive SKILL.md (" << skills.size() << " descobertas · "
                << wh::format_skills_source_summary(skills) << "):";
            if (skills.empty()) {
                oss << "\n  (nenhuma SKILL.md encontrada em .claude/.codex/.pi/.agents/~/projects/skills)";
            } else {
                for (const auto& s : skills) {
                    oss << "\n  • /skill " << s.name << " [" << s.source << "] (~" << s.summary_tokens << " tok) — " << s.description;
                }
            }
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }
        if (cmd_word == "/skill" && !rest.empty() && eng) {
            size_t sp2 = rest.find_first_of(" \t");
            std::string sname = (sp2 == std::string::npos) ? rest : rest.substr(0, sp2);
            std::string extra = (sp2 == std::string::npos) ? "" : wh::trim_ws(rest.substr(sp2 + 1));
            if (const auto* sk = wh::find_skill_by_name(eng->skills(), sname)) {
                std::string body = wh::load_skill_body(*sk);
                app.state().terminal_logs.push_back(
                    "[skill] carregado '" + sk->name + "' (" + std::to_string(body.size()) + " bytes)");
                std::string full_prompt = "Apply skill '" + sk->name + "':\n" + body;
                if (!extra.empty()) full_prompt += "\n\nUser request:\n" + extra;
                start_async_llm_turn(active_pid, full_prompt);
            } else {
                append_chat_message(active_pid, wh::Role::User, trimmed);
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[skill] nao encontrado: '" + sname + "' (use /skills para listar)");
            }
            return true;
        }

        // 6. /mcp | /mcps | /connectors | /conectores | /integracoes
        //    - /mcp (sem args) ou /connectors modal -> abre modal interativo (mesmo do botao [MCP:N] e F7)
        //    - /mcps, /connectors, /conectores, /integracoes, /mcp list -> lista todos os MCPs e conectores Frontier
        if (cmd_word == "/mcp" || cmd_word == "/mcps" ||
            cmd_word == "/connectors" || cmd_word == "/conectores" || cmd_word == "/integracoes") {
            refresh_integrations();
            const bool is_list_alias = (cmd_word != "/mcp");
            if ((cmd_word == "/mcp" && rest.empty()) || rest == "modal" || rest == "ui") {
                app.open_mcp_modal();
                app.state().status_flash = "MCPs & Conectores: clique/Enter p/ conectar · [a] locais · [r] redescobrir · [h] ajuda IA";
                return true;
            }
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if ((is_list_alias && rest.empty()) || rest == "list" || rest == "ls") {
                std::vector<const wh::IntegrationEntry*> stdio_mcps;
                std::vector<const wh::IntegrationEntry*> remote_connectors;
                std::vector<const wh::IntegrationEntry*> other_integs;
                for (const auto& it : app.state().integrations) {
                    if (it.kind == "mcp") {
                        const bool is_remote =
                            it.command_or_target.rfind("https://", 0) == 0 ||
                            it.command_or_target.rfind("http://", 0) == 0;
                        if (is_remote) remote_connectors.push_back(&it);
                        else           stdio_mcps.push_back(&it);
                    } else {
                        other_integs.push_back(&it);
                    }
                }
                std::ostringstream oss;
                oss << "MCPs & Conectores Frontier (" << app.state().integrations.size()
                    << " total · " << stdio_mcps.size() << " stdio · "
                    << remote_connectors.size() << " HTTP/SSE · "
                    << other_integs.size() << " integracoes):";
                if (!remote_connectors.empty()) {
                    oss << "\n\n[Conectores Frontier HTTP/SSE/OAuth (" << remote_connectors.size() << ")]";
                    for (const auto* it : remote_connectors) {
                        const char* dot = it->connected ? "●" : (it->enabled ? "○" : "✗");
                        oss << "\n  " << dot << " " << it->name << " [" << it->source << "] "
                            << it->status_text << " · " << redact_mcp_target(it->command_or_target);
                    }
                }
                if (!stdio_mcps.empty()) {
                    oss << "\n\n[Servidores MCP Locais stdio (" << stdio_mcps.size() << ")]";
                    for (const auto* it : stdio_mcps) {
                        const char* dot = it->connected ? "●" : (it->enabled ? "○" : "✗");
                        oss << "\n  " << dot << " " << it->name << " [" << it->source << "] "
                            << it->status_text << " · " << redact_mcp_target(it->command_or_target);
                    }
                }
                if (!other_integs.empty()) {
                    oss << "\n\n[Motores & Integracoes (" << other_integs.size() << ")]";
                    for (const auto* it : other_integs) {
                        const char* dot = it->connected ? "●" : (it->enabled ? "○" : "✗");
                        oss << "\n  " << dot << " " << it->name << " [" << it->kind << "] "
                            << it->status_text << " · " << redact_mcp_target(it->command_or_target);
                    }
                }
                if (eng) {
                    auto mcp_idx = eng->tools().get_mcp_compact_index();
                    oss << "\n\nTools MCP conectadas (" << mcp_idx.size() << "):";
                    for (const auto& [tname, tsum] : mcp_idx) {
                        oss << "\n  • " << tname << " — " << tsum;
                    }
                }
                oss << "\n\nDica: clique em [MCP] no topo (ou digite /mcp / F7) para gerenciar, ou use /mcp connect <nome>.";
                append_chat_message(active_pid, wh::Role::Assistant, oss.str());
                return true;
            }
            if (rest.rfind("disconnect ", 0) == 0 && eng && eng->tools().mcp_manager()) {
                std::string sname = wh::trim_ws(rest.substr(11));
                eng->tools().mcp_manager()->disconnect_server(sname);
                sync_mcp_runtime_status_into_integrations();
                append_chat_message(active_pid, wh::Role::Assistant, "[mcp] desconectado: '" + sname + "'");
                sync_state();
                return true;
            }
            if (rest.rfind("trust ", 0) == 0 && eng && eng->tools().mcp_manager()) {
                std::string sname = wh::trim_ws(rest.substr(6));
                bool ok = eng->tools().mcp_manager()->set_server_trusted(sname, true);
                append_chat_message(active_pid, wh::Role::Assistant,
                                    ok ? ("[mcp] servidor '" + sname + "' marcado como trusted nesta sessao.")
                                       : ("[mcp] servidor nao encontrado: '" + sname + "'"));
                return true;
            }
            if (rest.rfind("connect ", 0) == 0 && eng && eng->tools().mcp_manager()) {
                std::string sname = wh::trim_ws(rest.substr(8));
                std::string merr;
                bool ok = eng->tools().mcp_manager()->connect_server(sname, 5000, &merr);
                if (!ok) {
                    append_chat_message(active_pid, wh::Role::Assistant,
                                        "[mcp] falha ao conectar '" + sname + "': " + merr);
                } else {
                    auto tools = eng->tools().mcp_manager()->all_discovered_tools();
                    std::ostringstream oss;
                    oss << "[mcp] conectado a '" << sname << "' — tools disponiveis:";
                    for (const auto& t : tools) {
                        if (t.server == sname) {
                            oss << "\n  • " << t.qualified_name << " — " << t.description;
                        }
                    }
                    append_chat_message(active_pid, wh::Role::Assistant, oss.str());
                }
                return true;
            }
            if (rest.rfind("search ", 0) == 0 || rest == "search") {
                std::string q = (rest.size() > 7) ? wh::trim_ws(rest.substr(7)) : "";
                std::ostringstream oss;
                oss << "MCP Search ('" << q << "'):";
                if (eng) {
                    auto tr = eng->tools().tool_search(q);
                    oss << "\n" << (tr.output.empty() ? "(sem resultados no registro MCP)" : tr.output);
                }
                int matched_int = 0;
                std::string ql = lower_copy(q);
                for (const auto& it : app.state().integrations) {
                    if (ql.empty() || lower_copy(it.name).find(ql) != std::string::npos ||
                        lower_copy(it.kind).find(ql) != std::string::npos) {
                        oss << "\n  [int] " << it.name << " (" << it.status_text << ") · "
                            << redact_mcp_target(it.command_or_target);
                        ++matched_int;
                    }
                }
                if (matched_int == 0 && !eng) oss << "\n  (nenhuma correspondencia)";
                append_chat_message(active_pid, wh::Role::Assistant, oss.str());
                return true;
            }
            if (rest.rfind("call ", 0) == 0 && eng) {
                std::string call_rest = wh::trim_ws(rest.substr(5));
                size_t sp2 = call_rest.find_first_of(" \t");
                std::string tname = (sp2 == std::string::npos) ? call_rest : call_rest.substr(0, sp2);
                std::string targs = (sp2 == std::string::npos) ? "{}" : wh::trim_ws(call_rest.substr(sp2 + 1));
                if (targs.empty()) targs = "{}";
                wh::ToolCall tc{"mcp_slash", tname, targs};
                auto tr = eng->tools().execute(tc, &eng->policy(), &eng->hooks(), false, nullptr,
                                               nullptr, nullptr, current_exec_mode);
                append_chat_message(
                    active_pid, wh::Role::Assistant,
                    "[mcp call " + tname + " · exit=" + std::to_string(tr.exit_code) + "]\n" +
                        (tr.output.empty() ? "(sem saida)" : tr.output));
                return true;
            }
            append_chat_message(active_pid, wh::Role::Assistant,
                                "Uso: /mcp | /mcp connect <srv> | /mcp trust <srv> | /mcp search <query> | /mcp call <tool> [json]");
            return true;
        }

        // 6a. /lsp | /lsp diag <file> | /lsp def <file> <line> <col> | /lsp sym <file|query>
        if (cmd_word == "/lsp") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (!eng || !eng->tools().lsp_manager()) {
                append_chat_message(active_pid, wh::Role::Assistant, "[lsp] gerenciador LSP indisponivel nesta sessao.");
                return true;
            }
            auto* lsp_mgr = eng->tools().lsp_manager();
            if (rest.empty()) {
                auto statuses = lsp_mgr->status();
                std::ostringstream oss;
                oss << "Servidores LSP detectados (" << statuses.size() << ", lazy on-demand):";
                for (const auto& s : statuses) {
                    const char* dot = s.running ? "●" : (s.installed ? "○" : "✗");
                    oss << "\n  " << dot << " " << s.language_id << " · " << s.binary;
                    if (s.running) {
                        oss << " [running pid=" << s.pid << "]";
                    } else if (s.installed) {
                        oss << " [installed: " << s.resolved_path << "]";
                    } else {
                        oss << " [not installed]";
                    }
                }
                oss << "\nUso: /lsp | /lsp diag <file> | /lsp def <file> <line> <col> | /lsp sym <file|query>";
                append_chat_message(active_pid, wh::Role::Assistant, oss.str());
                return true;
            }

            if (rest.rfind("diag ", 0) == 0) {
                std::string fpath = wh::trim_ws(rest.substr(5));
                wh::Json args = wh::Json::object();
                args["path"] = fpath;
                wh::ToolCall tc{"lsp_slash_diag", "lsp_diagnostics", args.dump()};
                auto tr = eng->tools().execute(tc, &eng->policy(), &eng->hooks(), false, nullptr,
                                               nullptr, nullptr, current_exec_mode);
                append_chat_message(
                    active_pid, wh::Role::Assistant,
                    "[lsp diag " + fpath + " · exit=" + std::to_string(tr.exit_code) + "]\n" +
                        (tr.output.empty() ? "(sem saida)" : tr.output));
                return true;
            }

            if (rest.rfind("def ", 0) == 0) {
                std::istringstream iss(wh::trim_ws(rest.substr(4)));
                std::string fpath;
                int line = 0;
                int col  = 0;
                if (!(iss >> fpath >> line >> col) || fpath.empty() || line < 1 || col < 1) {
                    append_chat_message(active_pid, wh::Role::Assistant,
                                        "Uso: /lsp def <file> <line> <col> (linha e coluna 1-based)");
                    return true;
                }
                wh::Json args = wh::Json::object();
                args["path"] = fpath;
                args["line"] = line;
                args["col"]  = col;
                wh::ToolCall tc{"lsp_slash_def", "lsp_definition", args.dump()};
                auto tr = eng->tools().execute(tc, &eng->policy(), &eng->hooks(), false, nullptr,
                                               nullptr, nullptr, current_exec_mode);
                append_chat_message(
                    active_pid, wh::Role::Assistant,
                    "[lsp def " + fpath + ":" + std::to_string(line) + ":" + std::to_string(col) +
                        " · exit=" + std::to_string(tr.exit_code) + "]\n" +
                        (tr.output.empty() ? "(sem saida)" : tr.output));
                return true;
            }

            if (rest.rfind("sym ", 0) == 0 || rest == "sym") {
                std::string arg = (rest.size() > 4) ? wh::trim_ws(rest.substr(4)) : "";
                wh::Json args = wh::Json::object();
                bool is_file = false;
                if (!arg.empty() && wh::SafetyPolicy::is_path_within_workspace(eng->tools().workspace_dir(), arg)) {
                    std::error_code ec;
                    std::filesystem::path full = std::filesystem::path(arg).is_absolute()
                                                     ? std::filesystem::path(arg)
                                                     : (std::filesystem::path(eng->tools().workspace_dir()) / arg);
                    if (std::filesystem::is_regular_file(full, ec)) {
                        is_file = true;
                    }
                }
                if (is_file) {
                    args["path"] = arg;
                } else {
                    args["query"] = arg;
                }
                wh::ToolCall tc{"lsp_slash_sym", "lsp_symbols", args.dump()};
                auto tr = eng->tools().execute(tc, &eng->policy(), &eng->hooks(), false, nullptr,
                                               nullptr, nullptr, current_exec_mode);
                append_chat_message(
                    active_pid, wh::Role::Assistant,
                    "[lsp sym " + arg + " · exit=" + std::to_string(tr.exit_code) + "]\n" +
                        (tr.output.empty() ? "(sem saida)" : tr.output));
                return true;
            }

            append_chat_message(active_pid, wh::Role::Assistant,
                                "Uso: /lsp | /lsp diag <file> | /lsp def <file> <line> <col> | /lsp sym <file|query>");
            return true;
        }

        // 6b. /bg <cmd> | /jobs | /bg-kill <id> (Sprint P1 PTY background shell)
        if (cmd_word == "/bg") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (rest.empty()) {
                append_chat_message(active_pid, wh::Role::Assistant, "Uso: /bg <comando> (ex: /bg make test)");
                return true;
            }
            if (current_exec_mode == wh::AgentExecutionMode::Plan) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[bg] bloqueado no modo PLAN (mude com Shift+Tab para MANUAL ou AUTO)");
                return true;
            }
            std::string ws_dir = eng ? eng->config().workspace_dir : cfg.workspace_dir;
            auto sec_eval = wh::SecurityModePolicy::evaluate_tool(
                cfg.security_mode, "run_command", "", ws_dir);
            if (sec_eval.action != wh::HookDecision::Allow) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[bg] comando bloqueado pelo modo de seguranca (" +
                                        std::string(wh::security_mode_name(cfg.security_mode)) + "): " +
                                        sec_eval.reason);
                return true;
            }
            if (eng && eng->policy().mode() == wh::SafetyMode::ReadOnly) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[bg] comando bloqueado no modo ReadOnly.");
                return true;
            }
            if (is_destructive_shell_command(rest)) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[bg] comando destrutivo bloqueado em background: " + rest);
                return true;
            }
            std::string berr;
#ifdef _WIN32
            std::string jid;
            berr = "PTY background jobs requerem Linux/macOS (use !cmd para execucao direta no Windows)";
#else
            std::string jid = pty_shells.start_job(rest, ws_dir, &berr);
#endif
            if (jid.empty()) {
                append_chat_message(active_pid, wh::Role::Assistant, "[bg] falha ao iniciar: " + berr);
            } else {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[bg] iniciado job PTY '" + jid + "': " + rest + " (use /jobs para acompanhar)");
            }
            return true;
        }
        if (cmd_word == "/jobs") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
#ifdef _WIN32
            append_chat_message(active_pid, wh::Role::Assistant, "[jobs] PTY background jobs disponiveis apenas no Linux/macOS.");
            return true;
#else
            auto jobs = pty_shells.list_jobs();
            if (jobs.empty()) {
                append_chat_message(active_pid, wh::Role::Assistant, "[jobs] nenhum job PTY em background.");
                return true;
            }
            std::ostringstream oss;
            oss << "PTY Background Jobs (" << jobs.size() << "):";
            for (const auto& j : jobs) {
                std::string delta;
                bool running = j.running;
                int ec = j.exit_code;
                (void)pty_shells.poll_job(j.job_id, delta, running, ec);
                oss << "\n  • " << j.job_id << " [" << (running ? "running" : ("exit=" + std::to_string(ec)))
                    << "] " << j.command;
                if (!delta.empty()) {
                    if (delta.size() > 240) delta = delta.substr(delta.size() - 240);
                    oss << "\n    ↳ " << delta;
                }
            }
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
#endif
        }
        if (cmd_word == "/bg-kill") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
#ifdef _WIN32
            bool ok = false;
#else
            bool ok = !rest.empty() && pty_shells.kill_job(rest);
#endif
            append_chat_message(active_pid, wh::Role::Assistant,
                                ok ? ("[bg] encerrado job '" + rest + "'.")
                                   : ("[bg] job nao encontrado: '" + rest + "'"));
            return true;
        }

        // 6b2. /hicache & /savings (0 tokens LLM — WarpGrid HiCache & Frontier savings telemetry)
        if (cmd_word == "/hicache") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (eng) eng->poll_warpgrid_status(false);
            const auto cs = eng ? eng->cockpit().snapshot() : app.state().cockpit;
            std::ostringstream oss;
            oss << "WarpGrid HiCache Guardrail (" << (cs.warpgrid_connected ? "CONECTADO" : "offline") << "):\n";
            if (cs.kv_blocks_total > 0) {
                oss << "  • Tier ativo:     " << (cs.hicache_tier.empty() ? "T1-VRAM" : cs.hicache_tier)
                    << " · Formato KV: " << (cs.hicache_kv_format.empty() ? "auto" : cs.hicache_kv_format);
                if (cs.hicache_kv_compression > 0.1f) {
                    char cbuf[32];
                    std::snprintf(cbuf, sizeof(cbuf), " (%.2fx vs BF16)", cs.hicache_kv_compression);
                    oss << cbuf;
                }
                oss << "\n  • Blocos KV:      " << cs.kv_blocks_used << " / " << cs.kv_blocks_total
                    << " (" << static_cast<int>(cs.hicache_usage_pct + 0.5f) << "% · "
                    << cs.hicache_block_size << " tok/blk)\n"
                    << "  • Capacidade KV:  " << cs.hicache_token_capacity << " tok total"
                    << " · Slot budget: " << cs.hicache_slot_token_budget << " tok"
                    << " (" << cs.hicache_max_slots << " slot)\n"
                    << "  • Teto seguro N2: " << cs.hicache_safe_token_limit << " tok"
                    << " (compacta @" << static_cast<int>(cfg.hicache_compact_pct)
                    << "% · auto-handoff @" << static_cast<int>(cfg.hicache_handoff_pct) << "%)\n"
                    << "  • Snapshots:      " << cs.hicache_prefix_snapshots
                    << " · KV Mem: " << cs.hicache_kv_total_mib << " MiB"
                    << " · SSD Cache: " << (cs.ssd_cache_enabled ? "ON" : "OFF") << "\n"
                    << "  • Auto-Handoffs:  " << cs.handoff_count << " total (" << cs.hicache_handoffs << " via HiCache)"
                    << " · Cache Hit: " << static_cast<int>(cs.cache_hit_pct + 0.5f) << "%";
            } else {
                oss << "  • Nenhum servidor WarpGrid com HiCache ativo nesta sessao.\n"
                    << "  • Protecao ativa via contexto efetivo: " << cs.ctx_used_tokens
                    << "/" << cs.ctx_effective_limit << " tok (auto-handoff @"
                    << static_cast<int>(cfg.auto_handoff_effective_pct) << "%).";
            }
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }
        if (cmd_word == "/savings") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            const auto cs = eng ? eng->cockpit().snapshot() : app.state().cockpit;
            const uint64_t total_saved = cs.tokens_saved_cache + cs.tokens_saved_compaction;
            std::ostringstream oss;
            oss << "MAKO Economia de Tokens & Custo (" << (cs.model_name.empty() ? cfg.model_name : cs.model_name) << "):\n"
                << "  • Prompt/HiCache Hit:    " << static_cast<int>(cs.cache_hit_pct + 0.5f)
                << "% (" << cs.total_cached_tokens << " tok reutilizados · 0 mutacoes Zone 1: "
                << (cs.prefix_mutations == 0 ? "OK" : "BREAK") << ")\n"
                << "  • Economizados (Cache):  " << cs.tokens_saved_cache << " tok efetivos\n"
                << "  • Economizados (N0/N2):  " << cs.tokens_saved_compaction << " tok (pruned="
                << cs.artifacts_pruned << " · handoffs=" << cs.handoff_count << ")\n"
                << "  • Total economizado:     " << total_saved << " tok · Estimativa: "
                << wh::CockpitEngine::format_usd_cost(cs.usd_saved_total) << " salvos\n"
                << "  • Tecnicas ativas:       Zone 1 64-tok freeze + sticky prompt_cache_key + "
                << "Anthropic 3-breakpoints + deferred schemas + ContextMode 70-92% + HiCache N0/N2.";
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }

        // 6c. /harness2 [status|init [domain]|learn <sit>|<lesson>[|<evidence>]|evolve <task>]
        if (cmd_word == "/harness2" || cmd_word == "/h2") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (!eng) {
                append_chat_message(active_pid, wh::Role::Assistant, "(nenhum AgentEngine ativo nesta pane)");
                return true;
            }
            std::string sub_cmd = rest;
            std::string sub_arg;
            const size_t sp = rest.find(' ');
            if (sp != std::string::npos) {
                sub_cmd = rest.substr(0, sp);
                sub_arg = wh::trim_ws(rest.substr(sp + 1));
            }
            for (char& c : sub_cmd) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

            if (sub_cmd.empty() || sub_cmd == "status") {
                append_chat_message(active_pid, wh::Role::Assistant, eng->harness2().format_status_report());
                return true;
            }
            if (sub_cmd == "init") {
                std::string dom = sub_arg.empty() ? "auto" : sub_arg;
                std::string herr;
                if (eng->harness2().init_scaffold(dom, false, &herr)) {
                    eng->set_workspace_dir(cwd);
                    append_chat_message(
                        active_pid, wh::Role::Assistant,
                        "[harness2] Scaffold 8-arquivos inicializado em .mako/harness/!\n\n" +
                            eng->harness2().format_status_report());
                } else {
                    append_chat_message(active_pid, wh::Role::Assistant,
                                        "[harness2] Falha ao inicializar scaffold: " + herr);
                }
                return true;
            }
            if (sub_cmd == "learn") {
                const size_t p1 = sub_arg.find('|');
                if (p1 == std::string::npos) {
                    append_chat_message(
                        active_pid, wh::Role::Assistant,
                        "Uso: /harness2 learn <situacao> | <licao> [| <evidencia>]");
                    return true;
                }
                std::string sit = wh::trim_ws(sub_arg.substr(0, p1));
                std::string rem = wh::trim_ws(sub_arg.substr(p1 + 1));
                std::string les = rem;
                std::string ev;
                const size_t p2 = rem.find('|');
                if (p2 != std::string::npos) {
                    les = wh::trim_ws(rem.substr(0, p2));
                    ev  = wh::trim_ws(rem.substr(p2 + 1));
                }
                std::string lerr;
                if (eng->harness2().record_lesson(sit, les, ev, &lerr)) {
                    append_chat_message(
                        active_pid, wh::Role::Assistant,
                        "[harness2] Licao gravada em .mako/harness/EXPERIENCE.md (" +
                            std::to_string(eng->harness2().load_lessons().size()) +
                            " licoes ativas · injecao automatica em Zone 3).");
                } else {
                    append_chat_message(active_pid, wh::Role::Assistant,
                                        "[harness2] Erro ao gravar licao: " + lerr);
                }
                return true;
            }
            if (sub_cmd == "evolve") {
                if (sub_arg.empty()) {
                    append_chat_message(active_pid, wh::Role::Assistant,
                                        "Uso: /harness2 evolve <tarefa-sonda>");
                    return true;
                }
                start_async_harness2_evolve(active_pid, eng, sub_arg);
                return true;
            }
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "Subcomandos /harness2:\n"
                "  /harness2 status                                  Estado dos 8 arquivos + EXPERIENCE.md\n"
                "  /harness2 init [auto|warpgrid|studio3d|letsmarketing|mako]\n"
                "  /harness2 learn <situacao> | <licao> [| <evid>]   Registra licao em EXPERIENCE.md\n"
                "  /harness2 evolve <tarefa-sonda>                   Ciclo Propose -> Probe -> Compose");
            return true;
        }

        // 6d. /agents (Antigravity-style specialist subagent roster)
        if (cmd_word == "/agents") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (!eng) {
                append_chat_message(active_pid, wh::Role::Assistant, "(nenhum AgentEngine ativo nesta pane)");
                return true;
            }
            auto specs = eng->harness2().list_subagents();
            std::ostringstream oss;
            oss << "MAKO Specialist Subagents (" << specs.size() << " disponiveis — built-in + .mako/harness + ~/projects/skills/agents):";
            for (const auto& sp : specs) {
                oss << "\n  • " << sp.id << " [" << (sp.read_only ? "read-only" : "worktree")
                    << " · " << sp.source << "] — " << sp.description;
            }
            oss << "\n\nUse: /subagent <role> <tarefa>  (ex: /subagent research mapear modulo X)";
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }

        // 6e. /subagent [list | <role> <tarefa> | <tarefa>] (Antigravity specialist + Sprint P1 worktree)
        if (cmd_word == "/subagent") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (rest.empty() || !eng) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "Uso: /subagent [role] <tarefa>  (ou /subagent list / /agents para listar especialistas)");
                return true;
            }
            std::string first_tok = rest;
            std::string after_tok;
            const size_t sp = rest.find(' ');
            if (sp != std::string::npos) {
                first_tok = rest.substr(0, sp);
                after_tok = wh::trim_ws(rest.substr(sp + 1));
            }
            std::string low_first = first_tok;
            for (char& c : low_first) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (low_first == "list") {
                auto specs = eng->harness2().list_subagents();
                std::ostringstream oss;
                oss << "Especialistas disponiveis (" << specs.size() << "):";
                for (const auto& s : specs) {
                    oss << "\n  • " << s.id << " [" << (s.read_only ? "read-only" : "worktree") << "] — " << s.description;
                }
                append_chat_message(active_pid, wh::Role::Assistant, oss.str());
                return true;
            }

            wh::SpecialistSubagentSpec matched_spec;
            if (!after_tok.empty() && eng->harness2().find_subagent(first_tok, matched_spec)) {
                if (!matched_spec.read_only && current_exec_mode == wh::AgentExecutionMode::Plan) {
                    append_chat_message(active_pid, wh::Role::Assistant,
                                        "[subagent:" + matched_spec.id + "] especialista de escrita bloqueado no modo PLAN "
                                        "(mude com Shift+Tab para MANUAL/AUTO, ou use um especialista read-only como 'research'/'verifier')");
                    return true;
                }
                start_async_specialist_subagent(active_pid, eng, matched_spec.id, after_tok, matched_spec.read_only);
                return true;
            }

            if (current_exec_mode == wh::AgentExecutionMode::Plan) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[subagent] bloqueado no modo PLAN (mude com Shift+Tab para MANUAL ou AUTO, ou use /subagent research <tarefa>)");
                return true;
            }
            start_async_subagent_task(active_pid, eng, rest);
            return true;
        }

        // 7. /tools
        if (cmd_word == "/tools") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            std::ostringstream oss;
            if (eng) {
                auto idx = eng->tools().get_compact_tool_index(true);
                auto mem_schemas = eng->memory().tool_schemas_json();
                oss << "MAKO Native Tools (" << (idx.size() + mem_schemas.size())
                    << " ativas · modo " << wh::execution_mode_name(current_exec_mode) << "):";
                for (const auto& [name, desc] : idx) {
                    oss << "\n  • " << name << " — " << desc;
                }
                for (const auto& [mname, _] : mem_schemas) {
                    oss << "\n  • " << mname << " — Sovereign 4-layer memory tool";
                }
            } else {
                oss << "(nenhum AgentEngine ativo nesta pane)";
            }
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }

        // 8. /tree (MakoStore DAG)
        if (cmd_word == "/tree") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (!mako_store.is_open()) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[tree] MakoStore indisponivel (workspace somente leitura ou demo).");
                return true;
            }
            std::vector<wh::storage::TurnRecord> branch;
            std::string tip_id;
            {
                std::lock_guard<std::mutex> mlk(state_meta_mu_);
                tip_id = store_last_turn_id;
            }
            if (!tip_id.empty()) {
                branch = mako_store.get_branch_path(tip_id);
            } else {
                auto page = mako_store.read_session_page(store_session_id, 0, 65536);
                branch = std::move(page.turns);
            }
            std::ostringstream oss;
            oss << "Session DAG (" << store_session_id << " · " << branch.size() << " turns em .mako/mako.db):";
            if (branch.empty()) {
                oss << "\n  (sessao ainda sem turns gravados)";
            } else {
                size_t start = branch.size() > 16 ? (branch.size() - 16) : 0;
                for (size_t i = start; i < branch.size(); ++i) {
                    const auto& tr = branch[i];
                    oss << "\n  " << (i + 1 == branch.size() ? "● " : "├─") << tr.id
                        << " [" << tr.role << "] " << compact_snippet(tr.content, 68);
                }
            }
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }

        // 9. /fork [turn_id]
        if (cmd_word == "/fork") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (!mako_store.is_open()) {
                append_chat_message(active_pid, wh::Role::Assistant, "[fork] MakoStore indisponivel.");
                return true;
            }
            std::string target_id = rest;
            if (target_id.empty()) {
                std::lock_guard<std::mutex> mlk(state_meta_mu_);
                target_id = store_last_turn_id;
            }
            if (target_id.empty()) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[fork] Nenhum turn anterior para bifurcar (envie um prompt ou passe /fork <turn_id>).");
                return true;
            }
            std::string ferr;
            auto forked = mako_store.fork_from(target_id, "system", "[branch fork from " + target_id + "]",
                                               "", "", &ferr);
            if (!forked) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[fork] Falha ao bifurcar '" + target_id + "': " + ferr);
                return true;
            }
            {
                std::lock_guard<std::mutex> mlk(state_meta_mu_);
                store_last_turn_id = forked->id;
            }
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[fork] Novo ramo criado: " + forked->id + " (pai: " + target_id + ")");
            return true;
        }

        // 10. /search <query> (FTS5 cross-session search)
        if (cmd_word == "/search") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (!mako_store.is_open()) {
                append_chat_message(active_pid, wh::Role::Assistant, "[search] MakoStore indisponivel.");
                return true;
            }
            if (rest.empty()) {
                append_chat_message(active_pid, wh::Role::Assistant, "Uso: /search <termos FTS5>");
                return true;
            }
            auto hits = mako_store.search_fts(rest, 10);
            std::ostringstream oss;
            oss << "FTS5 Search ('" << rest << "' · " << hits.size() << " resultados):";
            if (hits.empty()) {
                oss << "\n  (nenhum resultado encontrado)";
            } else {
                for (size_t i = 0; i < hits.size(); ++i) {
                    oss << "\n  " << (i + 1) << ". [" << hits[i].session_id << "/" << hits[i].turn_id
                        << " · " << hits[i].role << "] " << compact_snippet(hits[i].snippet, 80);
                }
            }
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }

        // 10b. /resume [session_id|turn_id] (SQLite MakoStore session restoration — H8 + H9)
        if (cmd_word == "/resume") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (!mako_store.is_open()) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[resume] MakoStore indisponivel (workspace somente leitura ou demo).");
                return true;
            }
            const std::string requested = wh::trim_ws(rest);
            if (!restore_session_into_pane(active_pid, requested, /*is_startup=*/false)) {
                if (requested.empty() || requested == "last" || requested == "latest") {
                    append_chat_message(active_pid, wh::Role::Assistant,
                                        "[resume] No previous session found for this workspace; starting fresh.");
                } else {
                    append_chat_message(active_pid, wh::Role::Assistant,
                                        "[resume] Sessao ou turn nao encontrado em .mako/mako.db: " + requested);
                }
            }
            return true;
        }

        // 11. /handoff & /pickup (clear-pickup N2)
        if (cmd_word == "/handoff") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (!eng) {
                append_chat_message(active_pid, wh::Role::Assistant, "[handoff] Nenhum AgentEngine ativo.");
                return true;
            }
            wh::AgentEngine::TurnCallbacks cb;
            cb.on_log = [this](const std::string& l) { app.state().terminal_logs.push_back(l); };
            auto pkt = eng->trigger_handoff(cb);
            ttsr_engine.reset_session();
            if (mako_store.is_open()) {
                wh::storage::HandoffRecord hr;
                hr.session_id    = store_session_id;
                hr.file_path     = pkt.file_path;
                hr.git_branch    = pkt.git.branch;
                hr.git_head      = pkt.git.head_sha;
                hr.tokens_before = static_cast<int64_t>(pkt.prev_ctx_tokens);
                hr.tokens_after  = static_cast<int64_t>(pkt.new_ctx_tokens);
                hr.created_ms    = steady_now_ms();
                (void)mako_store.record_handoff(hr);
            }
            {
                std::lock_guard<std::mutex> mlk(state_meta_mu_);
                gamification.record_verified_milestone(
                    wh::ecosystem::MilestoneKind::HandoffClean, true,
                    pkt.file_path.empty() ? ("handoff-" + std::to_string(pkt.seq)) : pkt.file_path,
                    steady_now_ms());
            }
            sync_state();
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "[handoff N2 #" + std::to_string(pkt.seq) + "] " +
                    std::to_string(pkt.prev_ctx_tokens) + " -> " + std::to_string(pkt.new_ctx_tokens) +
                    " tok (Zone 1 prefix preservado)\nArquivo: " + pkt.file_path);
            return true;
        }
        if (cmd_word == "/pickup") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (!eng) {
                append_chat_message(active_pid, wh::Role::Assistant, "[pickup] Nenhum AgentEngine ativo.");
                return true;
            }
            auto pk = eng->auto_pickup_latest_handoff(true);
            sync_state();
            if (pk.found) {
                append_chat_message(
                    active_pid, wh::Role::Assistant,
                    "[pickup N2] Retomado: " + pk.handoff_file + " (~" +
                        std::to_string(pk.est_tokens) + " tok injetados em Zone 2 · " +
                        (pk.drift_summary.empty() ? "clean" : pk.drift_summary) + ")");
            } else {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[pickup] Nenhum handoff encontrado em .mako/handoffs ou .harness/handoffs.");
            }
            return true;
        }

        // 11b. /step & /steps [add|done|start|fail|toggle|clear|<titulo>]
        if ((cmd_word == "/step" || cmd_word == "/steps") && eng) {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            auto steps = eng->ledger().plan_steps();
            if (rest.empty()) {
                app.state().sidebar_subtab = 1;
                if (steps.empty()) {
                    append_chat_message(
                        active_pid, wh::Role::Assistant,
                        "[steps] Nenhum passo registrado.\n"
                        "Uso: /step <titulo> | /step done <N> | /step start <N> | /step toggle <N> | /step clear");
                } else {
                    std::ostringstream oss;
                    oss << "Passos (" << steps.size() << "):";
                    for (size_t i = 0; i < steps.size(); ++i) {
                        const char* mk = "[ ]";
                        if (steps[i].status == wh::StepStatus::Done) mk = "[x]";
                        else if (steps[i].status == wh::StepStatus::InProgress) mk = "[>]";
                        else if (steps[i].status == wh::StepStatus::Failed) mk = "[!]";
                        else if (steps[i].status == wh::StepStatus::Skipped) mk = "[-]";
                        oss << "\n  " << (i + 1) << ". " << mk << " " << steps[i].title;
                    }
                    append_chat_message(active_pid, wh::Role::Assistant, oss.str());
                }
                return true;
            }
            std::string sub_cmd, sub_arg;
            {
                size_t sp = rest.find_first_of(" \t");
                if (sp == std::string::npos) {
                    sub_cmd = rest;
                } else {
                    sub_cmd = rest.substr(0, sp);
                    sub_arg = rest.substr(sp);
                    size_t a = sub_arg.find_first_not_of(" \t");
                    sub_arg = (a == std::string::npos) ? "" : sub_arg.substr(a);
                }
            }
            std::string sub_lc = sub_cmd;
            for (char& c : sub_lc) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

            if (sub_lc == "clear" || sub_lc == "limpar") {
                steps.clear();
                eng->ledger().set_plan_steps(steps);
                app.state().selected_step_idx = 0;
                app.state().steps_scroll = 0;
                sync_state();
                append_chat_message(active_pid, wh::Role::Assistant, "[steps] Checklist limpo.");
                return true;
            }
            auto update_idx = [&](const std::string& num_s, wh::StepStatus new_st, bool toggle_mode) -> bool {
                int idx = -1;
                try { idx = std::stoi(num_s) - 1; } catch (...) { idx = -1; }
                if (idx < 0 || idx >= static_cast<int>(steps.size())) return false;
                auto& s = steps[static_cast<size_t>(idx)];
                if (toggle_mode) {
                    if (s.status == wh::StepStatus::Pending) s.status = wh::StepStatus::InProgress;
                    else if (s.status == wh::StepStatus::InProgress) s.status = wh::StepStatus::Done;
                    else s.status = wh::StepStatus::Pending;
                } else {
                    s.status = new_st;
                }
                eng->ledger().set_plan_steps(steps);
                app.state().sidebar_subtab = 1;
                sync_state();
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[steps] #" + std::to_string(idx + 1) + " atualizado: " + s.title);
                return true;
            };
            if (sub_lc == "done" || sub_lc == "ok") {
                if (!update_idx(sub_arg, wh::StepStatus::Done, false)) {
                    append_chat_message(active_pid, wh::Role::Assistant, "[steps] Indice invalido. Use /step done <1..N>.");
                }
                return true;
            }
            if (sub_lc == "start" || sub_lc == "run") {
                if (!update_idx(sub_arg, wh::StepStatus::InProgress, false)) {
                    append_chat_message(active_pid, wh::Role::Assistant, "[steps] Indice invalido. Use /step start <1..N>.");
                }
                return true;
            }
            if (sub_lc == "fail") {
                if (!update_idx(sub_arg, wh::StepStatus::Failed, false)) {
                    append_chat_message(active_pid, wh::Role::Assistant, "[steps] Indice invalido. Use /step fail <1..N>.");
                }
                return true;
            }
            if (sub_lc == "toggle") {
                if (!update_idx(sub_arg, wh::StepStatus::Pending, true)) {
                    append_chat_message(active_pid, wh::Role::Assistant, "[steps] Indice invalido. Use /step toggle <1..N>.");
                }
                return true;
            }
            std::string title = (sub_lc == "add" && !sub_arg.empty()) ? sub_arg : rest;
            wh::PlanStep ps;
            ps.id     = "s" + std::to_string(steps.size() + 1);
            ps.title  = title;
            ps.status = wh::StepStatus::Pending;
            steps.push_back(std::move(ps));
            eng->ledger().set_plan_steps(steps);
            app.state().sidebar_subtab = 1;
            sync_state();
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[steps] Adicionado #" + std::to_string(steps.size()) + ": " + title);
            return true;
        }

        // 11c. /copy [code], /copy-mode, /zoom (Herdr ergonomics)
        if (cmd_word == "/copy") {
            std::string sub = rest;
            for (char& c : sub) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            app.copy_last_assistant_reply(sub == "code" || sub == "codigo");
            return true;
        }
        if (cmd_word == "/copy-mode" || cmd_word == "/copy-on-select") {
            app.toggle_copy_on_select();
            return true;
        }
        if (cmd_word == "/zoom") {
            app.toggle_zoom();
            return true;
        }

        // 12. /checkpoint [label] & /restore [id]
        if (cmd_word == "/checkpoint" || cmd_word == "/ckpt") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            std::string label = rest.empty() ? "manual" : rest;
            if (app.on_create_checkpoint) app.on_create_checkpoint(label);
            append_chat_message(active_pid, wh::Role::Assistant,
                                app.state().status_flash.empty() ? ("[ckpt] criado: " + label) : app.state().status_flash);
            return true;
        }
        if (cmd_word == "/restore") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            uint32_t cid = 0;
            if (!rest.empty()) {
                try { cid = static_cast<uint32_t>(std::stoul(rest)); } catch (...) { cid = 0; }
            } else if (!app.state().checkpoints.empty()) {
                cid = app.state().checkpoints.back().id;
            }
            if (cid == 0) {
                append_chat_message(active_pid, wh::Role::Assistant, "[restore] Nenhum checkpoint disponivel.");
                return true;
            }
            if (app.on_restore_checkpoint) app.on_restore_checkpoint(cid);
            append_chat_message(active_pid, wh::Role::Assistant,
                                app.state().status_flash.empty() ? ("[ckpt] restored #" + std::to_string(cid))
                                                                 : app.state().status_flash);
            return true;
        }

        // 13. /map, /send, /review, /help
        if (cmd_word == "/map" && eng) {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            auto rm = wh::build_compact_repo_map(eng->config().workspace_dir);
            wh::Attachment ma;
            ma.id = "repo-map";
            ma.kind = wh::AttachmentKind::TextSnippet;
            ma.display_name = "repo-map (" + std::to_string(rm.symbols_extracted) + " sym)";
            ma.text_content = rm.text;
            ma.size_bytes = rm.text.size();
            ma.est_tokens = rm.est_tokens;
            app.state().pending_attachments.push_back(std::move(ma));
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "[map] " + std::to_string(rm.files_scanned) + " arquivos, " +
                    std::to_string(rm.symbols_extracted) + " simbolos (~" +
                    std::to_string(rm.est_tokens) + " tok anexados ao proximo prompt)");
            return true;
        }
        {
            std::string target_pane, bus_body;
            if (wh::parse_slash_send(trimmed, target_pane, bus_body)) {
                append_chat_message(active_pid, wh::Role::User, trimmed);
                uint64_t mid = agent_bus.send(active_pid, target_pane, "peer", bus_body);
                if (target_pane == "*" || target_pane == "all") {
                    for (const auto& [pid, _] : pane_engines) {
                        if (pid != active_pid) space_mgr.append_pane_event(pid, "notice", "[from " + active_pid + "] " + bus_body);
                    }
                } else {
                    space_mgr.append_pane_event(target_pane, "notice", "[from " + active_pid + "] " + bus_body);
                }
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[bus #" + std::to_string(mid) + "] " + active_pid + " -> " + target_pane + ": " + bus_body);
                return true;
            }
        }
        if (cmd_word == "/review" && eng) {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            auto snap = eng->cockpit().snapshot();
            const wh::AccountProfile* cur = profile_mgr.get(snap.active_profile_id);
            wh::AccountProfile author = cur ? *cur : profile_mgr.resolve_for_pane("", "");
            auto reviewer = wh::select_cross_family_reviewer(author, profile_mgr.list());
            if (!reviewer) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[review] Nenhum perfil de familia diferente pronto (configure outra conta em F4).");
                return true;
            }
            auto gs = eng->ledger().capture_git_state();
            auto diff_res = wh::run_process_isolated("git", {"diff", "HEAD"}, eng->config().workspace_dir, {}, {}, "", nullptr, 8000);
            std::string bprompt = wh::build_blind_review_prompt(diff_res.stdout_data, gs.modified_files);
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[review] Dual-Author blind review via " + reviewer->label +
                                    " (" + wh::model_family_of(*reviewer) + " vs " + wh::model_family_of(author) + ")...");
            wh::HarnessConfig rcfg = wh::apply_profile_to_config(eng->config(), *reviewer);
            rcfg.execution_mode = wh::AgentExecutionMode::Plan;
            rcfg.safety_mode    = wh::SafetyMode::ReadOnly;
            auto rprov = opts.mock_mode ? nullptr : wh::create_provider_for_profile(*reviewer);
            wh::AgentEngine reng(rcfg, rprov);
            reng.set_execution_mode(wh::AgentExecutionMode::Plan);
            reng.set_max_tool_rounds(cfg.max_tool_rounds);
            auto rres = reng.run_turn(bprompt, {}, /*max_tool_rounds=*/-1, /*preview_edits=*/true);
            append_chat_message(active_pid, wh::Role::Assistant,
                                rres.ok ? ("[review]\n" + rres.assistant_text) : ("[review error] " + rres.error));
            return true;
        }
        if (cmd_word == "/dash" || cmd_word == "/dashboard") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            std::string sub = lower_copy(rest);
            std::string ep = eng ? eng->config().endpoint : cfg.endpoint;
            if (ep.empty()) ep = "http://127.0.0.1:8080";
            const std::string dash_url = build_warpgrid_dashboard_url(ep);
            const std::string port_str = extract_endpoint_port(ep);

            wh::warpgrid::WarpGridSnapshot wg_snap;
            wh::warpgrid::AdvisorActions   wg_act;
            {
                std::lock_guard<std::mutex> lk(wg_mu);
                wg_snap = wg_cached_snap;
                wg_act  = wg_cached_actions;
            }
            if (!opts.mock_mode && !wg_snap.online && is_loopback_http_endpoint(ep)) {
                wh::warpgrid::WarpGridTelemetryClient cli;
                std::string ferr;
                if (cli.fetch_status(ep, wg_snap, ferr, 250)) {
                    wh::warpgrid::WarpGridAdvisor adv;
                    wg_act = adv.evaluate(wg_snap);
                    std::lock_guard<std::mutex> lk(wg_mu);
                    wg_cached_snap    = wg_snap;
                    wg_cached_actions = wg_act;
                    ++wg_cached_seq;
                }
            }

            if (sub == "gui") {
                const char* disp = std::getenv("DISPLAY");
                const char* wayl = std::getenv("WAYLAND_DISPLAY");
                const bool has_gui = (disp && disp[0] != '\0') || (wayl && wayl[0] != '\0');
                const std::string dash_bin = find_mako_dash_binary();
                if (!has_gui) {
                    append_chat_message(
                        active_pid, wh::Role::Assistant,
                        "[dash gui] Sessao headless (DISPLAY/WAYLAND_DISPLAY ausente).\n"
                        "  Dashboard Web: " + (dash_url.empty() ? "(n/a)" : dash_url) + "\n"
                        "  SSH Tunnel:    ssh -L " + port_str + ":127.0.0.1:" + port_str + " <host>\n"
                        "  Dica: use /dash tui para ver o painel ASCII/Unicode no chat.");
                    return true;
                }
                if (dash_bin.empty()) {
                    append_chat_message(
                        active_pid, wh::Role::Assistant,
                        "[dash gui] Binario 'mako-dash' nao encontrado no PATH.\n"
                        "  Dashboard Web: " + (dash_url.empty() ? "(n/a)" : dash_url) + "\n"
                        "  Dica: use /dash tui para o painel no chat ou compile mako-dash.");
                    return true;
                }
                if (spawn_detached_process(dash_bin, {"--endpoint", ep})) {
                    append_chat_message(
                        active_pid, wh::Role::Assistant,
                        "[dash gui] Lancado " + dash_bin + " --endpoint " + ep +
                        "\n  Dashboard Web: " + (dash_url.empty() ? "(n/a)" : dash_url));
                } else {
                    append_chat_message(
                        active_pid, wh::Role::Assistant,
                        "[dash gui] Falha ao iniciar " + dash_bin + ". Use /dash tui ou abra " + dash_url);
                }
                return true;
            }

            if (sub == "tui") {
                const auto& ck = app.state().cockpit;
                const float kv_pct = wg_snap.online ? wg_snap.kv_usage_pct() : ck.kv_usage_pct;
                const float hit_pct = wg_snap.online ? (wg_snap.prefix_cache_hit_rate * 100.0f) : ck.cache_hit_pct;
                const float dec_tps = wg_snap.online ? wg_snap.decode_tps : ck.decode_tok_s;
                const uint64_t vram = wg_snap.online ? wg_snap.vram_used_mib : ck.vram_used_mib;
                const float temp_c  = wg_snap.online ? wg_snap.gpu_temp_c : ck.gpu_temp_c;
                const float ttft50  = wg_snap.online ? wg_snap.ttft_ms_p50 : ck.ttft_ms_p50;

                char card[1024];
                std::snprintf(
                    card, sizeof(card),
                    "┌─────────────── MAKO / WARPGRID LIVE DASHBOARD ───────────────┐\n"
                    "│ Status: %-7s · Mode: %-6s · Collie: %-18s │\n"
                    "│ CTX  %s %5.1f%%  │ EFF %s %5.1f%% │\n"
                    "│ KV   %s %5.1f%%  │ HIT %s %5.1f%% │\n"
                    "│ Decode: %6.1f tok/s · TTFT p50: %4.0f ms · VRAM: %5llu MiB │\n"
                    "│ GPU: %3.0f°C · Spark: %-12s · Advisor: %-18s │\n"
                    "│ URL: %-55s │\n"
                    "└──────────────────────────────────────────────────────────────┘",
                    wg_snap.online ? "ONLINE" : "OFFLINE",
                    wh::execution_mode_name(current_exec_mode),
                    collie_server.running()
                        ? (collie_server.is_phone_active() ? "● phone active" : "○ listening")
                        : "off",
                    wh::tui::render_progress_bar(ck.ctx_pct, 12).c_str(),
                    static_cast<double>(ck.ctx_pct),
                    wh::tui::render_progress_bar(ck.effective_ctx_pct, 12).c_str(),
                    static_cast<double>(ck.effective_ctx_pct),
                    wh::tui::render_progress_bar(kv_pct, 12).c_str(),
                    static_cast<double>(kv_pct),
                    wh::tui::render_progress_bar(hit_pct, 12).c_str(),
                    static_cast<double>(hit_pct),
                    static_cast<double>(dec_tps),
                    static_cast<double>(ttft50),
                    static_cast<unsigned long long>(vram),
                    static_cast<double>(temp_c),
                    wh::tui::render_sparkline(ck.burn_sparkline, 12).c_str(),
                    wg_act.is_noop() ? "OK (nominal)" : compact_snippet(wg_act.reason, 18).c_str(),
                    dash_url.empty() ? "(n/a)" : compact_snippet(dash_url, 55).c_str());
                append_chat_message(active_pid, wh::Role::Assistant, card);
                return true;
            }

            // Default: /dash or /dash status
            std::ostringstream oss;
            oss << format_warpgrid_status_text(wg_snap, wg_act, ep) << "\n";
            oss << "  SSH Tunnel: ssh -L " << port_str << ":127.0.0.1:" << port_str << " <host>\n";
#ifdef _WIN32
            oss << "  Daemon:     standalone (Windows)\n";
#else
            oss << "  Daemon:     " << (daemon_client.is_connected() ? "attached (online)" : "standalone") << "\n";
#endif
            oss << "  Collie:     ";
            if (collie_server.running()) {
                oss << (collie_server.is_phone_active() ? "● active (" : "○ listening (")
                    << collie_bound_desc << ")";
            } else {
                oss << "offline (inicie com --collie)";
            }
            oss << "\n  Comandos:   /dash status | /dash tui | /dash gui";
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }
        if (cmd_word == "/history") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            int limit = 20;
            if (!rest.empty()) {
                try {
                    int parsed = std::stoi(rest);
                    limit = std::clamp(parsed, 1, static_cast<int>(wh::tui::ComposerState::kMaxHistory));
                } catch (...) {
                    limit = 20;
                }
            }
            const auto& hist = app.state().composer.history;
            if (hist.empty()) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[history] Historico de entrada vazio.");
                return true;
            }
            const size_t total = hist.size();
            const size_t take  = std::min<size_t>(total, static_cast<size_t>(limit));
            const size_t start = total - take;
            std::ostringstream oss;
            oss << "### Historico de Entrada (" << take << " de " << total << ")\n";
            for (size_t i = start; i < total; ++i) {
                std::string preview;
                preview.reserve(std::min<size_t>(hist[i].size(), 120u) + 8u);
                for (char c : hist[i]) {
                    if (c == '\n') preview += " ↵ ";
                    else if (c == '\r') continue;
                    else preview.push_back(c);
                    if (preview.size() >= 110u) {
                        preview += "...";
                        break;
                    }
                }
                oss << "- `" << (i + 1) << "` " << preview;
                if (i + 1 < total) oss << "\n";
            }
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }
        if (cmd_word == "/help") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "Comandos MAKO (0 tokens LLM):\n"
                "  /mode [plan|manual|auto]   Troca modo de aprovacao (ou Shift+Tab)\n"
                "  /dash [status|tui|gui]     Painel WarpGrid + URL + Collie + Daemon\n"
                "  /history [N]               Lista ultimos prompts enviados (.mako/input_history.txt)\n"
                "  /gamify [off|minimal|full] Alterna badge de eficiencia\n"
                "  /clear                     Limpa o chat e inicia novo contexto (sem conflito com shell)\n"
                "  /mcp  (ou F7 / [MCP:N])    Gerenciador interativo de MCPs e conectores Frontier\n"
                "  /connectors  /mcps         Lista todos os MCPs stdio, conectores HTTP/SSE e integracoes\n"
                "  /cd <pasta>                Muda workspace ativo + sidebar + git\n"
                "  /tools  /skills            Lista tools nativas e SKILL.md\n"
                "  /agents  /subagent [role]  Especialistas isolados (read-only Plan ou git worktree)\n"
                "  /harness2 [init|learn|evolve] Harness² 8-arquivos + EXPERIENCE.md + Propose-Probe-Compose\n"
                "  /lsp [diag|def|sym] ...    Diagnosticos, definicoes e simbolos LSP sob demanda\n"
                "  /tree   /fork   /search    DAG da sessao e busca FTS5 (.mako/mako.db)\n"
                "  /resume [session_id]       Restaura sessao anterior do SQLite (.mako/mako.db)\n"
                "  /handoff  /pickup          Compactacao N2 e retomada\n"
                "  /hicache  /savings         Metricas WarpGrid HiCache + economia de tokens/USD (Frontier & Local)\n"
                "  /server <IP:Porta>         Conectar a WarpGrid/servidor local/LAN (ou F4 -> [a])\n"
                "  /copy [code]  /copy-mode   Copiar resposta/codigo + auto-copia Herdr\n"
                "  /zoom                      Maximizar chat em tela cheia (Alt+Z)\n"
                "  /step [titulo|done|clear]  Checklist vivo na aba STEPS\n"
                "  /checkpoint  /restore      Snapshot 3-way Shadow Git (aba CKPT)\n"
                "  !<cmd>                     Shell direto estilo Claude Code (0 tok; ex: !ls, !cd pasta, !git status, !rm arq)");
            return true;
        }

        // 14. Direct Shell Commands — Claude Code style: ONLY `!` prefix executes shell (zero `/` conflicts!)
        if (trimmed[0] != '!') {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            std::string shell_hint = (cmd_word.size() > 1) ? ("!" + cmd_word.substr(1)) : "!ls";
            if (!rest.empty()) shell_hint += " " + rest;
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "[mako] Comando '" + cmd_word + "' desconhecido.\n"
                "  • Para executar comandos de shell (estilo Claude Code), use '!': " + shell_hint + "\n"
                "  • Para listar comandos do MAKO, use /help.");
            return true;
        }

        auto plan = classify_direct_shell_command(trimmed, current_exec_mode, cfg.security_mode);
        if (plan.action == DirectShellAction::Blocked) {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            append_chat_message(active_pid, wh::Role::Assistant, "[shell bloqueado] " + plan.reason);
            return true;
        }
        if (plan.action == DirectShellAction::RunImmediate) {
            append_chat_message(active_pid, wh::Role::User, "$ " + plan.command);
            const int64_t sh_t0 = steady_now_ms();
            auto res = run_shell_command_portable(plan.command, cwd, 15000);
            const int64_t sh_ms = std::max<int64_t>(0, steady_now_ms() - sh_t0);
            std::string body = strip_ansi_escapes_clean(res.stdout_data);
            if (!res.stderr_data.empty()) {
                if (!body.empty() && body.back() != '\n') body.push_back('\n');
                body += strip_ansi_escapes_clean(res.stderr_data);
            }
            if (body.size() > 8192) body = body.substr(0, 8192) + "\n... [truncado]";
            std::ostringstream oss;
            oss << "$ " << plan.command << "  [" << cwd << "]";
            if (!body.empty()) {
                oss << "\n" << body;
                if (body.back() != '\n') oss << "\n";
            } else {
                oss << "\n";
            }
            oss << "(exit " << res.exit_code << " · " << sh_ms << "ms · 0 tokens LLM)";
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }

        const bool need_modal = (plan.action == DirectShellAction::RequireApproval);
        const std::string mode_lbl =
            (cfg.security_mode == wh::SecurityMode::SafeMode)
                ? "SAFE-MODE"
                : std::string(wh::execution_mode_name(current_exec_mode));
        start_async_shell_command(active_pid, plan.command, cwd, need_modal, plan.reason, mode_lbl);
        return true;
    }

    // `!<cmd>` typed here or sent from a Collie phone. Both take this path, so the shell classifier
    // and its approval always apply and the text never reaches the LLM.
    void handle_bang_command(const std::string& pid, const std::string& trimmed) {
        const std::string sh_cmd = wh::trim_ws(trimmed.substr(1));
        if (sh_cmd == "cd" || sh_cmd.rfind("cd ", 0) == 0) {
            const std::string dir = (sh_cmd.size() > 3) ? wh::trim_ws(sh_cmd.substr(3)) : "~";
            append_chat_message(pid, wh::Role::User, trimmed);
            if (pid != space_mgr.active_pane_id()) {
                append_chat_message(pid, wh::Role::Assistant,
                                    "[!cd] Este painel nao esta ativo no mako; selecione-o antes de mudar de pasta");
                return;
            }
            std::string cerr;
            if (change_active_directory(dir, &cerr)) {
                const auto& st = app.state();
                append_chat_message(
                    pid, wh::Role::Assistant,
                    "cwd -> " + st.workspace_dir + "\nRepo: " + st.repo_name + " [" + st.branch +
                        "] · Remote: " + st.git_remote_label);
            } else {
                append_chat_message(pid, wh::Role::Assistant, "[!cd] " + cerr);
            }
            return;
        }
        (void)handle_slash_command(pid, trimmed);
    }

    // ------------------------------------------------------------------------
    // Wire ALL TuiApp Callbacks
    // ------------------------------------------------------------------------

    void wire_callbacks() {
        app.on_toggle_space = [this](const std::string& sid) {
            space_mgr.toggle_space_expanded(sid);
            sync_state();
        };
        app.on_select_pane = [this](const std::string& pid) {
            if (space_mgr.select_pane(pid)) {
                update_wg_target_for_active_pane();
                sync_state();
            }
        };
        app.on_new_pane = [this](const std::string& sid) {
            std::string pid = spawn_pane_for_space(sid);
            if (!pid.empty()) {
                space_mgr.select_pane(pid);
                app.state().terminal_logs.push_back("[projeto] nova pane " + pid);
                sync_state();
            }
        };
        app.on_new_pane_with_kind = [this](const std::string& sid, const std::string& preset) {
            std::string target_sid = sid;
            if (target_sid.empty()) {
                wh::PaneSession cur_ps;
                if (space_mgr.get_pane(space_mgr.active_pane_id(), cur_ps)) target_sid = cur_ps.space_id;
            }
            if (target_sid.empty()) {
                auto sps = space_mgr.snapshot_spaces();
                if (!sps.empty()) target_sid = sps.front().id;
            }
            if (target_sid.empty()) return;

            std::string pid;
            if (preset == "terminal") {
                pid = spawn_terminal_pane_for_space(target_sid);
            } else {
                const wh::AccountProfile* prof = find_profile_for_preset(preset);
                std::string prof_id = prof ? prof->id : "";
                pid = spawn_pane_for_space(target_sid, "", prof_id);
            }
            if (!pid.empty()) {
                space_mgr.set_space_expanded(target_sid, true);
                space_mgr.select_pane(pid);
                app.state().terminal_logs.push_back("[projeto] aberta pane '" + preset + "' (" + pid + ")");
                sync_state();
            }
        };
        app.on_open_or_create_project = [this](const std::string& raw_path, bool git_init, const std::string& agenfk_id) {
            std::string expanded = wh::expand_user_path(wh::trim_ws(raw_path));
            if (expanded.empty()) return;
            std::error_code ec;
            if (!std::filesystem::exists(expanded, ec)) {
                std::filesystem::create_directories(expanded, ec);
                if (ec) {
                    app.state().terminal_logs.push_back("[projeto] erro ao criar pasta: " + ec.message());
                    return;
                }
            }
            if (git_init && !std::filesystem::exists(std::filesystem::path(expanded) / ".git", ec)) {
                (void)wh::run_process_isolated("git", {"init", "-q"}, expanded, {}, {}, "", nullptr, 5000);
            }
            for (const auto& sp : space_mgr.snapshot_spaces()) {
                if (sp.repo_path == expanded) {
                    space_mgr.set_space_expanded(sp.id, true);
                    if (!sp.panes.empty()) space_mgr.select_pane(sp.panes.front().id);
                    app.state().terminal_logs.push_back("[projeto] focado projeto existente: " + sp.name);
                    sync_state();
                    return;
                }
            }
            wh::GroundTruthLedger tmp_ledger;
            (void)tmp_ledger.open(expanded, cfg.harness_dir);
            auto gs = tmp_ledger.capture_git_state();
            std::string sname = space_display_name(expanded);
            std::string branch = gs.is_git_repo ? gs.branch : "no-git";
            std::string sid = space_mgr.add_space(sname, expanded, branch, true);
            space_mgr.set_space_git_counts(sid, static_cast<int>(gs.modified_files.size()),
                                           static_cast<int>(gs.added_files.size()), branch);
            std::string pid = spawn_pane_for_space(sid);
            if (!pid.empty()) space_mgr.select_pane(pid);
            if (!agenfk_id.empty()) {
                app.state().agenfk_project_id = agenfk_id;
                app.state().agenfk_project_name = sname;
            }
            app.state().terminal_logs.push_back("[projeto] aberto: " + sname + " (" + expanded + ")");
            refresh_project_candidates();
            sync_state();
        };
        app.on_open_new_terminal = [this](const std::string& raw_dir) {
            std::string dir = raw_dir.empty() ? wh::home_directory() : wh::expand_user_path(wh::trim_ws(raw_dir));
            std::error_code ec;
            if (!std::filesystem::is_directory(dir, ec)) {
                dir = wh::home_directory();
            } else {
                auto canon = std::filesystem::weakly_canonical(std::filesystem::path(dir), ec);
                if (!ec && !canon.empty()) dir = canon.string();
            }
            auto gs = wh::GroundTruthLedger::probe_git_state(dir);
            std::string sname = (dir == wh::home_directory()) ? "~" : space_display_name(dir);
            std::string branch = gs.is_git_repo ? gs.branch : "no-git";
            std::string sid = space_mgr.add_space(sname, dir, branch, true);
            space_mgr.set_space_git_counts(sid, static_cast<int>(gs.modified_files.size()),
                                           static_cast<int>(gs.added_files.size()), branch);
            std::string pid = spawn_terminal_pane_for_space(sid);
            if (!pid.empty()) {
                space_mgr.select_pane(pid);
                app.state().terminal_logs.push_back(
                    "[terminal] aberto em " + dir + " — use 'cd <pasta>' para navegar; o menu lateral acompanha!");
            }
            sync_state();
        };
        app.on_refresh_agenfk = [this]() {
            refresh_agenfk_board();
            app.state().terminal_logs.push_back("[agenfk] " + std::to_string(app.state().agenfk_cards.size()) +
                                                " cards carregados para " + app.state().agenfk_project_name);
        };
        app.on_work_agenfk_card = [this](const std::string& item_id) {
            const wh::AgenFkItem* chosen = nullptr;
            for (const auto& it : cached_agenfk_items) {
                if (it.id == item_id) { chosen = &it; break; }
            }
            if (!chosen) return;
            auto gk = agenfk_client.gatekeeper(chosen->id, "Working on card from mako", app.state().workspace_dir);
            std::string card_prompt = wh::build_card_prompt(*chosen, gk.raw_stdout);
            app.state().terminal_logs.push_back("[agenfk] iniciando card #" + chosen->short_id + ": " + chosen->title);
            start_async_llm_turn(space_mgr.active_pane_id(), card_prompt);
        };
        app.on_open_agenfk_ui = [this](const std::string& item_id) {
            auto r = agenfk_client.open_ui(item_id);
            app.state().terminal_logs.push_back(r.ok ? ("[agenfk] dashboard aberto (" + item_id + ")")
                                                     : ("[agenfk] erro ao abrir UI: " + r.message));
        };
        app.on_open_model_pane = [this](const std::string& profile_id, const std::string& raw_model_id) {
            std::string chosen_prof = profile_id;
            if (chosen_prof.empty()) {
                for (const char* pref : {"nuvem-aistudio", "nuvem-deepinfra", "nuvem-openrouter", "dgx-spark"}) {
                    if (const auto* p = profile_mgr.get(pref)) {
                        if (p->detected_ready) { chosen_prof = p->id; break; }
                    }
                }
                if (chosen_prof.empty()) chosen_prof = profile_mgr.default_profile_id();
            }

            const wh::AccountProfile* base_prof = profile_mgr.get(chosen_prof);
            if (base_prof && !base_prof->detected_ready && !opts.mock_mode &&
                base_prof->kind != wh::ProfileKind::Mock &&
                base_prof->kind != wh::ProfileKind::WarpGrid) {
                std::string lbl = base_prof->label.empty() ? base_prof->id : base_prof->label;
                app.state().status_flash = "Conta '" + lbl + "' sem API key — pressione [k] para configurar";
                app.state().terminal_logs.push_back(
                    "[modelo] " + lbl + " precisa de API key (" + base_prof->status_hint + ") — abrindo Setup (F4)");
                // Jump straight to Setup modal highlighted on that profile so the user can enter the key
                app.open_setup_modal();
                for (size_t i = 0; i < app.state().available_profiles.size(); ++i) {
                    if (app.state().available_profiles[i].id == base_prof->id) {
                        app.state().setup_modal_sel = static_cast<int>(i);
                        break;
                    }
                }
                return;
            }

            std::string model_id = raw_model_id;
            if (chosen_prof == "nuvem-aistudio" && model_id.rfind("google/", 0) == 0) {
                model_id = model_id.substr(7);
            } else if (chosen_prof == "nuvem-anthropic" && model_id.rfind("anthropic/", 0) == 0) {
                model_id = model_id.substr(10);
            } else if (chosen_prof == "nuvem-openai" && model_id.rfind("openai/", 0) == 0) {
                model_id = model_id.substr(7);
            }

            // Switch the ACTIVE pane's model & provider in-place (keeps your conversation intact!)
            std::string pid = space_mgr.active_pane_id();
            if (pid.empty() || pane_engines.find(pid) == pane_engines.end()) {
                std::string target_sid;
                auto sps = space_mgr.snapshot_spaces();
                if (!sps.empty()) target_sid = sps.front().id;
                if (target_sid.empty()) return;
                pid = spawn_pane_for_space(target_sid, short_model_pane_name(model_id), chosen_prof);
            }
            if (pid.empty()) return;

            if (base_prof) {
                wh::AccountProfile eff_prof = *base_prof;
                if (!model_id.empty()) eff_prof.model = model_id;
                auto spec = wh::lookup_model_spec(raw_model_id);
                if (spec.context_window == 0) spec = wh::lookup_model_spec(model_id);
                if (spec.context_window > 0) {
                    eff_prof.ctx_hard_limit      = spec.context_window;
                    eff_prof.ctx_effective_limit = spec.effective_sweet_spot;
                }
                apply_profile_to_pane(pid, eff_prof);
            }

            if (auto eit = pane_engines.find(pid); eit != pane_engines.end() && eit->second && !model_id.empty()) {
                eit->second->config().model_name = model_id;
                auto spec = wh::lookup_model_spec(raw_model_id);
                if (spec.context_window == 0) spec = wh::lookup_model_spec(model_id);
                if (spec.context_window > 0) {
                    eit->second->apply_model_token_budget(spec.context_window, spec.effective_sweet_spot);
                }
                space_mgr.mutate_pane(pid, [&](wh::PaneSession& ps) {
                    ps.model_name = model_id;
                });
            }

            std::string plbl = base_prof ? (base_prof->label.empty() ? base_prof->id : base_prof->label) : chosen_prof;
            if (base_prof) {
                profile_mgr.set_default(base_prof->id);
                if (!opts.mock_mode && !opts.demo_mode && !opts.snapshot_mode && !opts.resolved_toml.empty()) {
                    wh::AccountProfile to_save = *base_prof;
                    if (!model_id.empty()) to_save.model = model_id;
                    (void)save_default_profile_preserving_toml(opts.resolved_toml, to_save);
                }
            }
            refresh_local_profile_readiness();
            app.state().model_label  = model_id;
            app.state().focused_pane = 3;
            app.state().status_flash = "✓ Modelo ativo: " + model_id + " (" + plbl + ")";
            app.state().terminal_logs.push_back(
                "[modelo] ativo -> " + model_id + " (" + plbl + ")");
            refresh_model_picker_items(false);
            sync_state();
        };
        app.on_refresh_remote_models = [this]() {
            refresh_model_picker_items(true);
            app.state().terminal_logs.push_back(
                "[+Modelo] /v1/models atualizado (" + std::to_string(app.state().model_picker_items.size()) + " modelos)");
        };
        app.on_save_profile_api_key = [this](const std::string& prof_id, const std::string& api_key) {
            if (prof_id.empty() || api_key.empty()) return;
            const auto* existing = profile_mgr.get(prof_id);
            wh::AccountProfile prof = existing ? *existing : wh::AccountProfile{};
            prof.id = prof_id;
            if (prof.label.empty()) prof.label = prof_id;
            if (prof_id == "nuvem-openrouter") {
                prof.kind = wh::ProfileKind::OpenRouter;
                if (prof.endpoint.empty()) prof.endpoint = wh::kDefaultOpenRouterEndpoint;
                if (prof.model.empty()) prof.model = wh::kDefaultOpenRouterModel;
            } else if (prof_id == "nuvem-deepinfra") {
                prof.kind = wh::ProfileKind::DeepInfra;
                if (prof.endpoint.empty()) prof.endpoint = wh::kDefaultDeepInfraEndpoint;
                if (prof.model.empty()) prof.model = wh::kDefaultDeepInfraModel;
            }
            prof.api_key = api_key;
            prof.detected_ready = true;
            bool saved = wh::save_user_connection_profile(prof);
            auto denv = wh::make_default_discovery_env(cfg.workspace_dir);
            disc = wh::run_auto_discovery(denv);
            profile_mgr.merge_discovered_profiles(
                disc.profiles, disc.recommended_default_id, disc.single_account_auto_default);
            refresh_model_picker_items(false);
            app.state().terminal_logs.push_back(
                saved ? ("[setup] API Key salva (chmod 0600) para " + prof.label + " — pronto para usar!")
                      : ("[setup] erro ao salvar API Key para " + prof.label));
            sync_state();
        };
        app.on_add_remote_server = [this](const std::string& raw_url) {
            std::string url = wh::trim_ws(raw_url);
            if (url.empty()) return;
            bool bad_url = false;
            for (char c : url) {
                if (std::isspace(static_cast<unsigned char>(c)) || static_cast<unsigned char>(c) < 0x20) {
                    bad_url = true;
                    break;
                }
            }
            if (bad_url || (url.find('.') == std::string::npos && url.find(':') == std::string::npos &&
                            url.find("localhost") == std::string::npos)) {
                app.state().status_flash = "IP/URL invalido (use ex: 192.168.0.17:38471 ou http://host:38471)";
                app.state().terminal_logs.push_back("[setup] URL rejeitada (formato invalido): " + url);
                return;
            }
            const std::string base_url = normalize_manual_server_base_url(url);
            std::string host_port = base_url;
            if (host_port.rfind("http://", 0) == 0) host_port = host_port.substr(7);
            else if (host_port.rfind("https://", 0) == 0) host_port = host_port.substr(8);

            // 1. Probe native WarpGrid /status first (detects LAN WarpGrid servers like 192.168.0.17:38471!)
            wh::warpgrid::WarpGridTelemetryClient wg_cli;
            wh::warpgrid::WarpGridSnapshot wg_snap;
            std::string wg_err;
            const bool is_wg_live = wg_cli.fetch_status(base_url, wg_snap, wg_err, 2500);
            const bool looks_like_wg = is_wg_live || extract_endpoint_port(base_url) == "38471";

            std::string pid = make_server_slug(base_url);
            std::string label = (pid == "dgx-spark")
                                    ? "DGX Spark"
                                    : (looks_like_wg ? ("WarpGrid (" + host_port + ")")
                                                     : ("Servidor " + host_port));
            auto pr = wh::probe_remote_models(base_url, "", pid, label, 4500);

            wh::AccountProfile prof;
            prof.id       = pid;
            prof.label    = label;
            prof.category = (pid == "dgx-spark") ? "DGX Spark" : (looks_like_wg ? "Local/LAN" : "Servidor");
            prof.kind     = looks_like_wg ? wh::ProfileKind::WarpGrid : wh::ProfileKind::OpenAICompat;
            prof.endpoint = looks_like_wg
                                ? base_url
                                : (pr.normalized_chat_endpoint.empty() ? wh::server_chat_url(base_url) : pr.normalized_chat_endpoint);
            if (!wg_snap.model_name.empty()) {
                prof.model = wg_snap.model_name;
            } else if (!pr.models.empty()) {
                prof.model = pr.models.front().id;
            } else {
                prof.model = looks_like_wg ? "Qwen4-35B-A3B" : "auto";
            }
            if (wg_snap.max_seq_len >= 2048u) {
                prof.ctx_hard_limit      = static_cast<uint32_t>(wg_snap.max_seq_len);
                prof.ctx_effective_limit = std::max<uint32_t>(2048u, (prof.ctx_hard_limit * 3u) / 4u);
            }
            prof.detected_ready = true;
            if (is_wg_live) {
                prof.status_hint = "WarpGrid LAN Online (" + prof.model + " · " + host_port + ")";
            } else if (pr.ok) {
                prof.status_hint = "Conectado (" + (pr.detected_engine.empty() ? "openai-compat" : pr.detected_engine) +
                                   ", " + std::to_string(pr.models.size()) + " modelos)";
            } else {
                prof.status_hint = "Salvo (" + base_url + " — offline agora)";
            }
            (void)wh::save_user_connection_profile(prof);

            for (const auto& rm : pr.models) {
                live_remote_models_cache.push_back({
                    pid, label, rm.id,
                    badge_for_model(rm.id, prof.kind, rm.supports_vision),
                    true, rm.context_length
                });
            }
            auto denv = wh::make_default_discovery_env(cfg.workspace_dir);
            disc = wh::run_auto_discovery(denv);
            profile_mgr.merge_discovered_profiles(
                disc.profiles, disc.recommended_default_id, disc.single_account_auto_default);
            refresh_model_picker_items(false);

            // Immediately point WarpGrid poller + active pane + default profile to the newly added server!
            if (looks_like_wg || is_wg_live) {
                std::lock_guard<std::mutex> lk(wg_mu);
                wg_target_endpoint = base_url;
                if (is_wg_live) {
                    wg_cached_snap = wg_snap;
                    ++wg_cached_seq;
                }
            }
            if (app.on_set_default_profile) {
                app.on_set_default_profile(prof.id);
            }
            std::string ok_msg = "✓ " + label + " · " + prof.model +
                                 (is_wg_live ? " (ONLINE!)" : (pr.ok ? " (conectado)" : " (salvo — verifique IP/porta)"));
            app.show_toast(ok_msg, 2400);
            app.state().terminal_logs.push_back("[setup] " + ok_msg);
            sync_state();
        };
        app.on_refresh_memory = [this]() {
            refresh_memory_view();
            app.state().terminal_logs.push_back(
                "[memory] carregadas " + std::to_string(app.state().memory_items.size()) +
                " memorias soberanas (Global: " + std::to_string(app.state().memory_global_count) +
                ", Projeto: " + std::to_string(app.state().memory_project_count) + ")");
        };
        app.on_toggle_memory_pin = [this](const std::string& id, bool new_pinned) {
            shared_memory.set_pinned(id, new_pinned);
            refresh_memory_view();
            app.state().terminal_logs.push_back(
                std::string("[memory] ") + id + (new_pinned ? " fixada no prefixo cache-friendly" : " desfixada"));
        };
        app.on_forget_memory = [this](const std::string& id) {
            shared_memory.forget(id);
            refresh_memory_view();
            app.state().terminal_logs.push_back("[memory] memoria " + id + " arquivada (bi-temporal)");
        };
        app.on_consolidate_memory = [this]() {
            size_t added = 0;
            if (wh::AgentEngine* eng = active_engine()) {
                added = shared_memory.consolidate_from_ledger(eng->ledger(), eng->config().model_name);
            } else {
                wh::GroundTruthLedger led;
                (void)led.open(app.state().workspace_dir.empty() ? cfg.workspace_dir : app.state().workspace_dir, cfg.harness_dir);
                added = shared_memory.consolidate_from_ledger(led, "manual-consolidate");
            }
            refresh_memory_view();
            app.state().terminal_logs.push_back(
                "[memory] consolidacao concluida: +" + std::to_string(added) + " novos fatos duraveis");
        };
        app.on_close_pane = [this](const std::string& pid) {
            const size_t total_panes = pane_engines.size() + terminal_pane_cwd.size();
            if (total_panes <= 1) {
                app.state().terminal_logs.push_back("[projeto] nao e possivel fechar a ultima pane");
                return;
            }
            if (turn_running_.load(std::memory_order_acquire)) {
                app.state().status_flash = "Aguarde ou pressione Esc antes de fechar a pane";
                return;
            }
            if (space_mgr.close_pane(pid)) {
                pane_engines.erase(pid);
                pane_profile_kinds.erase(pid);
                terminal_pane_cwd.erase(pid);
                terminal_pane_prev_cwd.erase(pid);
                pane_ui_messages.erase(pid);
                pane_synced_history_n.erase(pid);
                pane_has_optimistic_user.erase(pid);
                app.state().terminal_logs.push_back("[projeto] fechada pane " + pid);
                sync_state();
            }
        };
        app.on_set_default_profile = [this](const std::string& prof_id) {
            refresh_local_profile_readiness();
            if (profile_mgr.set_default(prof_id)) {
                if (const auto* np = profile_mgr.get(prof_id)) {
                    apply_profile_to_pane(space_mgr.active_pane_id(), *np);
                    if (!opts.mock_mode && !opts.demo_mode && !opts.snapshot_mode && !opts.resolved_toml.empty()) {
                        (void)save_default_profile_preserving_toml(opts.resolved_toml, *np);
                    }
                    if (!np->detected_ready && !opts.mock_mode &&
                        np->kind != wh::ProfileKind::Mock) {
                        std::string ep = np->endpoint.empty() ? "local" : np->endpoint;
                        app.state().status_flash = "✓ Default salvo: " + np->label + " (offline em " + ep + " — rode 'mako qwen')";
                        app.state().terminal_logs.push_back(
                            "[setup] ✓ Default salvo -> " + np->label + " (offline em " + ep +
                            "; inicie o WarpGrid com 'mako qwen').");
                    } else {
                        app.state().status_flash = "✓ Default salvo: " + np->label;
                        app.state().terminal_logs.push_back("[setup] ✓ Default global salvo -> " + np->label);
                    }
                    refresh_model_picker_items(false);
                    sync_state();
                }
            }
        };
        app.on_assign_pane_profile = [this](const std::string& prof_id) {
            if (const auto* np = profile_mgr.get(prof_id)) {
                apply_profile_to_pane(space_mgr.active_pane_id(), *np);
                sync_state();
            }
        };
        app.on_assign_space_profile = [this](const std::string& prof_id) {
            const auto* np = profile_mgr.get(prof_id);
            if (!np) return;
            wh::PaneSession active_ps;
            if (!space_mgr.get_pane(space_mgr.active_pane_id(), active_ps)) return;
            profile_mgr.bind_space(active_ps.space_id, np->id);
            wh::Space sp;
            if (space_mgr.get_space(active_ps.space_id, sp)) {
                for (const auto& p : sp.panes) {
                    apply_profile_to_pane(p.id, *np);
                }
                app.state().terminal_logs.push_back("[setup] Space '" + sp.name + "' -> " + np->label);
            }
            sync_state();
        };
        app.on_rediscover_connections = [this]() {
            auto denv = wh::make_default_discovery_env(cfg.workspace_dir);
            disc = wh::run_auto_discovery(denv);
            profile_mgr.merge_discovered_profiles(
                disc.profiles, disc.recommended_default_id, disc.single_account_auto_default);
            refresh_integrations();
            refresh_model_picker_items(false);
            if (const auto* dp = profile_mgr.get(profile_mgr.default_profile_id());
                dp != nullptr && dp->detected_ready) {
                app.state().status_flash = "✓ Conectado: " + dp->label + " (" + dp->status_hint + ")";
                app.state().terminal_logs.push_back(
                    "[setup] Auto-descoberta: " + dp->label + " " + dp->status_hint + " (" + dp->model + ")");
            } else {
                app.state().terminal_logs.push_back("[setup] Auto-descoberta: " + disc.summary);
            }
            sync_state();
        };
        app.on_toggle_integration = [this](const std::string& id) {
            connect_or_toggle_mcp_server(id);
        };
        app.on_mcp_connect_all = [this]() {
            wh::AgentEngine* eng = active_engine();
            wh::McpRuntimeManager* mcp_mgr = eng ? eng->tools().mcp_manager() : nullptr;
            if (!mcp_mgr) return;
            size_t ok_n = 0;
            size_t fail_n = 0;
            for (const auto& srv : mcp_mgr->servers()) {
                if (!srv.trusted || srv.command.empty()) continue; // local stdio MCPs first
                if (mcp_mgr->is_connected(srv.name)) { ++ok_n; continue; }
                std::string merr;
                if (mcp_mgr->connect_server(srv.name, 4000, &merr)) {
                    ++ok_n;
                    mcp_last_errors_.erase(srv.name);
                } else {
                    ++fail_n;
                    mcp_last_errors_[srv.name] = merr;
                }
            }
            sync_mcp_runtime_status_into_integrations();
            std::string note = "MCPs locais conectados: " + std::to_string(ok_n) +
                               " ok" + (fail_n > 0 ? (", " + std::to_string(fail_n) + " com erro") : "");
            app.state().status_flash = note;
            app.state().terminal_logs.push_back("[mcp] " + note);
            sync_state();
        };
        app.on_mcp_assist_server = [this](const std::string& sname) {
            const std::string active_pid = space_mgr.active_pane_id();
            std::string target_info;
            std::string source_info;
            for (const auto& ig : app.state().integrations) {
                if (ig.name == sname) {
                    target_info = ig.command_or_target;
                    source_info = ig.source;
                    break;
                }
            }
            std::string last_err;
            if (auto it = mcp_last_errors_.find(sname); it != mcp_last_errors_.end()) {
                last_err = it->second;
            }
            std::string prompt =
                "Ajude a conectar e configurar o servidor MCP '" + sname + "'" +
                (source_info.empty() ? "" : (" (origem: " + source_info + ")")) +
                (target_info.empty() ? "" : (" destino: " + target_info)) + "." +
                (last_err.empty() ? "" : (" Erro ao conectar: " + last_err + ".")) +
                " Explique o que falta (token/OAuth/comando) e resolva de forma objetiva.";
            start_async_llm_turn(active_pid, prompt);
        };
        app.on_toggle_agentcenter = [this](bool open) {
            if (open) {
                refresh_agentcenter_on_demand();
                app.state().terminal_logs.push_back("[agentcenter] Mini aberto (coleta sob demanda ativa)");
            } else {
                app.state().terminal_logs.push_back("[agentcenter] Fechado (0% CPU em background)");
            }
        };
        app.on_cycle_profile = [this]() {
            std::string pid = space_mgr.active_pane_id();
            wh::AgentEngine* eng = active_engine();
            if (!eng || pid.empty()) return;
            std::string cur_prof = eng->cockpit().snapshot().active_profile_id;
            std::string next_id  = profile_mgr.cycle_profile_id(cur_prof);
            if (const auto* np = profile_mgr.get(next_id)) {
                apply_profile_to_pane(pid, *np);
                sync_state();
            }
        };
        app.on_run_insights = [this]() {
            app.state().layout.agentcenter_open = true;
            refresh_agentcenter_on_demand();
            auto br = wh::build_guarded_briefing(app.state().insights);
            app.state().terminal_logs.push_back("[insights] " + br.text);
            for (const auto& f : br.findings) {
                app.state().terminal_logs.push_back("  [" + f.severity + "] " + f.text);
            }
        };
        app.on_save_layout = [this](const std::string& th, const wh::LayoutConfig& l) {
            if (save_layout_preserving_toml(opts.resolved_toml, th, l)) {
                app.state().terminal_logs.push_back("[layout] saved to " + opts.resolved_toml);
            } else {
                app.state().terminal_logs.push_back("[layout] failed to write " + opts.resolved_toml);
            }
        };

        // W6 Execution Mode Wiring + Discipline Badge
        app.on_change_execution_mode = [this](int mode) {
            int clamped = std::clamp(mode, 0, 2);
            wh::AgentExecutionMode next_m = static_cast<wh::AgentExecutionMode>(clamped);
            wh::ecosystem::DisciplineIdentity did{};
            {
                std::lock_guard<std::mutex> mlk(state_meta_mu_);
                current_exec_mode = next_m;
                gamification.set_discipline(current_exec_mode == wh::AgentExecutionMode::Plan
                                                ? wh::ecosystem::AgentDiscipline::Arquiteto
                                                : wh::ecosystem::AgentDiscipline::Executor);
                did = gamification.current_identity();
            }
            for (auto& [pid, eng] : pane_engines) {
                if (eng) eng->set_execution_mode(next_m);
                space_mgr.mutate_pane(pid, [&](wh::PaneSession& ps) {
                    ps.cockpit.approval_mode = wh::execution_mode_name(next_m);
                });
            }
            app.state().execution_mode       = clamped;
            app.state().cockpit.approval_mode = wh::execution_mode_name(next_m);
            app.state().gamification_badge   = format_gamification_badge_now();
            app.state().terminal_logs.push_back(
                "[mode] " + std::string(wh::execution_mode_name(next_m)) +
                " · " + did.icon + " " + did.name);
        };

        // W6 Approval Modal Resolution Wiring (mirrors resolution back to Collie Ask)
        app.on_resolve_approval = [this](int decision) {
            wh::ApprovalDecision dec = wh::ApprovalDecision::Deny;
            if (decision == 1)      dec = wh::ApprovalDecision::AllowOnce;
            else if (decision == 2) dec = wh::ApprovalDecision::AllowSessionTool;
            std::string ask_id;
            std::string ask_pid;
            {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.pending_approval_decision  = dec;
                shared_turn_.approval_resolved          = true;
                shared_turn_.approval_pending           = false;
                shared_turn_.approval_resolved_remotely = false;
                shared_turn_.phase                      = "tool";
                ask_id  = std::move(shared_turn_.pending_approval_ask_id);
                ask_pid = std::move(shared_turn_.pending_approval_pane_id);
            }
            approval_cv_.notify_all();
            if (!ask_id.empty() && !ask_pid.empty()) {
                uint32_t ask_rev = 1;
                wh::PaneSession ps;
                if (space_mgr.get_pane(ask_pid, ps)) {
                    for (const auto& a : ps.open_asks) {
                        if (a.id == ask_id && !a.resolved) {
                            ask_rev = a.revision;
                            break;
                        }
                    }
                }
                wh::Json ans_json = wh::Json::object();
                ans_json["optionId"] = (decision == 1) ? "allow"
                                       : (decision == 2) ? "allow_always"
                                                         : "deny";
                auto rres = space_mgr.resolve_pane_ask_wire(ask_pid, ask_id, ask_rev, ans_json, true, "program");
                if (rres.status != wh::AskResolveStatus::Taken &&
                    rres.status != wh::AskResolveStatus::Decided) {
                    const char* ans_lbl = (decision == 1) ? "Permitir 1x"
                                          : (decision == 2) ? "Permitir na sessao"
                                                            : "Negar";
                    (void)space_mgr.answer_pane_ask(ask_pid, ask_id, ans_lbl);
                }
            }
        };

        // W6 Esc Cancellation Wiring (mirrors cancellation back to Collie Ask)
        app.on_cancel_turn = [this]() {
            turn_cancel_.store(true, std::memory_order_release);
            std::string ask_id;
            std::string ask_pid;
            {
                std::lock_guard<std::mutex> lk(turn_mu_);
                if (shared_turn_.approval_pending) {
                    shared_turn_.pending_approval_decision = wh::ApprovalDecision::Deny;
                    shared_turn_.approval_resolved         = true;
                    shared_turn_.approval_pending          = false;
                    ask_id  = std::move(shared_turn_.pending_approval_ask_id);
                    ask_pid = std::move(shared_turn_.pending_approval_pane_id);
                }
            }
            approval_cv_.notify_all();
            const std::string cancel_pid = !ask_pid.empty() ? ask_pid : space_mgr.active_pane_id();
            if (!cancel_pid.empty()) {
                (void)space_mgr.abort_pane_turn(cancel_pid);
            }
            if (app.state().approval.visible) {
                app.close_approval_modal();
            }
            app.state().status_flash = "Cancelando turno...";
        };

        // W6 Sidebar & /cd Directory Navigation Wiring
        app.on_change_directory = [this](const std::string& target) {
            (void)change_active_directory(target);
        };

        // P1 Multiline Composer History Persistence Wiring
        app.on_history_pushed = [this](const std::string&) {
            save_workspace_input_history(active_workspace_dir());
        };

        // W6 Async Prompt & Slash Command Submission
        app.on_submit_prompt = [this](const std::string& text) {
            const std::string active_pid = space_mgr.active_pane_id();
            std::string trimmed = wh::trim_ws(text);
            if (trimmed.empty()) return;

            if (app.state().composer.history.empty() || app.state().composer.history.back() != text) {
                app.state().composer.push_history(text);
                save_workspace_input_history(active_workspace_dir());
            }

            if (terminal_pane_cwd.find(active_pid) != terminal_pane_cwd.end()) {
                run_terminal_pane_command(active_pid, trimmed);
                return;
            }
            if (trimmed[0] == '/' && handle_slash_command(active_pid, trimmed)) {
                return;
            }
            if (trimmed[0] == '!') {
                handle_bang_command(active_pid, trimmed);
                return;
            }
            start_async_llm_turn(active_pid, text);
        };

        auto finalize_diff_decision = [this](const std::string& path, int hunk_idx, bool is_accept) {
            wh::AgentEngine* eng = active_engine();
            if (!eng) return;

            auto find_diff_idx = [](const std::vector<wh::FileDiff>& vec, const std::string& p) -> size_t {
                for (size_t i = 0; i < vec.size(); ++i) {
                    if (vec[i].path == p) return i;
                }
                return std::string::npos;
            };

            const size_t ui_idx  = find_diff_idx(app.state().pending_diffs, path);
            size_t       eng_idx = find_diff_idx(eng->pending_diffs(), path);
            wh::FileDiff* ui_diff = (ui_idx != std::string::npos) ? &app.state().pending_diffs[ui_idx] : nullptr;

            if (eng_idx == std::string::npos) {
                if (!ui_diff) {
                    // Already applied/removed in an earlier callback of accept_all_hunks().
                    return;
                }
                eng->pending_diffs().push_back(*ui_diff);
                eng_idx = eng->pending_diffs().size() - 1;
            }
            wh::FileDiff* eng_diff = &eng->pending_diffs()[eng_idx];

            if (eng_diff->hunks.empty() && eng_diff->before_content != eng_diff->after_content) {
                wh::FileDiff computed = wh::compute_file_diff(path, eng_diff->before_content, eng_diff->after_content);
                eng_diff->hunks   = std::move(computed.hunks);
                eng_diff->added   = computed.added;
                eng_diff->removed = computed.removed;
                if (eng_diff->before_sha256.empty() && !eng_diff->is_new_file) {
                    eng_diff->before_sha256 = computed.before_sha256;
                }
            }

            // Sync UI hunk decisions onto the live engine diff (never apply an un-mutated copy!)
            if (ui_diff && ui_diff->hunks.size() == eng_diff->hunks.size()) {
                for (size_t i = 0; i < ui_diff->hunks.size(); ++i) {
                    if (ui_diff->hunks[i].decision != wh::HunkDecision::Pending) {
                        eng_diff->hunks[i].decision = ui_diff->hunks[i].decision;
                    }
                }
            }
            const wh::HunkDecision explicit_dec = is_accept ? wh::HunkDecision::Accepted : wh::HunkDecision::Rejected;
            if (hunk_idx >= 0 && static_cast<size_t>(hunk_idx) < eng_diff->hunks.size()) {
                eng_diff->hunks[static_cast<size_t>(hunk_idx)].decision = explicit_dec;
            } else if (hunk_idx < 0) {
                for (auto& h : eng_diff->hunks) {
                    if (h.decision == wh::HunkDecision::Pending) h.decision = explicit_dec;
                }
            }

            size_t pending_cnt  = 0;
            size_t accepted_cnt = 0;
            for (const auto& h : eng_diff->hunks) {
                if (h.decision == wh::HunkDecision::Pending)  ++pending_cnt;
                if (h.decision == wh::HunkDecision::Accepted) ++accepted_cnt;
            }

            // Multi-hunk diff still has undecided hunks: keep staged in engine & UI so user can finish reviewing.
            if (pending_cnt > 0) {
                app.state().pending_diffs   = eng->pending_diffs();
                app.state().active_diff_idx = static_cast<int>(eng_idx);
                return;
            }

            const bool already_applied = eng_diff->applied || eng->is_diff_applied(eng_idx);
            const std::string& ws_dir  = eng->config().workspace_dir;
            const std::filesystem::path full = std::filesystem::path(ws_dir) / path;

            // Every hunk was rejected.
            if (accepted_cnt == 0) {
                if (!already_applied) {
                    (void)eng->discard_diff(eng_idx);
                    const std::string msg = "[diff] rejected " + path + " (no changes written)";
                    app.state().status_flash = "Rejected diff: " + path;
                    app.state().terminal_logs.push_back(msg);
                    sync_state();
                    return;
                }

                // H1: Diff was ALREADY applied to disk -> CAS-verify and actually revert/unlink on disk!
                if (!wh::SafetyPolicy::is_path_within_workspace(ws_dir, full.string())) {
                    const std::string msg = "[diff] revert error: path outside workspace: " + path;
                    app.state().status_flash = msg;
                    app.state().terminal_logs.push_back(msg);
                    sync_state();
                    return;
                }

                std::string live_disk;
                if (!read_regular_file_exact_bytes(full, live_disk) ||
                    wh::Sha256::hash_hex(live_disk) != wh::Sha256::hash_hex(eng_diff->after_content)) {
                    const std::string msg = "[diff] revert conflict on " + path +
                                            ": disk modified since apply (not reverted)";
                    app.state().status_flash = msg;
                    app.state().terminal_logs.push_back(msg);
                    sync_state();
                    return;
                }

                const bool is_new = eng_diff->is_new_file ||
                                    (eng_diff->before_content.empty() && eng_diff->before_sha256.empty());
                if (is_new) {
                    std::error_code rm_ec;
                    if (!std::filesystem::remove(full, rm_ec) || rm_ec) {
                        const std::string msg = "[diff] revert error removing " + path + ": " +
                                                (rm_ec ? rm_ec.message() : "file not found");
                        app.state().status_flash = msg;
                        app.state().terminal_logs.push_back(msg);
                        sync_state();
                        return;
                    }
                } else {
                    std::string werr;
                    if (!atomic_write_regular_file_bytes(full, eng_diff->before_content, &werr)) {
                        const std::string msg = "[diff] revert error writing " + path + ": " + werr;
                        app.state().status_flash = msg;
                        app.state().terminal_logs.push_back(msg);
                        sync_state();
                        return;
                    }
                    std::string verify_disk;
                    if (!read_regular_file_exact_bytes(full, verify_disk) ||
                        verify_disk != eng_diff->before_content) {
                        const std::string msg = "[diff] revert verification mismatch for " + path;
                        app.state().status_flash = msg;
                        app.state().terminal_logs.push_back(msg);
                        sync_state();
                        return;
                    }
                }

                (void)eng->discard_diff(eng_idx);
                const std::string msg = "[diff] reverted on disk: " + path;
                app.state().status_flash = "Reverted: " + path;
                app.state().terminal_logs.push_back(msg);
                sync_state();
                return;
            }

            const std::string expected_content = wh::apply_accepted_hunks(*eng_diff);

            // H1: Already-applied diff with full Accept or partial-hunk Accept+Reject.
            if (already_applied) {
                if (!wh::SafetyPolicy::is_path_within_workspace(ws_dir, full.string())) {
                    const std::string msg = "[diff] error: path outside workspace: " + path;
                    app.state().status_flash = msg;
                    app.state().terminal_logs.push_back(msg);
                    sync_state();
                    return;
                }

                std::string live_disk;
                if (!read_regular_file_exact_bytes(full, live_disk) ||
                    wh::Sha256::hash_hex(live_disk) != wh::Sha256::hash_hex(eng_diff->after_content)) {
                    const std::string msg = "[diff] conflict on " + path +
                                            ": disk modified since apply";
                    app.state().status_flash = msg;
                    app.state().terminal_logs.push_back(msg);
                    sync_state();
                    return;
                }

                if (expected_content == eng_diff->after_content) {
                    (void)eng->discard_diff(eng_idx);
                    const std::string msg = "[diff] applied " + path + " (verified on disk)";
                    app.state().status_flash = "Applied: " + path;
                    app.state().terminal_logs.push_back(msg);
                    sync_state();
                    return;
                }

                // Partial-hunk acceptance on an already-applied diff: write ONLY Accepted hunks onto before_content!
                std::string werr;
                if (!atomic_write_regular_file_bytes(full, expected_content, &werr)) {
                    const std::string msg = "[diff] error applying partial hunks to " + path + ": " + werr;
                    app.state().status_flash = msg;
                    app.state().terminal_logs.push_back(msg);
                    sync_state();
                    return;
                }
                std::string verify_disk;
                if (!read_regular_file_exact_bytes(full, verify_disk) || verify_disk != expected_content) {
                    const std::string msg = "[diff] error: disk verification mismatch for " + path;
                    app.state().status_flash = msg;
                    app.state().terminal_logs.push_back(msg);
                    sync_state();
                    return;
                }
                (void)eng->discard_diff(eng_idx);
                const std::string msg = "[diff] applied accepted hunks to " + path;
                app.state().status_flash = "Applied: " + path;
                app.state().terminal_logs.push_back(msg);
                sync_state();
                return;
            }

            // Unapplied staged diff: apply via AgentEngine (with before_sha256 CAS check) and verify disk bytes.
            std::string err;
            if (eng->apply_pending_diff(path, &err)) {
                std::string verify_disk;
                if (read_regular_file_exact_bytes(full, verify_disk) && verify_disk == expected_content) {
                    const std::string msg = "[diff] applied accepted hunks to " + path;
                    app.state().status_flash = "Applied: " + path;
                    app.state().terminal_logs.push_back(msg);
                } else {
                    const std::string msg = "[diff] error: disk verification mismatch for " + path;
                    app.state().status_flash = msg;
                    app.state().terminal_logs.push_back(msg);
                }
            } else {
                const std::string msg = "[diff] error applying " + path + ": " + err;
                app.state().status_flash = msg;
                app.state().terminal_logs.push_back(msg);
            }
            sync_state();
        };

        app.on_accept_hunk = [finalize_diff_decision](const std::string& path, int hunk_idx) {
            finalize_diff_decision(path, hunk_idx, /*is_accept=*/true);
        };
        app.on_reject_hunk = [finalize_diff_decision](const std::string& path, int hunk_idx) {
            finalize_diff_decision(path, hunk_idx, /*is_accept=*/false);
        };
        app.on_create_checkpoint = [this](const std::string& label) {
            wh::AgentEngine* eng = active_engine();
            if (!eng) return;
            std::string msg;
            auto ck = create_workspace_checkpoint(eng, label.empty() ? "manual" : label, &msg);
            app.state().status_flash = msg;
            app.state().terminal_logs.push_back(msg);
            if (ck.id > 0) {
                app.state().selected_ckpt_idx = 1; // highlight newest checkpoint
                app.state().ckpt_scroll = 0;
            }
            sync_state();
        };
        app.on_restore_checkpoint = [this](uint32_t id) {
            wh::AgentEngine* eng = active_engine();
            if (!eng) return;
            std::string msg;
            (void)restore_workspace_checkpoint(eng, id, &msg);
            app.state().status_flash = msg;
            app.state().terminal_logs.push_back(msg);
            sync_state();
        };
        app.on_toggle_step = [this](int step_idx) {
            wh::AgentEngine* eng = active_engine();
            if (!eng) return;
            auto steps = eng->ledger().plan_steps();
            if (step_idx < 0 || step_idx >= static_cast<int>(steps.size())) return;
            auto& s = steps[static_cast<size_t>(step_idx)];
            const char* next_lbl = "pendente";
            if (s.status == wh::StepStatus::Pending)         { s.status = wh::StepStatus::InProgress; next_lbl = "em andamento"; }
            else if (s.status == wh::StepStatus::InProgress) { s.status = wh::StepStatus::Done;       next_lbl = "concluido"; }
            else                                             { s.status = wh::StepStatus::Pending;    next_lbl = "pendente"; }
            eng->ledger().set_plan_steps(steps);
            app.state().status_flash = "[step] " + s.title + " -> " + next_lbl;
            sync_state();
        };
        app.on_clear_steps = [this]() {
            wh::AgentEngine* eng = active_engine();
            if (!eng) return;
            eng->ledger().set_plan_steps({});
            app.state().selected_step_idx = 0;
            app.state().steps_scroll = 0;
            app.state().status_flash = "[steps] Checklist limpo";
            sync_state();
        };
        app.on_manual_handoff = [this]() {
            (void)handle_slash_command(space_mgr.active_pane_id(), "/handoff");
        };

        // W6 Non-Blocking Live Poll Tick (drains async turn state + approval modal + WarpGrid telemetry)
        app.on_poll_tick = [this](wh::tui::WorkbenchState& st) {
            // 0. Sync remote mode cycle triggered from Collie phone
            if (int rmode = remote_mode_request_.exchange(-1, std::memory_order_acq_rel); rmode >= 0) {
                if (app.on_change_execution_mode) {
                    app.on_change_execution_mode(rmode);
                }
                st.status_flash = "[collie] modo -> " +
                                  std::string(wh::execution_mode_name(static_cast<wh::AgentExecutionMode>(std::clamp(rmode, 0, 2))));
            }

            // 1. Drain remote Collie prompts (only when idle so we never double-spawn)
            if (!turn_running_.load(std::memory_order_acquire)) {
                std::pair<std::string, std::string> next_remote;
                bool has_remote = false;
                {
                    std::lock_guard<std::mutex> lk(remote_mu);
                    if (!remote_prompts.empty()) {
                        next_remote = std::move(remote_prompts.front());
                        remote_prompts.pop_front();
                        has_remote = true;
                    }
                }
                if (has_remote) {
                    std::string rtrimmed = wh::trim_ws(next_remote.second);
                    if (terminal_pane_cwd.find(next_remote.first) != terminal_pane_cwd.end()) {
                        run_terminal_pane_command(next_remote.first, rtrimmed);
                    } else if (!rtrimmed.empty() && rtrimmed[0] == '/' &&
                               handle_slash_command(next_remote.first, rtrimmed)) {
                        // handled as slash command
                    } else if (!rtrimmed.empty() && rtrimmed[0] == '!') {
                        // Running a shell command clears the composer; keep what the local user is typing.
                        const std::string draft     = st.input_buffer;
                        const auto        draft_cur = st.input_cursor;
                        handle_bang_command(next_remote.first, rtrimmed);
                        st.input_buffer = draft;
                        st.input_cursor = draft_cur;
                    } else {
                        start_async_llm_turn(next_remote.first, next_remote.second, /*from_remote=*/true);
                    }
                }
            }

            // 2. Drain shared async turn state under turn_mu_
            bool need_open_modal  = false;
            bool need_close_modal = false;
            wh::ApprovalRequest modal_req;
            bool finished_now = false;
            bool was_shell_task = false;
            bool was_subagent_task = false;
            std::string fin_pid;
            std::string fin_shell_reply;
            int fin_shell_exit = 0;
            bool fin_subagent_ok = false;
            std::string fin_subagent_reply;
            std::string fin_subagent_summary;
            wh::AgentEngine::TurnResult fin_res;
            std::string fin_sup_alert;
            std::string fin_gamify_badge;
            float fin_tok_s = 0.0f;
            uint64_t fin_tokens = 0;
            bool fin_collie_reply_finalized = false;

            std::vector<std::string> skill_notices;
            std::string skill_notice_pid;
            {
                std::lock_guard<std::mutex> lk(turn_mu_);
                for (auto& l : shared_turn_.pending_logs) {
                    st.terminal_logs.push_back(std::move(l));
                }
                shared_turn_.pending_logs.clear();
                if (!shared_turn_.pending_skill_notices.empty()) {
                    skill_notices = std::move(shared_turn_.pending_skill_notices);
                    shared_turn_.pending_skill_notices.clear();
                    skill_notice_pid = shared_turn_.pane_id;
                }

                if (shared_turn_.has_live_diffs) {
                    st.pending_diffs = shared_turn_.live_pending_diffs;
                    shared_turn_.has_live_diffs = false;
                }
                if (shared_turn_.has_live_steps) {
                    st.steps = shared_turn_.live_steps;
                    shared_turn_.has_live_steps = false;
                }
                if (shared_turn_.has_live_checkpoints) {
                    st.checkpoints = shared_turn_.live_checkpoints;
                    shared_turn_.has_live_checkpoints = false;
                }

                if (turn_running_.load(std::memory_order_acquire) || shared_turn_.turn_finished) {
                    if (!shared_turn_.ttsr_alert.empty()) {
                        st.supervisor_alert = shared_turn_.ttsr_alert;
                    }
                }

                if (shared_turn_.approval_resolved_remotely) {
                    shared_turn_.approval_resolved_remotely = false;
                    if (st.approval.visible) {
                        need_close_modal = true;
                    }
                }

                if (turn_running_.load(std::memory_order_acquire)) {
                    st.live.active              = true;
                    live_turn_pid_              = shared_turn_.pane_id;
                    st.live.phase               = shared_turn_.phase;
                    st.live.active_tool         = shared_turn_.active_tool;
                    st.live.live_tokens         = shared_turn_.live_tokens;
                    st.live.uncommitted_tokens  = shared_turn_.uncommitted_tokens;
                    st.live.live_tok_s          = shared_turn_.live_tok_s;
                    const auto now_tp = std::chrono::steady_clock::now();
                    const double wall_s = std::chrono::duration<double>(now_tp - shared_turn_.started_at).count();
                    const bool in_round = shared_turn_.round_started_at.time_since_epoch().count() != 0;
                    st.live.round_sec =
                        in_round ? std::chrono::duration<double>(now_tp - shared_turn_.round_started_at).count() : 0.0;
                    st.live.elapsed_sec         = std::max(shared_turn_.elapsed_sec, wall_s);
                    st.live.streaming_reasoning = shared_turn_.streaming_reasoning;
                    st.live.streaming_content   = shared_turn_.streaming_content;

                    if (shared_turn_.approval_pending && !st.approval.visible) {
                        need_open_modal = true;
                        modal_req = shared_turn_.pending_approval_req;
                    } else if (!shared_turn_.approval_pending && st.approval.visible) {
                        need_close_modal = true;
                    }
                }

                if (shared_turn_.turn_finished) {
                    finished_now         = true;
                    was_shell_task       = shared_turn_.is_shell_task;
                    was_subagent_task    = shared_turn_.is_subagent_task;
                    fin_pid              = shared_turn_.pane_id;
                    fin_shell_reply      = std::move(shared_turn_.finished_shell_reply);
                    fin_shell_exit       = shared_turn_.finished_shell_exit;
                    fin_subagent_ok      = shared_turn_.finished_subagent_ok;
                    fin_subagent_reply   = std::move(shared_turn_.finished_subagent_reply);
                    fin_subagent_summary = std::move(shared_turn_.finished_subagent_summary);
                    fin_res              = std::move(shared_turn_.finished_result);
                    fin_sup_alert        = std::move(shared_turn_.finished_supervisor_alert);
                    fin_gamify_badge     = std::move(shared_turn_.finished_gamification_badge);
                    fin_tok_s            = shared_turn_.finished_tok_s;
                    fin_tokens           = shared_turn_.finished_tokens;
                    fin_collie_reply_finalized = shared_turn_.collie_reply_finalized;
                    shared_turn_.turn_finished = false;
                }
            }

            if (!skill_notices.empty()) {
                const std::string target_pid =
                    skill_notice_pid.empty() ? space_mgr.active_pane_id() : skill_notice_pid;
                for (const auto& sn : skill_notices) {
                    append_chat_message(target_pid, wh::Role::System, sn, /*mirror_to_space=*/false);
                }
                app.show_toast(compact_snippet(skill_notices.back(), 72), 4500);
            }

            if (need_close_modal && st.approval.visible) {
                app.close_approval_modal();
            }
            if (need_open_modal) {
                app.open_approval_modal(modal_req.tool_name, modal_req.target,
                                        modal_req.reason, modal_req.mode_label);
            }

            // 3. Merge live WarpGrid telemetry ONLY when active pane targets local/WarpGrid!
            st.live.phase_detail.clear();
            const bool waiting_on_model = st.live.phase != "tool" && st.live.phase != "aguardando aprovacao" &&
                                          st.live.phase.rfind("agente:", 0) != 0;
            const bool local_wg = active_pane_uses_local_warpgrid();
            if (local_wg) {
                wh::warpgrid::WarpGridSnapshot snap_copy;
                wh::warpgrid::AdvisorActions   act_copy;
                uint64_t seq_copy = 0;
                {
                    std::lock_guard<std::mutex> lk(wg_mu);
                    snap_copy = wg_cached_snap;
                    act_copy  = wg_cached_actions;
                    seq_copy  = wg_cached_seq;
                }
                if (seq_copy != wg_applied_seq) {
                    const bool prev_wg = st.cockpit.warpgrid_connected;
                    if (snap_copy.online != prev_wg) {
                        refresh_local_profile_readiness();
                        refresh_model_picker_items(false);
                        st.available_profiles = profile_mgr.list();
                        const std::string def_id = profile_mgr.default_profile_id();
                        std::stable_sort(st.available_profiles.begin(), st.available_profiles.end(),
                                         [&](const wh::AccountProfile& a, const wh::AccountProfile& b) {
                                             const bool a_def = (!def_id.empty() && a.id == def_id);
                                             const bool b_def = (!def_id.empty() && b.id == def_id);
                                             if (a_def != b_def) return a_def;
                                             if (a.detected_ready != b.detected_ready) return a.detected_ready;
                                             return false;
                                         });
                    }
                }
                if (seq_copy > 0 && snap_copy.online) {
                    if (st.live.active) {
                        if (snap_copy.live_decode_tps > 0.05f && st.live.live_tok_s < 0.05f) {
                            st.live.live_tok_s = snap_copy.live_decode_tps;
                        }
                        // While a tool runs or an approval waits, the slot data is from the previous round.
                        wh::tui::LiveSlotStats slot;
                        slot.active         = snap_copy.slot_active && waiting_on_model;
                        slot.parse_mode     = snap_copy.slot_parse_mode;
                        slot.pos            = snap_copy.slot_pos;
                        slot.generated      = snap_copy.slot_generated;
                        slot.cached_tokens  = snap_copy.slot_cached_tokens;
                        slot.tool_buf_bytes = snap_copy.slot_tool_buf_bytes;
                        slot.decode_tok_s   = snap_copy.live_decode_tps;
                        wh::tui::apply_live_slot_stats(st.live, slot);
                    }
                    if (seq_copy != wg_applied_seq) {
                        wg_applied_seq = seq_copy;
                        // Only surface genuinely user-actionable alerts (loop pause or KV>85% pressure);
                        // keep routine local tier/concurrency telemetry silent so the chat never gets spammed.
                        std::string user_alert;
                        if (act_copy.immediate_l4_loop_pause) {
                            user_alert = "WarpGrid detectou repeticao em loop — turno pausado";
                        } else if (act_copy.trigger_microcompact_n0 && act_copy.kv_usage_pct > 85.0f) {
                            user_alert = "KV cache alto (" + std::to_string(static_cast<int>(act_copy.kv_usage_pct)) +
                                         "%) — compactacao automatica recomendada (/handoff)";
                        }
                        if (!user_alert.empty()) {
                            if (user_alert != last_wg_advisor_reason_) {
                                last_wg_advisor_reason_ = user_alert;
                                st.status_flash = user_alert;
                                st.terminal_logs.push_back("[warpgrid] " + user_alert);
                            }
                        } else {
                            last_wg_advisor_reason_.clear();
                        }
                    }
                }
            }

            // 4. Finalize completed async turn (join worker cleanly on UI thread)
            if (finished_now) {
                if (turn_worker_.joinable()) {
                    turn_worker_.join();
                }
                st.live.active = false;
                st.live.uncommitted_tokens = 0;
                st.live.round_sec = 0.0;
                st.live.phase.clear();
                st.live.active_tool.clear();
                st.live.streaming_reasoning.clear();
                st.live.streaming_content.clear();
                if (st.approval.visible) {
                    app.close_approval_modal();
                }

                if (was_shell_task) {
                    append_chat_message(fin_pid, wh::Role::Assistant, fin_shell_reply);
                    space_mgr.set_pane_state(fin_pid, fin_shell_exit == 0 ? wh::PaneState::Done : wh::PaneState::Blocked);
                    emit_collie_beacon_async("done", "shell-done", store_session_id, st.workspace_dir);
                    sync_state();
                } else if (was_subagent_task) {
                    append_chat_message(fin_pid, wh::Role::Assistant, fin_subagent_reply);
                    space_mgr.set_pane_state(fin_pid, fin_subagent_ok ? wh::PaneState::Done : wh::PaneState::Blocked);
                    st.status_flash = fin_subagent_summary;
                    emit_collie_beacon_async("done", fin_subagent_summary, store_session_id, st.workspace_dir);
                    sync_state();
                } else {
                    if (fin_tok_s > 0.05f)  st.last_tok_s = fin_tok_s;
                    if (fin_tokens > 0)     st.last_turn_tokens = fin_tokens;
                    st.supervisor_alert   = fin_sup_alert;
                    st.gamification_badge = fin_gamify_badge;

                    if (!fin_res.ok) {
                        std::string err_line = "[error] " + fin_res.error;
                        if (fin_res.error.find("Connection refused") != std::string::npos ||
                            fin_res.error.find("connect failed") != std::string::npos) {
                            std::string ep_hint;
                            if (auto eit = pane_engines.find(fin_pid); eit != pane_engines.end() && eit->second) {
                                ep_hint = eit->second->config().endpoint;
                            }
                            err_line += "\n  -> Servidor offline";
                            if (!ep_hint.empty()) err_line += " (" + ep_hint + ")";
                            err_line += ". Pressione F6 (ou /model) para escolher um modelo ✓ pronto, ou inicie o WarpGrid com 'mako qwen'.";
                        }
                        st.terminal_logs.push_back(err_line);
                        append_chat_message(fin_pid, wh::Role::Assistant, err_line);
                        space_mgr.emit_pane_settled(fin_pid, "unanswered", "error", /*transition_to_idle=*/false);
                        space_mgr.set_pane_state(fin_pid, wh::PaneState::Blocked);
                        st.status_flash = (fin_res.error.find("Cancel") != std::string::npos)
                                              ? "Turno cancelado"
                                              : ("Erro: " + compact_snippet(fin_res.error, 48));
                        emit_collie_beacon_async("done", "turn-error", store_session_id, st.workspace_dir);
                    } else {
                        if (!fin_collie_reply_finalized) {
                            space_mgr.append_pane_event(fin_pid, "reply", fin_res.assistant_text);
                        }
                        space_mgr.emit_pane_settled(fin_pid, "answered", "", /*transition_to_idle=*/false);
                        space_mgr.set_pane_state(fin_pid, wh::PaneState::Done);
                        {
                            // Clear any resolved/applied diff cards so chat never appears frozen on [Diff: ... ACCEPTED]
                            st.pending_diffs.erase(
                                std::remove_if(st.pending_diffs.begin(), st.pending_diffs.end(), [](const wh::FileDiff& d) {
                                    if (!d.applied) return false;
                                    return std::all_of(d.hunks.begin(), d.hunks.end(), [](const wh::DiffHunk& h) {
                                        return h.decision != wh::HunkDecision::Pending;
                                    });
                                }),
                                st.pending_diffs.end());
                            const int xp_earned =
                                25 + static_cast<int>(fin_res.tool_calls_executed) * 15 +
                                (fin_sup_alert.empty() ? 20 : 0);
                            const std::string headline =
                                "[missao] Missao concluida! +" + std::to_string(xp_earned) + " XP";
                            std::ostringstream m_oss;
                            if (fin_tok_s > 0.1f) {
                                char tbuf[32];
                                std::snprintf(tbuf, sizeof(tbuf), " · %.1f tok/s", fin_tok_s);
                                m_oss << tbuf;
                            }
                            if (fin_res.tool_calls_executed > 0) {
                                m_oss << " · " << fin_res.tool_calls_executed << " acao(oes)";
                            }
                            const std::string stats = m_oss.str();
                            const std::string badge = fin_gamify_badge.empty() ? "" : (" · " + fin_gamify_badge);
                            append_chat_message(fin_pid, wh::Role::System, headline + badge + stats,
                                                /*mirror_to_space=*/false);
                            // The toast lands in the status bar, which already shows the badge.
                            app.show_toast(compact_snippet(headline + stats, 76), 5000);
                        }
                        emit_collie_beacon_async("done", "turn-ok", store_session_id, st.workspace_dir);
                    }
                    if (auto eit = pane_engines.find(fin_pid); eit != pane_engines.end() && eit->second) {
                        auto csnap = eit->second->cockpit().snapshot();
                        wh::ProfileKind pk = wh::ProfileKind::WarpGrid;
                        if (auto pit = pane_profile_kinds.find(fin_pid); pit != pane_profile_kinds.end()) {
                            pk = pit->second;
                        }
                        enrich_cockpit_snapshot(csnap, eit->second->config().workspace_dir,
                                                st.branch, st.git_remote_label,
                                                eit->second->config().endpoint, pk);
                        space_mgr.update_pane_cockpit(fin_pid, csnap);
                    }
                    sync_state();
                }
            }

            // Every tick, every provider: the cockpit always shows the engine's current numbers.
            if (auto eit = pane_engines.find(space_mgr.active_pane_id());
                eit != pane_engines.end() && eit->second) {
                st.cockpit = build_live_cockpit(*eit->second, eit->first, eit->second->config().workspace_dir,
                                                st.branch, st.git_remote_label);
            }

            // 5. Non-blocking Linux inotify poll
            if (file_tracker.is_watching_enabled()) {
                auto ext_changes = file_tracker.poll_external_changes();
                if (!ext_changes.empty()) {
                    std::string first_name = std::filesystem::path(ext_changes.front().path).filename().string();
                    std::string note = std::string("[inotify] external ") +
                                       (ext_changes.front().deleted ? "delete: " : "edit: ") +
                                       first_name;
                    if (ext_changes.size() > 1) {
                        note += " (+" + std::to_string(ext_changes.size() - 1) + " more)";
                    }
                    st.status_flash = note;
                    st.terminal_logs.push_back(std::move(note));
                }
            }

#ifndef _WIN32
            // 6. Non-blocking mako-daemon event scoop
            if (daemon_client.is_connected()) {
                (void)daemon_client.poll_events(0, [&](const wh::daemon::DaemonEvent& ev) {
                    if (ev.type == "pane.exited") {
                        std::string note = "[daemon] pane " + ev.pane_id +
                                           " exited (code=" + std::to_string(ev.exit_code) + ")";
                        st.status_flash = note;
                        st.terminal_logs.push_back(std::move(note));
                    }
                });
            }
#endif

            // 7. Periodic cockpit refresh (1.5s cadence, skipped while active engine is mid-turn to avoid races)
            const int64_t now = steady_now_ms();
            if (now - last_poll_ms < 1500) return;
            last_poll_ms = now;
            if (!turn_running_.load(std::memory_order_acquire)) {
                st.gamification_badge = format_gamification_badge_now();
                if (wh::AgentEngine* eng = active_engine()) {
                    const bool collect_ac = st.layout.agentcenter_open;
                    eng->cockpit().update_machine_health(wh::sample_machine_health());
                    eng->cockpit().set_collie_status(
                        collie_server.running() || collie_external_active,
                        collie_server.is_phone_active(), collie_bound_desc);
                    st.cockpit = build_live_cockpit(*eng, space_mgr.active_pane_id(), eng->config().workspace_dir,
                                                    st.branch, st.git_remote_label);
                    space_mgr.update_pane_cockpit(space_mgr.active_pane_id(), st.cockpit);
                    if (collect_ac) {
                        wh::InsightOptions iopts;
                        iopts.handoff_index = &handoff_idx;
                        st.insights = wh::evaluate_insights(space_mgr.snapshot_spaces(), st.cockpit.machine, iopts);
                    }
                    st.spaces = build_space_views(space_mgr);
                }
            }
        };
    }
};

// ============================================================================
// LiveTuiRuntime Public Wrapper + Entrypoint
// ============================================================================

LiveTuiRuntime::LiveTuiRuntime(wh::tui::TuiApp& app,
                               const CliOptions& opts,
                               const wh::HarnessConfig& cfg,
                               wh::ProfileManager& profile_mgr,
                               wh::DiscoveryResult& disc,
                               const std::vector<SpaceLaunchSpec>& launch_spaces)
    : impl(std::make_unique<Impl>(app, opts, cfg, profile_mgr, disc, launch_spaces)) {}

LiveTuiRuntime::~LiveTuiRuntime() = default;

void LiveTuiRuntime::set_active_provider_for_test(std::shared_ptr<wh::LlmProvider> prov) {
    if (!impl || !prov) return;
    if (wh::AgentEngine* eng = impl->active_engine()) {
        eng->set_provider(std::move(prov));
    }
}

bool LiveTuiRuntime::is_turn_running() const {
    return impl && impl->turn_running_.load(std::memory_order_acquire);
}

bool LiveTuiRuntime::is_collie_running() const {
    return impl && impl->collie_server.running();
}

std::string LiveTuiRuntime::collie_bound_address() const {
    return impl ? impl->collie_bound_desc : std::string{};
}

std::string LiveTuiRuntime::active_pane_id() const {
    return impl ? impl->space_mgr.active_pane_id() : std::string{};
}

int run_live_tui_mode(const CliOptions& opts,
                      const wh::HarnessConfig& cfg,
                      wh::ProfileManager& profile_mgr,
                      wh::DiscoveryResult& disc,
                      const std::vector<SpaceLaunchSpec>& launch_spaces) {
    wh::tui::TuiApp app;
    LiveTuiRuntime runtime(app, opts, cfg, profile_mgr, disc, launch_spaces);
    return run_interactive_app(app, opts.no_alt_screen);
}

} // namespace wh::cli
