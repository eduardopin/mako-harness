#include "harness/auto_discover.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace wh {

namespace {

std::string join_rel(const std::string& base, const std::string& rel) {
    if (base.empty()) return rel;
    if (rel.empty()) return base;
    if (base.back() == '/' || base.back() == '\\') {
        return base + rel;
    }
    return base + "/" + rel;
}

std::string env_get(const DiscoveryEnv& env, const std::string& var) {
    return env.get_env ? env.get_env(var) : std::string{};
}

std::string env_find(const DiscoveryEnv& env, const std::string& bin) {
    return env.find_bin ? env.find_bin(bin) : std::string{};
}

bool env_exists(const DiscoveryEnv& env, const std::string& path) {
    return (env.path_exists && !path.empty()) ? env.path_exists(path) : false;
}

std::string env_read(const DiscoveryEnv& env, const std::string& path) {
    return (env.read_file && !path.empty()) ? env.read_file(path) : std::string{};
}

bool env_probe(const DiscoveryEnv& env, const std::string& host, int port) {
    return env.tcp_probe ? env.tcp_probe(host, port) : false;
}

std::string to_lower_copy(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

bool looks_like_secret_key_name(const std::string& lower_key) {
    return lower_key.find("key") != std::string::npos ||
           lower_key.find("token") != std::string::npos ||
           lower_key.find("secret") != std::string::npos ||
           lower_key.find("pass") != std::string::npos ||
           lower_key.find("auth") != std::string::npos ||
           lower_key.find("bearer") != std::string::npos ||
           lower_key.find("credential") != std::string::npos;
}

bool looks_like_secret_value(const std::string& val) {
    if (val.size() >= 12) {
        if (val.rfind("sk-", 0) == 0 || val.rfind("sk_", 0) == 0 ||
            val.rfind("AIza", 0) == 0 || val.rfind("ghp_", 0) == 0 ||
            val.rfind("gho_", 0) == 0 || val.rfind("xoxb-", 0) == 0 ||
            val.rfind("xoxp-", 0) == 0 || val.rfind("Bearer ", 0) == 0 ||
            val.rfind("bearer ", 0) == 0) {
            return true;
        }
    }
    return false;
}

std::string sanitize_url(const std::string& raw_url) {
    std::string u = raw_url;
    const size_t qpos = u.find_first_of("?#");
    if (qpos != std::string::npos) {
        u.resize(qpos);
    }
    const size_t scheme_end = u.find("://");
    if (scheme_end != std::string::npos) {
        const size_t auth_start = scheme_end + 3;
        const size_t path_start = u.find('/', auth_start);
        const size_t at_pos = u.find('@', auth_start);
        if (at_pos != std::string::npos && (path_start == std::string::npos || at_pos < path_start)) {
            u.erase(auth_start, (at_pos - auth_start) + 1);
        }
    }
    return u;
}

std::string sanitize_mcp_target(const Json& server_cfg) {
    if (!server_cfg.is_object()) return "configured";

    const std::string cmd = server_cfg.get("command").as_str();
    if (!cmd.empty()) {
        std::string out = cmd;
        if (server_cfg.get("args").is_array()) {
            bool redact_next = false;
            for (const auto& a : server_cfg.get("args").as_arr()) {
                if (!a.is_string()) continue;
                const std::string arg = a.as_str();
                if (arg.empty()) continue;

                out.push_back(' ');
                if (redact_next) {
                    out += "<redacted>";
                    redact_next = false;
                    continue;
                }

                const size_t eq = arg.find('=');
                if (eq != std::string::npos) {
                    const std::string lhs = arg.substr(0, eq);
                    const std::string rhs = arg.substr(eq + 1);
                    if (looks_like_secret_key_name(to_lower_copy(lhs)) || looks_like_secret_value(rhs)) {
                        out += lhs + "=<redacted>";
                    } else {
                        out += arg;
                    }
                    continue;
                }

                const std::string lower_arg = to_lower_copy(arg);
                if (lower_arg == "-k" ||
                    (lower_arg.rfind("--", 0) == 0 && looks_like_secret_key_name(lower_arg))) {
                    out += arg;
                    redact_next = true;
                    continue;
                }

                if (looks_like_secret_value(arg)) {
                    out += "<redacted>";
                } else {
                    out += arg;
                }
            }
        }
        return out;
    }

    std::string url = server_cfg.get("url").as_str();
    if (url.empty()) url = server_cfg.get("serverUrl").as_str();
    if (!url.empty()) {
        return sanitize_url(url);
    }
    return "configured";
}

void parse_mcp_config_json(const std::string& json_text,
                           const std::string& source_label,
                           std::set<std::string>& seen_ids,
                           std::vector<IntegrationEntry>& out,
                           bool allow_flat_root = false) {
    if (json_text.empty()) return;
    Json root;
    if (!Json::try_parse(json_text, root) || !root.is_object()) return;

    const Json* servers_obj = nullptr;
    if (root.get("mcpServers").is_object()) {
        servers_obj = &root.get("mcpServers");
    } else if (root.get("mcp_servers").is_object()) {
        servers_obj = &root.get("mcp_servers");
    } else if (root.get("servers").is_object()) {
        servers_obj = &root.get("servers");
    } else if (allow_flat_root) {
        // Flat plugin .mcp.json format: { "terraform": { "command": ... }, "github": { "url": ... } }
        bool looks_like_flat_mcp = false;
        for (const auto& [k, v] : root.as_obj()) {
            (void)k;
            if (v.is_object() && (v.has("command") || v.has("url") || v.has("serverUrl"))) {
                looks_like_flat_mcp = true;
                break;
            }
        }
        if (looks_like_flat_mcp) servers_obj = &root;
    }
    if (!servers_obj) return;

    for (const auto& [name, cfg] : servers_obj->as_obj()) {
        if (name.empty() || !cfg.is_object()) continue;
        std::string cmd = cfg.get("command").as_str();
        std::string url = cfg.get("url").as_str();
        if (url.empty()) url = cfg.get("serverUrl").as_str();
        if (cmd.empty() && url.empty()) continue;

        const std::string entry_id = "mcp:" + name;
        if (!seen_ids.insert(entry_id).second) continue;

        IntegrationEntry e;
        e.id                = entry_id;
        e.name              = name;
        e.kind              = "mcp";
        e.source            = source_label;
        e.command_or_target = sanitize_mcp_target(cfg);
        const bool disabled = cfg.get("disabled").as_bool(false);
        e.enabled           = !disabled;
        e.connected         = false;
        e.status_text       = e.enabled ? "pronta" : "desativada";
        out.push_back(std::move(e));
    }
}

void parse_codex_mcp_toml(const std::string& toml_text,
                          const std::string& source_label,
                          std::set<std::string>& seen_ids,
                          std::vector<IntegrationEntry>& out) {
    if (toml_text.empty()) return;
    struct CodexMcp {
        std::string command;
        bool        enabled = true;
    };
    std::map<std::string, CodexMcp> found;
    std::vector<std::string> order;
    std::string cur_srv;
    bool in_env_subtable = false;

    std::istringstream iss(toml_text);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t a = 0;
        while (a < line.size() && std::isspace(static_cast<unsigned char>(line[a]))) ++a;
        std::string t = line.substr(a);
        if (t.empty() || t[0] == '#') continue;
        if (t.front() == '[') {
            size_t close = t.find(']');
            if (close == std::string::npos) continue;
            std::string sec = t.substr(1, close - 1);
            cur_srv.clear();
            in_env_subtable = false;
            static constexpr const char* kPfx = "mcp_servers.";
            if (sec.rfind(kPfx, 0) == 0) {
                std::string rest = sec.substr(std::strlen(kPfx));
                size_t dot = rest.find('.');
                if (dot != std::string::npos) {
                    in_env_subtable = true;
                    cur_srv = rest.substr(0, dot);
                } else {
                    cur_srv = rest;
                }
                if (!cur_srv.empty() && found.find(cur_srv) == found.end()) {
                    found[cur_srv] = CodexMcp{};
                    order.push_back(cur_srv);
                }
            }
            continue;
        }
        if (cur_srv.empty() || in_env_subtable) continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string k = t.substr(0, eq);
        while (!k.empty() && std::isspace(static_cast<unsigned char>(k.back()))) k.pop_back();
        std::string v = t.substr(eq + 1);
        size_t va = 0;
        while (va < v.size() && std::isspace(static_cast<unsigned char>(v[va]))) ++va;
        v = v.substr(va);
        if (k == "command") {
            if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'')) {
                size_t q2 = v.find(v.front(), 1);
                if (q2 != std::string::npos) found[cur_srv].command = v.substr(1, q2 - 1);
            }
        } else if (k == "enabled") {
            if (v.rfind("false", 0) == 0) found[cur_srv].enabled = false;
        }
    }

    for (const auto& name : order) {
        const auto& info = found[name];
        const std::string entry_id = "mcp:" + name;
        if (!seen_ids.insert(entry_id).second) continue;
        IntegrationEntry e;
        e.id                = entry_id;
        e.name              = name;
        e.kind              = "mcp";
        e.source            = source_label;
        e.command_or_target = info.command.empty() ? "configured" : info.command;
        e.enabled           = info.enabled;
        e.connected         = false;
        e.status_text       = e.enabled ? "pronta" : "desativada";
        out.push_back(std::move(e));
    }
}

void apply_catalog_budget_to_profile(AccountProfile& p) {
    if (p.model.empty()) return;
    const TokenBudgetPlan plan = compute_optimal_token_budget(p.model);
    if (p.ctx_hard_limit == 0)      p.ctx_hard_limit      = plan.hard_ctx;
    if (p.ctx_effective_limit == 0) p.ctx_effective_limit = plan.effective_ctx;
}

std::string read_file_bounded(const std::string& path, size_t max_bytes = 1048576) {
    std::ifstream in(path, std::ios::in | std::ios::binary);
    if (!in.is_open()) return {};
    std::string content;
    char buf[4096];
    while (in.good() && content.size() < max_bytes) {
        const size_t want = std::min<size_t>(sizeof(buf), max_bytes - content.size());
        in.read(buf, static_cast<std::streamsize>(want));
        const std::streamsize got = in.gcount();
        if (got <= 0) break;
        content.append(buf, static_cast<size_t>(got));
    }
    return content;
}

std::string parse_git_head_branch(const std::string& head_text) {
    std::string line = head_text;
    const size_t nl = line.find_first_of("\r\n");
    if (nl != std::string::npos) line.resize(nl);
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
    const std::string ref_prefix = "ref: refs/heads/";
    if (line.rfind(ref_prefix, 0) == 0) {
        return line.substr(ref_prefix.size());
    }
    if (line.size() >= 7) {
        return line.substr(0, 7);
    }
    return line;
}

} // namespace

bool fast_tcp_probe(const std::string& host, int port, int timeout_ms) {
    if (port <= 0 || port > 65535) return false;
    const int bounded_ms = std::clamp(timeout_ms, 5, 120);
    const std::string ip = (host.empty() || host == "localhost") ? "127.0.0.1" : host;

#if defined(_WIN32)
    WSADATA wsa{};
    if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        ::WSACleanup();
        return false;
    }
    u_long mode = 1;
    ::ioctlsocket(s, FIONBIO, &mode);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    if (::inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
        ::closesocket(s);
        ::WSACleanup();
        return false;
    }

    int rc = ::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    bool ok = false;
    if (rc == 0) {
        ok = true;
    } else if (::WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(s, &wfds);
        timeval tv{};
        tv.tv_sec = bounded_ms / 1000;
        tv.tv_usec = (bounded_ms % 1000) * 1000;
        if (::select(0, nullptr, &wfds, nullptr, &tv) > 0) {
            int so_err = 0;
            int len = sizeof(so_err);
            if (::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &len) == 0 && so_err == 0) {
                ok = true;
            }
        }
    }
    ::closesocket(s);
    ::WSACleanup();
    return ok;
#else
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        ::close(fd);
        return false;
    }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (::inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
        ::close(fd);
        return false;
    }

    int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    bool ok = false;
    if (rc == 0) {
        ok = true;
    } else if (errno == EINPROGRESS) {
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        int prc = ::poll(&pfd, 1, bounded_ms);
        if (prc > 0 && (pfd.revents & (POLLOUT | POLLERR | POLLHUP))) {
            int so_err = 0;
            socklen_t len = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                ok = true;
            }
        }
    }

    ::close(fd);
    return ok;
#endif
}

namespace {

int parse_port_from_str(const std::string& s) {
    if (s.empty()) return 0;
    size_t start = 0;
    size_t end = s.size();
    while (start < end && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    if (start >= end) return 0;
    int val = 0;
    for (size_t i = start; i < end; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) return 0;
        val = val * 10 + (s[i] - '0');
        if (val > 65535) return 0;
    }
    return val;
}

int parse_port_from_url(const std::string& raw) {
    std::string s = raw;
    size_t pos = s.find("://");
    if (pos != std::string::npos) s = s.substr(pos + 3);
    size_t slash = s.find('/');
    if (slash != std::string::npos) s = s.substr(0, slash);
    size_t colon = s.rfind(':');
    if (colon == std::string::npos) return 0;
    return parse_port_from_str(s.substr(colon + 1));
}

bool is_valid_http_endpoint_syntax(const std::string& ep) {
    if (ep.empty()) return false;
    for (char c : ep) {
        if (std::isspace(static_cast<unsigned char>(c)) || static_cast<unsigned char>(c) < 0x20) {
            return false;
        }
    }
    size_t pos = ep.find("://");
    if (pos == std::string::npos) return false;
    std::string scheme = ep.substr(0, pos);
    if (scheme != "http" && scheme != "https") return false;
    std::string rest = ep.substr(pos + 3);
    size_t slash = rest.find('/');
    std::string authority = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    if (authority.empty()) return false;
    size_t colon = authority.rfind(':');
    std::string host = (colon == std::string::npos) ? authority : authority.substr(0, colon);
    if (host.empty()) return false;
    if (colon != std::string::npos) {
        int port = parse_port_from_str(authority.substr(colon + 1));
        if (port <= 0 || port > 65535) return false;
    }
    return true;
}

std::vector<int> scan_running_warpgrid_ports() {
    std::vector<int> ports;
#if defined(__linux__)
    namespace fs = std::filesystem;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator("/proc", ec)) {
        if (ec) break;
        const std::string name = entry.path().filename().string();
        if (name.empty() || !std::isdigit(static_cast<unsigned char>(name[0]))) continue;
        std::ifstream in(entry.path() / "cmdline", std::ios::in | std::ios::binary);
        if (!in.is_open()) continue;
        std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (raw.empty()) continue;

        std::vector<std::string> argv;
        size_t i = 0;
        while (i < raw.size()) {
            size_t nul = raw.find('\0', i);
            if (nul == std::string::npos) nul = raw.size();
            if (nul > i) argv.push_back(raw.substr(i, nul - i));
            i = nul + 1;
        }
        if (argv.empty()) continue;

        bool is_wg = false;
        for (size_t k = 0; k < std::min<size_t>(argv.size(), 3); ++k) {
            std::string low = argv[k];
            for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (low.find("warpgrid-cuda") != std::string::npos ||
                low.find("warpgrid-nocuda") != std::string::npos ||
                low.find("warpgrid-server") != std::string::npos ||
                low.find("/warpgrid") != std::string::npos ||
                low == "warpgrid") {
                is_wg = true;
                break;
            }
        }
        if (!is_wg) continue;

        for (size_t k = 0; k < argv.size(); ++k) {
            int p = 0;
            if ((argv[k] == "--port" || argv[k] == "-p") && k + 1 < argv.size()) {
                p = parse_port_from_str(argv[k + 1]);
            } else if (argv[k].rfind("--port=", 0) == 0) {
                p = parse_port_from_str(argv[k].substr(7));
            }
            if (p > 0 && p <= 65535) {
                if (std::find(ports.begin(), ports.end(), p) == ports.end()) {
                    ports.push_back(p);
                }
            }
        }
    }
#endif
    return ports;
}

std::string probe_loopback_v1_model_id(const std::string& host, int port, int timeout_ms = 200) {
#if defined(_WIN32)
    (void)host; (void)port; (void)timeout_ms;
    return {};
#else
    if (port <= 0 || port > 65535) return {};
    std::string ip = (host == "localhost" || host == "::1" || host.empty()) ? "127.0.0.1" : host;
    if (ip != "127.0.0.1") return {};

    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return {};

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(static_cast<uint16_t>(port));
    ::inet_pton(AF_INET, ip.c_str(), &addr.sin_addr);

    int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    bool connected = (rc == 0);
    if (!connected && errno == EINPROGRESS) {
        struct pollfd pfd{fd, POLLOUT, 0};
        if (::poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLOUT)) {
            int so_err = 0;
            socklen_t len = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                connected = true;
            }
        }
    }
    if (!connected) {
        ::close(fd);
        return {};
    }

    const std::string req =
        "GET /v1/models HTTP/1.1\r\n"
        "Host: 127.0.0.1:" + std::to_string(port) + "\r\n"
        "Connection: close\r\n\r\n";
    ssize_t sent = ::send(fd, req.data(), req.size(), MSG_NOSIGNAL);
    if (sent <= 0) {
        ::close(fd);
        return {};
    }

    std::string resp;
    char buf[2048];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (resp.size() < 32768) {
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                       deadline - std::chrono::steady_clock::now()).count();
        if (rem <= 0) break;
        struct pollfd pfd{fd, POLLIN, 0};
        int prc = ::poll(&pfd, 1, static_cast<int>(rem));
        if (prc <= 0) break;
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        resp.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);

    const size_t body_pos = resp.find("\r\n\r\n");
    if (body_pos == std::string::npos) return {};
    const std::string body = resp.substr(body_pos + 4);
    Json doc;
    if (!Json::try_parse(body, doc) || !doc.is_object()) return {};
    const Json& data = doc.get("data");
    if (data.is_array() && !data.as_arr().empty() && data.as_arr()[0].is_object()) {
        return data.as_arr()[0].get("id").as_str();
    }
    return {};
#endif
}

} // namespace

LiveWarpGridInfo discover_live_warpgrid(const DiscoveryEnv& env) {
    LiveWarpGridInfo info;
    std::vector<int> candidates;
    auto push_port = [&](int p) {
        if (p > 0 && p <= 65535 &&
            std::find(candidates.begin(), candidates.end(), p) == candidates.end()) {
            candidates.push_back(p);
        }
    };

    // 1. Explicit env vars take highest priority
    const std::string env_ep = env_get(env, "WARPGRID_ENDPOINT");
    if (!env_ep.empty()) push_port(parse_port_from_url(env_ep));
    const std::string env_port = env_get(env, "WARPGRID_PORT");
    if (!env_port.empty()) push_port(parse_port_from_str(env_port));

    // 2. Running warpgrid processes via /proc/<pid>/cmdline (--port <N>)
    for (int p : scan_running_warpgrid_ports()) {
        push_port(p);
    }

    // 3. Official launcher default (38471) + legacy defaults (18093, 8080)
    push_port(38471);
    push_port(18093);
    push_port(8080);

    for (int p : candidates) {
        if (env_probe(env, "127.0.0.1", p)) {
            info.online   = true;
            info.host     = "127.0.0.1";
            info.port     = p;
            info.endpoint = "http://127.0.0.1:" + std::to_string(p);
            // Query live loaded model ID only if a real local socket is actually listening on p
            // (so mocked unit-test probes never stall or alter deterministic fallback names).
            if (fast_tcp_probe("127.0.0.1", p, 40)) {
                info.model = probe_loopback_v1_model_id("127.0.0.1", p, 220);
            }
            if (info.model.empty()) {
                info.model = (p == 38471 || p == 18093) ? "Qwen4-35B-A3B" : "Qwen/Qwen3-8B";
            }
            return info;
        }
    }

    // Offline fallback: default to official launcher port 38471
    info.online   = false;
    info.host     = "127.0.0.1";
    info.port     = 38471;
    info.endpoint = "http://127.0.0.1:38471";
    info.model    = "local-slm";
    return info;
}

DiscoveryEnv make_default_discovery_env(const std::string& workspace) {
    DiscoveryEnv env;
    env.get_env = [](const std::string& var) -> std::string {
        if (var.empty()) return {};
        const char* v = std::getenv(var.c_str());
        return (v != nullptr && *v != '\0') ? std::string(v) : std::string{};
    };
    env.find_bin = [](const std::string& bin) -> std::string {
        return find_executable_in_path(bin);
    };
    env.path_exists = [](const std::string& path) -> bool {
        if (path.empty()) return false;
        std::error_code ec;
        return std::filesystem::exists(path, ec);
    };
    env.read_file = [](const std::string& path) -> std::string {
        return read_file_bounded(path);
    };
    env.tcp_probe = [](const std::string& host, int port) -> bool {
        return fast_tcp_probe(host, port, 120);
    };
    env.home_dir = home_directory();
    if (!workspace.empty()) {
        env.workspace_dir = workspace;
    } else {
        std::error_code ec;
        auto cwd = std::filesystem::current_path(ec);
        env.workspace_dir = ec ? std::string(".") : cwd.string();
    }
    return env;
}

std::vector<IntegrationEntry> discover_integrations(
    const DiscoveryEnv& env,
    bool collie_running,
    const std::string& collie_target) {

    std::vector<IntegrationEntry> entries;
    std::set<std::string> seen_ids;

    const std::string ws = env.workspace_dir.empty() ? "." : env.workspace_dir;
    {
        const std::string ws_mako_mcp = join_rel(ws, ".mako/mcp.json");
        if (env_exists(env, ws_mako_mcp)) {
            parse_mcp_config_json(env_read(env, ws_mako_mcp), ".mako/mcp.json", seen_ids, entries, true);
        }
        const std::string ws_mcp = join_rel(ws, ".mcp.json");
        if (env_exists(env, ws_mcp)) {
            parse_mcp_config_json(env_read(env, ws_mcp), ".mcp.json", seen_ids, entries, true);
        }
        const std::string ws_vscode = join_rel(ws, ".vscode/mcp.json");
        if (env_exists(env, ws_vscode)) {
            parse_mcp_config_json(env_read(env, ws_vscode), ".vscode/mcp.json", seen_ids, entries, false);
        }
        const std::string ws_cursor = join_rel(ws, ".cursor/mcp.json");
        if (env_exists(env, ws_cursor)) {
            parse_mcp_config_json(env_read(env, ws_cursor), ".cursor/mcp.json", seen_ids, entries, false);
        }
    }
    if (!env.home_dir.empty()) {
        const std::pair<const char*, const char*> json_sources[] = {
            {".mako/mcp.json",                                "~/.mako/mcp.json"},
            {".claude.json",                                  "~/.claude.json"},
            {".claude/mcp.json",                              "~/.claude/mcp.json"},
            {".claude/settings.json",                         "~/.claude/settings.json"},
            {".config/Claude/claude_desktop_config.json",     "~/.config/Claude"},
            {".gemini/config/mcp_config.json",                "~/.gemini/config/mcp_config.json"},
            {".gemini/antigravity/mcp_config.json",           "~/.gemini/antigravity/mcp_config.json"},
            {".gemini/antigravity-cli/mcp_config.json",       "~/.gemini/antigravity-cli/mcp_config.json"},
            {".gemini/settings.json",                         "~/.gemini/settings.json"},
            {".pi/agent/mcp.json",                            "~/.pi/agent/mcp.json"},
            {".pi/agent/settings.json",                       "~/.pi/agent/settings.json"},
            {".cursor/mcp.json",                              "~/.cursor/mcp.json"},
            {".vscode/mcp.json",                              "~/.vscode/mcp.json"},
            {".codeium/windsurf/mcp_config.json",             "~/.codeium/windsurf"},
            {".config/opencode/opencode.json",                "~/.config/opencode/opencode.json"},
            {".config/cline/mcp_settings.json",               "~/.config/cline/mcp_settings.json"},
        };
        for (const auto& [rel, lbl] : json_sources) {
            const std::string p = join_rel(env.home_dir, rel);
            if (env_exists(env, p)) {
                parse_mcp_config_json(env_read(env, p), lbl, seen_ids, entries);
            }
        }
        const std::string codex_toml = join_rel(env.home_dir, ".codex/config.toml");
        if (env_exists(env, codex_toml)) {
            parse_codex_mcp_toml(env_read(env, codex_toml), "~/.codex/config.toml", seen_ids, entries);
        }

        // Auto-discover MCP connectors from installed Claude Code plugins (~/.claude/plugins/installed_plugins.json)
        const std::string installed_plugs = join_rel(env.home_dir, ".claude/plugins/installed_plugins.json");
        if (env_exists(env, installed_plugs)) {
            const std::string raw = read_file_bounded(installed_plugs, 8u * 1024u * 1024u);
            Json pdoc;
            if (!raw.empty() && Json::try_parse(raw, pdoc) && pdoc.is_object()) {
                const Json* pobj = (pdoc.has("plugins") && pdoc.get("plugins").is_object())
                                       ? &pdoc.get("plugins")
                                       : &pdoc;
                std::set<std::string> seen_paths;
                for (const auto& [pname, val] : pobj->as_obj()) {
                    std::string ipath;
                    if (val.is_array() && !val.as_arr().empty() && val.as_arr()[0].is_object()) {
                        ipath = val.as_arr()[0].get("installPath").as_str();
                    } else if (val.is_object()) {
                        ipath = val.get("installPath").as_str();
                    }
                    if (ipath.empty() || !seen_paths.insert(ipath).second) continue;
                    const std::string pmcp = join_rel(ipath, ".mcp.json");
                    if (env_exists(env, pmcp)) {
                        std::string short_p = pname;
                        size_t at = short_p.find('@');
                        if (at != std::string::npos) short_p = short_p.substr(0, at);
                        parse_mcp_config_json(env_read(env, pmcp), "plugin:" + short_p, seen_ids, entries, true);
                    }
                }
            }
        }

        // Auto-discover synced Claude connectors (~/.claude/plugins/synced/<org>/<plugin>/.mcp.json)
        {
            const std::filesystem::path synced_root =
                std::filesystem::path(env.home_dir) / ".claude" / "plugins" / "synced";
            std::error_code ec;
            if (std::filesystem::is_directory(synced_root, ec) && !ec) {
                for (const auto& org_ent : std::filesystem::directory_iterator(synced_root, ec)) {
                    if (ec) break;
                    if (!org_ent.is_directory(ec) || ec) continue;
                    std::error_code ec2;
                    for (const auto& plg_ent : std::filesystem::directory_iterator(org_ent.path(), ec2)) {
                        if (ec2) break;
                        if (!plg_ent.is_directory(ec2) || ec2) continue;
                        const std::filesystem::path pmcp = plg_ent.path() / ".mcp.json";
                        std::error_code ec3;
                        if (std::filesystem::is_regular_file(pmcp, ec3) && !ec3) {
                            parse_mcp_config_json(env_read(env, pmcp.string()),
                                                  "connector:" + plg_ent.path().filename().string(),
                                                  seen_ids, entries, true);
                        }
                    }
                }
            }
        }
    }

    {
        IntegrationEntry e;
        e.id     = "collie";
        e.name   = "Collie Remote";
        e.kind   = "remote";
        e.source = "live";
        std::string target = collie_target;
        if (target.empty()) {
            target = env.home_dir.empty()
                         ? default_collie_socket_path()
                         : join_rel(env.home_dir, ".local/state/warp-harness/collie.sock");
        }
        if (target.find("://") != std::string::npos) {
            target = sanitize_url(target);
        }
        e.command_or_target = target;
        e.enabled           = true;
        e.connected         = collie_running;
        if (collie_running) {
            e.status_text = "ativa";
        } else if (env_exists(env, target)) {
            e.status_text = "pronta";
        } else {
            e.status_text = "offline";
        }
        entries.push_back(std::move(e));
    }

    {
        const LiveWarpGridInfo wg = discover_live_warpgrid(env);
        IntegrationEntry e;
        e.id                = "warpgrid";
        e.name              = "WarpGrid Local";
        e.kind              = "engine";
        e.source            = "live";
        e.command_or_target = wg.endpoint;
        e.enabled           = true;
        e.connected         = wg.online;
        e.status_text       = wg.online ? "ativa" : "offline";
        entries.push_back(std::move(e));
    }

    if (env_probe(env, "127.0.0.1", 11434)) {
        IntegrationEntry e;
        e.id                = "ollama";
        e.name              = "Ollama Local";
        e.kind              = "engine";
        e.source            = "live";
        e.command_or_target = "http://127.0.0.1:11434";
        e.enabled           = true;
        e.connected         = true;
        e.status_text       = "ativa";
        entries.push_back(std::move(e));
    }

    {
        const std::string git_dir  = join_rel(ws, ".git");
        const std::string git_head = join_rel(git_dir, "HEAD");
        const bool has_repo = env_exists(env, git_dir) || env_exists(env, git_head);
        const bool has_bin  = !env_find(env, "git").empty();

        std::string branch;
        if (env_exists(env, git_head)) {
            branch = parse_git_head_branch(env_read(env, git_head));
        }

        IntegrationEntry e;
        e.id                = "git";
        e.name              = "Git";
        e.kind              = "vcs";
        e.source            = "workspace";
        e.command_or_target = !branch.empty() ? ("branch:" + branch) : (has_repo ? ".git" : (has_bin ? "git" : ""));
        e.enabled           = has_repo || has_bin;
        e.connected         = has_repo;
        e.status_text       = has_repo ? "ativa" : (has_bin ? "pronta" : "offline");
        entries.push_back(std::move(e));
    }

    return entries;
}

DiscoveryResult run_auto_discovery(const DiscoveryEnv& env) {
    DiscoveryResult res;

    const std::string home = env.home_dir;
    auto home_has = [&](const std::string& rel) -> bool {
        return !home.empty() && env_exists(env, join_rel(home, rel));
    };

    // Decision 5B (MAKO Nativo Puro): Never discover hidden CLI masquerading wrappers
    // (claude -p, agy -p, codex exec). Discover native direct APIs, official Vertex AI ADC,
    // and local inference engines only.
    const bool has_anthropic    = !env_get(env, "ANTHROPIC_API_KEY").empty();
    const bool has_openai       = !env_get(env, "OPENAI_API_KEY").empty();
    const bool has_openrouter   = !env_get(env, "OPENROUTER_API_KEY").empty();
    const bool has_deepinfra    = !env_get(env, "DEEPINFRA_API_KEY").empty();
    const bool has_gemini_key   = !env_get(env, "GEMINI_API_KEY").empty();
    const bool has_google_key   = !env_get(env, "GOOGLE_API_KEY").empty();

    std::string vertex_project  = env_get(env, "GOOGLE_CLOUD_PROJECT");
    if (vertex_project.empty()) vertex_project = env_get(env, "VERTEX_PROJECT");
    if (vertex_project.empty()) vertex_project = env_get(env, "GCLOUD_PROJECT");
    std::string vertex_location = env_get(env, "GOOGLE_CLOUD_LOCATION");
    if (vertex_location.empty()) vertex_location = env_get(env, "VERTEX_LOCATION");
    if (vertex_location.empty()) vertex_location = kDefaultVertexAILocation;
    const std::string gac_path  = env_get(env, "GOOGLE_APPLICATION_CREDENTIALS");
    const bool has_vertex_adc   =
        (!gac_path.empty() && env_exists(env, gac_path)) ||
        home_has(".config/gcloud/application_default_credentials.json");

    const LiveWarpGridInfo wg_info = discover_live_warpgrid(env);
    const bool warpgrid_live       = wg_info.online;
    const std::string wg_addr      = wg_info.host + ":" + std::to_string(wg_info.port);
    const bool ollama_live         = env_probe(env, "127.0.0.1", 11434);

    // ---- 1. Anthropic Native API (Claude, direct /v1/messages + cache_control) ----
    {
        AccountProfile p;
        p.id             = "nuvem-anthropic";
        p.label          = "Anthropic API (Claude)";
        p.category       = "Nuvem";
        p.kind           = ProfileKind::OpenAICompat;
        p.model          = kDefaultAnthropicModel;
        p.endpoint       = kDefaultAnthropicEndpoint;
        p.api_key_env    = "ANTHROPIC_API_KEY";
        p.env_overrides["MAKO_NATIVE_PROVIDER"] = "anthropic";
        p.detected_ready = has_anthropic;
        p.status_hint    = has_anthropic ? "ANTHROPIC_API_KEY detectada (API nativa)"
                                         : "Defina ANTHROPIC_API_KEY";
        apply_catalog_budget_to_profile(p);
        res.profiles.push_back(std::move(p));
    }

    // ---- 2. OpenAI Native Responses API (prompt_cache_key + store: false) ----
    {
        AccountProfile p;
        p.id             = "nuvem-openai";
        p.label          = "OpenAI API (Responses)";
        p.category       = "Nuvem";
        p.kind           = ProfileKind::OpenAICompat;
        p.model          = kDefaultOpenAIModel;
        p.endpoint       = kDefaultOpenAIResponsesEndpoint;
        p.api_key_env    = "OPENAI_API_KEY";
        p.env_overrides["MAKO_NATIVE_PROVIDER"] = "openai-responses";
        p.detected_ready = has_openai;
        p.status_hint    = has_openai ? "OPENAI_API_KEY detectada (Responses API nativa)"
                                      : "Defina OPENAI_API_KEY";
        apply_catalog_budget_to_profile(p);
        res.profiles.push_back(std::move(p));
    }

    // ---- 3. Google Vertex AI (Official ADC/SSO Bearer) ----
    {
        AccountProfile p;
        p.id          = "nuvem-vertex";
        p.label       = "Google Vertex AI (ADC)";
        p.category    = "Nuvem";
        p.kind        = ProfileKind::GoogleAIStudio;
        p.model       = kDefaultVertexGeminiModel;
        p.env_overrides["MAKO_NATIVE_PROVIDER"] = "vertex-gemini";
        if (!vertex_project.empty()) {
            p.env_overrides["GOOGLE_CLOUD_PROJECT"]  = vertex_project;
            p.env_overrides["GOOGLE_CLOUD_LOCATION"] = vertex_location;
        }
        if (has_vertex_adc && !vertex_project.empty()) {
            p.detected_ready = true;
            p.status_hint    = "Google Vertex AI ADC detectado";
        } else if (has_vertex_adc) {
            p.detected_ready = false;
            p.status_hint    = "ADC detectado — defina GOOGLE_CLOUD_PROJECT";
        } else {
            p.detected_ready = false;
            p.status_hint    = "Configure GOOGLE_CLOUD_PROJECT + gcloud auth application-default login";
        }
        apply_catalog_budget_to_profile(p);
        res.profiles.push_back(std::move(p));
    }

    // ---- 4. Google AI Studio (Nuvem) ----
    {
        AccountProfile p;
        p.id          = "nuvem-aistudio";
        p.label       = "Google AI Studio";
        p.category    = "Nuvem";
        p.kind        = ProfileKind::GoogleAIStudio;
        p.model       = "gemini-3.5-flash-lite";
        p.endpoint    = kDefaultAIStudioEndpoint;
        if (has_gemini_key) {
            p.api_key_env    = "GEMINI_API_KEY";
            p.detected_ready = true;
            p.status_hint    = "GEMINI_API_KEY detectada";
        } else if (has_google_key) {
            p.api_key_env    = "GOOGLE_API_KEY";
            p.detected_ready = true;
            p.status_hint    = "GOOGLE_API_KEY detectada";
        } else {
            p.api_key_env    = "GEMINI_API_KEY";
            p.detected_ready = false;
            p.status_hint    = "Defina GEMINI_API_KEY";
        }
        apply_catalog_budget_to_profile(p);
        res.profiles.push_back(std::move(p));
    }

    // ---- 8. OpenRouter (Nuvem) ----
    {
        AccountProfile p;
        p.id             = "nuvem-openrouter";
        p.label          = "OpenRouter";
        p.category       = "Nuvem";
        p.kind           = ProfileKind::OpenRouter;
        p.model          = "deepseek/deepseek-v3.2";
        p.endpoint       = kDefaultOpenRouterEndpoint;
        p.api_key_env    = "OPENROUTER_API_KEY";
        p.detected_ready = has_openrouter;
        p.status_hint    = has_openrouter ? "OPENROUTER_API_KEY detectada"
                                          : "Defina OPENROUTER_API_KEY";
        apply_catalog_budget_to_profile(p);
        res.profiles.push_back(std::move(p));
    }

    // ---- 9. DeepInfra (Nuvem) ----
    {
        AccountProfile p;
        p.id             = "nuvem-deepinfra";
        p.label          = "DeepInfra";
        p.category       = "Nuvem";
        p.kind           = ProfileKind::DeepInfra;
        p.model          = "deepseek-ai/DeepSeek-V3.2";
        p.endpoint       = kDefaultDeepInfraEndpoint;
        p.api_key_env    = "DEEPINFRA_API_KEY";
        p.detected_ready = has_deepinfra;
        p.status_hint    = has_deepinfra ? "DEEPINFRA_API_KEY detectada"
                                         : "Defina DEEPINFRA_API_KEY";
        apply_catalog_budget_to_profile(p);
        res.profiles.push_back(std::move(p));
    }

    // ---- 10. WarpGrid Local ----
    {
        AccountProfile p;
        p.id             = "local-warpgrid";
        p.label          = "WarpGrid Local";
        p.category       = "Local";
        p.kind           = ProfileKind::WarpGrid;
        p.model          = wg_info.model;
        p.endpoint       = wg_info.endpoint;
        p.detected_ready = warpgrid_live;
        p.status_hint    = warpgrid_live ? ("Ativo :" + std::to_string(wg_info.port))
                                         : ("Offline :" + std::to_string(wg_info.port));
        apply_catalog_budget_to_profile(p);
        res.profiles.push_back(std::move(p));
    }

    // ---- 11. Ollama Local ----
    {
        AccountProfile p;
        p.id             = "local-ollama";
        p.label          = "Ollama Local";
        p.category       = "Local";
        p.kind           = ProfileKind::OpenAICompat;
        p.model          = "qwen3:8b";
        p.endpoint       = kDefaultOllamaEndpoint;
        p.detected_ready = ollama_live;
        p.status_hint    = ollama_live ? "Ativo :11434"
                                       : "Offline :11434";
        apply_catalog_budget_to_profile(p);
        res.profiles.push_back(std::move(p));
    }

    // ---- 12. Merge user-saved connections (~/.config/mako/connections.toml, 0600) ----
    {
        std::string conn_path = env_get(env, "MAKO_CONNECTIONS_FILE");
        if (conn_path.empty()) conn_path = env_get(env, "CG_HAR_CONNECTIONS_FILE");
        if (!conn_path.empty()) {
            conn_path = expand_user_path(conn_path);
        } else if (!home.empty()) {
            conn_path = join_rel(home, ".config/mako/connections.toml");
            if (!env_exists(env, conn_path)) {
                std::string legacy = join_rel(home, ".config/cg-har/connections.toml");
                if (env_exists(env, legacy)) conn_path = legacy;
            }
        } else {
            conn_path = user_connections_path();
        }

        if (!conn_path.empty() && env_exists(env, conn_path)) {
            const auto saved_profiles = load_user_connection_profiles(conn_path);

            auto probe_local_endpoint = [&](const std::string& ep) -> bool {
                if (ep.empty()) return false;
                std::string s = ep;
                bool is_https = false;
                const size_t scheme_pos = s.find("://");
                if (scheme_pos != std::string::npos) {
                    is_https = (to_lower_copy(s.substr(0, scheme_pos)) == "https");
                    s = s.substr(scheme_pos + 3);
                }
                const size_t slash = s.find('/');
                if (slash != std::string::npos) s.resize(slash);
                std::string host = s;
                int port = is_https ? 443 : 80;
                const size_t colon = s.rfind(':');
                if (colon != std::string::npos) {
                    host = s.substr(0, colon);
                    try {
                        port = std::stoi(s.substr(colon + 1));
                    } catch (...) {
                        return false;
                    }
                }
                if (host == "127.0.0.1" || host == "localhost") {
                    return env_probe(env, host, port);
                }
                return false;
            };

            for (const auto& sp : saved_profiles) {
                if (sp.id.empty()) continue;

                AccountProfile* existing = nullptr;
                for (auto& bp : res.profiles) {
                    if (bp.id == sp.id) {
                        existing = &bp;
                        break;
                    }
                }

                if (existing != nullptr) {
                    if (!sp.api_key.empty())        existing->api_key        = sp.api_key;
                    if (!sp.endpoint.empty())       existing->endpoint       = sp.endpoint;
                    if (!sp.model.empty())          existing->model          = sp.model;
                    if (!sp.label.empty())          existing->label          = sp.label;
                    if (!sp.api_key_env.empty())    existing->api_key_env    = sp.api_key_env;
                    if (sp.ctx_hard_limit > 0)      existing->ctx_hard_limit = sp.ctx_hard_limit;
                    if (sp.ctx_effective_limit > 0) existing->ctx_effective_limit = sp.ctx_effective_limit;
                    for (const auto& [ek, ev] : sp.env_overrides) {
                        existing->env_overrides[ek] = ev;
                    }

                    if (!existing->api_key.empty()) {
                        existing->detected_ready = true;
                        existing->status_hint    = "API Key salva (0600)";
                    } else if (!existing->endpoint.empty() && probe_local_endpoint(existing->endpoint)) {
                        existing->detected_ready = true;
                        existing->status_hint    = "Servidor conectado";
                    } else if (!sp.endpoint.empty() &&
                               (existing->kind == ProfileKind::OpenAICompat ||
                                existing->kind == ProfileKind::WarpGrid)) {
                        const bool is_loopback =
                            (sp.endpoint.find("127.0.0.1") != std::string::npos ||
                             sp.endpoint.find("localhost") != std::string::npos);
                        if (!is_loopback) {
                            existing->detected_ready = true;
                            existing->status_hint    = "Servidor conectado";
                        }
                    }
                    apply_catalog_budget_to_profile(*existing);
                } else {
                    AccountProfile p = sp;
                    if (p.label.empty()) p.label = p.id;
                    if (is_legacy_cli_profile_kind(p.kind)) {
                        p.detected_ready = false;
                        p.status_hint    = "Removido (MAKO Nativo Puro): migre para API nativa / Vertex ADC / Bedrock / WarpGrid";
                        apply_catalog_budget_to_profile(p);
                        res.profiles.push_back(std::move(p));
                        continue;
                    }
                    if (p.category.empty() || p.category == "Default") {
                        if (p.kind == ProfileKind::OpenRouter ||
                            p.kind == ProfileKind::DeepInfra ||
                            p.kind == ProfileKind::GoogleAIStudio) {
                            p.category = "Nuvem";
                        } else {
                            p.category = "Local";
                        }
                    }
                    if (!p.endpoint.empty() && !is_valid_http_endpoint_syntax(p.endpoint)) {
                        continue; // Ignore malformed/corrupt saved endpoint URLs
                    }
                    p.detected_ready = true;
                    if (!p.endpoint.empty()) {
                        p.status_hint = "Servidor customizado (" + sanitize_url(p.endpoint) + ")";
                    } else if (!p.api_key.empty()) {
                        p.status_hint = "API Key salva (0600)";
                    } else {
                        p.status_hint = "Servidor customizado";
                    }
                    apply_catalog_budget_to_profile(p);
                    res.profiles.push_back(std::move(p));
                }
            }
        }
    }

    std::vector<const AccountProfile*> ready_list;
    for (const auto& p : res.profiles) {
        if (p.detected_ready) {
            ready_list.push_back(&p);
        }
    }
    res.ready_count = static_cast<uint32_t>(ready_list.size());

    if (res.ready_count == 1) {
        res.single_account_auto_default = true;
        res.recommended_default_id      = ready_list.front()->id;
        res.summary = "1 conta pronta detectada (" + ready_list.front()->label +
                      ") — definida automaticamente como Default para todos os Spaces e Panes.";
    } else if (res.ready_count > 1) {
        res.single_account_auto_default = false;
        static const char* kPriority[] = {
            "nuvem-anthropic", "nuvem-vertex", "nuvem-openai",
            "nuvem-openrouter", "nuvem-deepinfra", "nuvem-aistudio",
            "local-warpgrid", "local-ollama"
        };
        const AccountProfile* chosen = ready_list.front();
        for (const char* pid : kPriority) {
            for (const auto* rp : ready_list) {
                if (rp->id == pid) {
                    chosen = rp;
                    break;
                }
            }
            if (chosen->id == pid) break;
        }
        res.recommended_default_id = chosen->id;
        res.summary = std::to_string(res.ready_count) + " contas prontas detectadas. " +
                      "Default recomendado: " + chosen->label + " (" + chosen->id + ").";
    } else {
        res.single_account_auto_default = false;
        res.recommended_default_id      = "local-warpgrid";
        res.summary = "Nenhuma conta pronta detectada. Configure uma chave de API nativa "
                      "(ANTHROPIC_API_KEY, OPENAI_API_KEY, GEMINI_API_KEY, OPENROUTER_API_KEY, DEEPINFRA_API_KEY), "
                      "Google Vertex AI ADC ou um servidor local (WarpGrid/Ollama).";
    }

    res.integrations = discover_integrations(env, false, "");
    return res;
}

} // namespace wh
