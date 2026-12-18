// MAKO Harness v4 — Wave 7: Zero-Dependency Terminal TUI Dashboard (`mako dashboard`).
// Pure C++20 + POSIX termios/poll/AF_UNIX sockets + WarpGridTelemetryClient (SPEC-15A).

#include "dashboard_tui.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>
#else
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <conio.h>
#include <io.h>
#include <thread>
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#endif

namespace wh::cli {

namespace {

volatile sig_atomic_t g_dash_stop = 0;

void dash_signal_handler(int) {
    g_dash_stop = 1;
}

std::string runtime_base_dir() {
#ifdef _WIN32
    const char* tmp = std::getenv("LOCALAPPDATA");
    if (tmp && tmp[0] != '\0') return std::string(tmp);
    return ".";
#else
    const char* xdg = std::getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0] != '\0') {
        std::string s(xdg);
        while (s.size() > 1 && s.back() == '/') s.pop_back();
        return s;
    }
    return "/run/user/" + std::to_string(static_cast<unsigned long>(::geteuid()));
#endif
}

int extract_port_from_url(const std::string& raw_url, int fallback_port = 38471) {
    std::string u = raw_url;
    const size_t scheme = u.find("://");
    if (scheme != std::string::npos) {
        u = u.substr(scheme + 3);
    }
    const size_t slash = u.find('/');
    if (slash != std::string::npos) {
        u.resize(slash);
    }
    if (u.empty()) return fallback_port;

    size_t colon = std::string::npos;
    if (u.front() == '[') {
        const size_t close_br = u.find(']');
        if (close_br != std::string::npos && close_br + 1 < u.size() && u[close_br + 1] == ':') {
            colon = close_br + 1;
        }
    } else {
        colon = u.rfind(':');
    }
    if (colon == std::string::npos || colon + 1 >= u.size()) {
        return fallback_port;
    }
    const int p = std::atoi(u.substr(colon + 1).c_str());
    return (p > 0 && p <= 65535) ? p : fallback_port;
}

std::string local_hostname() {
#ifdef _WIN32
    const char* comp = std::getenv("COMPUTERNAME");
    if (comp && comp[0] != '\0') return std::string(comp);
    return "server";
#else
    char buf[128]{};
    if (::gethostname(buf, sizeof(buf) - 1) == 0 && buf[0] != '\0') {
        buf[sizeof(buf) - 1] = '\0';
        return std::string(buf);
    }
    return "server";
#endif
}

uint64_t estimate_vram_ceiling_mib(uint64_t used_mib) {
    static constexpr uint64_t kTiers[] = {
        6144, 8192, 12288, 16384, 24576, 32768, 49152, 65536, 81920, 98304, 131072
    };
    if (used_mib == 0) return 8192;
    for (uint64_t t : kTiers) {
        if (used_mib <= t) return t;
    }
    return used_mib;
}

std::string repeat_str(const char* s, size_t n) {
    std::string out;
    out.reserve(std::strlen(s) * n);
    for (size_t i = 0; i < n; ++i) out += s;
    return out;
}

std::string format_double(double v, int prec = 1) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    return oss.str();
}

std::string format_commas(uint64_t n) {
    const std::string raw = std::to_string(n);
    std::string out;
    out.reserve(raw.size() + raw.size() / 3);
    const size_t len = raw.size();
    for (size_t i = 0; i < len; ++i) {
        if (i > 0 && ((len - i) % 3) == 0) out.push_back(',');
        out.push_back(raw[i]);
    }
    return out;
}

std::string format_uptime(double seconds) {
    if (seconds < 1.0) return "";
    const uint64_t total = static_cast<uint64_t>(seconds);
    const uint64_t h = total / 3600;
    const uint64_t m = (total % 3600) / 60;
    const uint64_t s = total % 60;
    std::ostringstream oss;
    if (h > 0) {
        oss << h << "h " << std::setw(2) << std::setfill('0') << m << "m";
    } else if (m > 0) {
        oss << m << "m " << std::setw(2) << std::setfill('0') << s << "s";
    } else {
        oss << s << "s";
    }
    return oss.str();
}

std::string format_ms_compact(double ms) {
    if (ms <= 0.0) return "0.0 ms";
    if (ms >= 1000.0) return format_double(ms / 1000.0, 1) + " s";
    return format_double(ms, 0) + " ms";
}

std::string make_bar(double fraction, int bar_width, bool plain, const char* fill_ansi) {
    const double clamped = std::clamp(fraction, 0.0, 1.0);
    const int width = std::max(8, bar_width);
    const int filled = static_cast<int>(std::llround(clamped * static_cast<double>(width)));
    const int empty = std::max(0, width - filled);

    std::string out;
    out += "[";
    if (!plain && fill_ansi && fill_ansi[0] != '\0') out += fill_ansi;
    out += repeat_str("█", static_cast<size_t>(std::max(0, filled)));
    if (!plain) out += "\033[0m\033[2m";
    out += repeat_str("░", static_cast<size_t>(empty));
    if (!plain) out += "\033[0m";
    out += "]";
    return out;
}

std::string format_advisor_summary(const wh::AdvisorActions& adv) {
    if (!adv.online) {
        return adv.reason.empty() ? "OFFLINE (noop)" : adv.reason;
    }
    if (adv.is_noop()) {
        return adv.reason.empty() ? "OK (noop)" : ("OK (" + adv.reason + ")");
    }
    std::string flags;
    auto add_flag = [&](const std::string& f) {
        if (!flags.empty()) flags += " | ";
        flags += f;
    };
    if (adv.trigger_microcompact_n0) {
        add_flag("MICROCOMPACT_N0");
    }
    if (adv.throttle_local_concurrency) {
        add_flag("THROTTLE(max=" + std::to_string(adv.max_concurrent_local) + ")");
    }
    if (adv.immediate_l4_loop_pause) {
        add_flag("L4_LOOP_PAUSE(+" + std::to_string(adv.loop_stop_delta) + ")");
    }
    if (!adv.reason.empty()) {
        flags += " — " + adv.reason;
    }
    return flags;
}

struct TerminalGuard {
    bool           has_tty       = false;
    bool           alt_screen    = false;
#ifndef _WIN32
    struct termios orig_termios{};
#else
    DWORD          orig_out_mode = 0;
    UINT           orig_out_cp   = 0;
#endif

    explicit TerminalGuard(bool plain) {
#ifdef _WIN32
        HANDLE hOut = ::GetStdHandle(STD_OUTPUT_HANDLE);
        if (hOut != INVALID_HANDLE_VALUE && ::GetConsoleMode(hOut, &orig_out_mode)) {
            has_tty = true;
            orig_out_cp = ::GetConsoleOutputCP();
            ::SetConsoleOutputCP(CP_UTF8);
            ::SetConsoleMode(hOut, orig_out_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
            if (!plain) {
                alt_screen = true;
                std::fputs("\033[?1049h\033[?25l", stdout);
                std::fflush(stdout);
            }
        }
#else
        if (::isatty(STDIN_FILENO)) {
            if (::tcgetattr(STDIN_FILENO, &orig_termios) == 0) {
                has_tty = true;
                struct termios raw = orig_termios;
                raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO);
                raw.c_cc[VMIN]  = 0;
                raw.c_cc[VTIME] = 0;
                ::tcsetattr(STDIN_FILENO, TCSANOW, &raw);
            }
        }
        if (!plain && ::isatty(STDOUT_FILENO)) {
            alt_screen = true;
            std::fputs("\033[?1049h\033[?25l", stdout);
            std::fflush(stdout);
        }
#endif
    }

    ~TerminalGuard() {
        if (alt_screen) {
            std::fputs("\033[?25h\033[?1049l", stdout);
            std::fflush(stdout);
        }
#ifdef _WIN32
        if (has_tty) {
            HANDLE hOut = ::GetStdHandle(STD_OUTPUT_HANDLE);
            if (hOut != INVALID_HANDLE_VALUE) ::SetConsoleMode(hOut, orig_out_mode);
            if (orig_out_cp != 0) ::SetConsoleOutputCP(orig_out_cp);
        }
#else
        if (has_tty) {
            ::tcsetattr(STDIN_FILENO, TCSANOW, &orig_termios);
        }
#endif
    }
};

} // namespace

std::string default_daemon_socket_path() {
    return runtime_base_dir() + "/mako/daemon.sock";
}

std::string default_collie_socket_path() {
    if (const char* env_sock = std::getenv("COLLIE_DURABLE_SOCKET"); env_sock && env_sock[0] != '\0') {
        return std::string(env_sock);
    }
    return runtime_base_dir() + "/mako/collie.sock";
}

bool probe_unix_socket_online(const std::string& path, int timeout_ms) {
#ifdef _WIN32
    (void)path;
    (void)timeout_ms;
    return false;
#else
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) {
        return false;
    }
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0 || !S_ISSOCK(st.st_mode)) {
        return false;
    }

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

    const int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    if (rc == 0) {
        ::close(fd);
        return true;
    }
    if (errno == EINPROGRESS || errno == EAGAIN) {
        struct pollfd pfd{};
        pfd.fd     = fd;
        pfd.events = POLLOUT;
        const int prc = ::poll(&pfd, 1, std::max(10, timeout_ms));
        if (prc > 0) {
            int so_err = 0;
            socklen_t len = sizeof(so_err);
            const bool ok = (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0);
            ::close(fd);
            return ok;
        }
    }
    ::close(fd);
    return false;
#endif
}

bool is_headless_env() {
#ifdef _WIN32
    return false;
#else
    const char* disp = std::getenv("DISPLAY");
    const char* wayl = std::getenv("WAYLAND_DISPLAY");
    const bool has_x11     = (disp != nullptr && disp[0] != '\0');
    const bool has_wayland = (wayl != nullptr && wayl[0] != '\0');
    return !has_x11 && !has_wayland;
#endif
}

std::string dashboard_web_url(const std::string& endpoint) {
    std::string base = endpoint.empty() ? "http://127.0.0.1:38471" : endpoint;
    while (!base.empty() && base.back() == '/') {
        base.pop_back();
    }
    return base + "/dashboard";
}

std::string ssh_tunnel_hint(const std::string& endpoint) {
    const int port = extract_port_from_url(endpoint, 38471);
    return "ssh -L " + std::to_string(port) + ":127.0.0.1:" + std::to_string(port) +
           " " + local_hostname();
}

std::string render_sparkline(const std::vector<double>& tps_history, size_t max_samples) {
    static constexpr const char* kBlocks[8] = {"▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
    if (tps_history.empty() || max_samples == 0) {
        return "▁";
    }
    const size_t start = (tps_history.size() > max_samples)
                             ? (tps_history.size() - max_samples)
                             : 0;
    double max_val = 0.0;
    for (size_t i = start; i < tps_history.size(); ++i) {
        if (tps_history[i] > max_val) max_val = tps_history[i];
    }

    std::string out;
    out.reserve((tps_history.size() - start) * 4);
    for (size_t i = start; i < tps_history.size(); ++i) {
        const double v = std::max(0.0, tps_history[i]);
        int idx = 0;
        if (max_val > 1e-6) {
            const double norm = std::clamp(v / max_val, 0.0, 1.0);
            idx = static_cast<int>(std::llround(norm * 7.0));
            idx = std::clamp(idx, 0, 7);
        }
        out += kBlocks[idx];
    }
    return out;
}

std::string render_dashboard_frame(const wh::WarpGridSnapshot& snap,
                                   const wh::AdvisorActions& adv,
                                   const std::vector<double>& tps_history,
                                   const DashboardOptions& opts,
                                   bool daemon_online,
                                   bool collie_online,
                                   bool is_headless) {
    const bool plain = opts.plain;
    const int width = std::clamp(opts.width, 60, 140);
    const size_t rule_len = static_cast<size_t>(width);

    const char* c_reset  = plain ? "" : "\033[0m";
    const char* c_bold   = plain ? "" : "\033[1m";
    const char* c_dim    = plain ? "" : "\033[2m";
    const char* c_cyan   = plain ? "" : "\033[1;36m";
    const char* c_green  = plain ? "" : "\033[1;32m";
    const char* c_red    = plain ? "" : "\033[1;31m";
    const char* c_yellow = plain ? "" : "\033[1;33m";
    const char* c_blue   = plain ? "" : "\033[36m";

    const std::string hline = repeat_str("─", rule_len);
    const std::string status_str = snap.online ? "ONLINE" : "OFFLINE";
    const char* status_col = snap.online ? c_green : c_red;
    const std::string dtype_str = snap.tc_dtype.empty() ? "N/A" : snap.tc_dtype;
    const std::string web_url = dashboard_web_url(opts.endpoint);

    std::ostringstream out;

    // 1. Title bar
    out << c_cyan << "═" << repeat_str("═", rule_len > 2 ? rule_len - 2 : 1) << "═" << c_reset << "\n";
    out << c_bold << c_cyan << " WARPGRID + MAKO DASHBOARD" << c_reset
        << "   [" << status_col << status_str << c_reset << "]";
    if (!snap.model_name.empty()) {
        out << "   " << c_bold << snap.model_name << c_reset;
    }
    out << "   dtype: " << c_bold << dtype_str << c_reset;
    const std::string up_str = format_uptime(snap.uptime_s);
    if (!up_str.empty()) {
        out << c_dim << "  up " << up_str << c_reset;
    }
    out << "\n";
    out << c_dim << hline << c_reset << "\n";

    // 2. Web URL & optional headless SSH port-forward hint
    out << " Web UI : " << c_blue << web_url << c_reset << "\n";
    if (is_headless) {
        out << " SSH    : " << c_yellow << ssh_tunnel_hint(opts.endpoint) << c_reset
            << c_dim << "  (headless)" << c_reset << "\n";
    }
    out << c_dim << hline << c_reset << "\n";

    // 3. Throughput (Decode + Prefill) & Token Counters + Unicode sparkline (up to 48 samples)
    const size_t spark_cap = static_cast<size_t>(std::clamp(width - 28, 16, 48));
    const std::string spark = render_sparkline(tps_history, spark_cap);
    double peak_tps = static_cast<double>(snap.decode_tps);
    for (double v : tps_history) {
        if (v > peak_tps) peak_tps = v;
    }
    out << " Decode : " << c_bold << c_cyan << format_double(snap.decode_tps, 1) << " tok/s" << c_reset
        << c_dim << " (peak " << format_double(peak_tps, 1);
    if (snap.avg_decode_tps > 0.05f && std::fabs(snap.avg_decode_tps - snap.decode_tps) > 0.05f) {
        out << " | avg " << format_double(snap.avg_decode_tps, 1);
    }
    out << ")" << c_reset;
    if (snap.prefill_tps > 0.05f) {
        out << "   |   Prefill: " << c_bold << c_green << format_double(snap.prefill_tps, 1)
            << " tok/s" << c_reset;
    }
    out << "\n";

    const double prefix_pct = std::clamp(static_cast<double>(snap.prefix_cache_hit_rate) * 100.0, 0.0, 100.0);
    out << " Tokens : Prefill " << c_bold << format_commas(snap.prompt_tokens_total) << c_reset
        << "  |  Decode " << c_bold << format_commas(snap.generated_tokens_total) << c_reset
        << "  |  Cache " << c_bold << format_commas(snap.cached_tokens_total) << c_reset
        << c_dim << " (" << format_double(prefix_pct, 1) << "%)" << c_reset
        << "  |  Total " << c_bold << format_commas(snap.total_tokens()) << c_reset << "\n";

    if (snap.last_prompt_tokens > 0 || snap.last_completion_tokens > 0 || snap.slot_active) {
        out << " Ult Req: Prompt " << c_bold << format_commas(snap.last_prompt_tokens) << c_reset;
        if (snap.last_cached_tokens > 0) {
            out << c_dim << " (cache " << format_commas(snap.last_cached_tokens) << ")" << c_reset;
        }
        out << "  |  Decode " << c_bold << format_commas(snap.last_completion_tokens) << c_reset;
        if (snap.last_ttft_ms > 0.0f) {
            out << "  |  TTFT " << c_bold << format_ms_compact(snap.last_ttft_ms) << c_reset;
        }
        if (snap.slot_active) {
            out << "  |  " << c_yellow << "ATIVO pos " << format_commas(snap.slot_pos)
                << " gen " << format_commas(snap.slot_generated) << c_reset;
        }
        out << "\n";
    }

    out << " History: " << c_cyan << spark << c_reset
        << c_dim << " (" << std::min<size_t>(tps_history.size(), 48) << " samples)" << c_reset << "\n";
    out << c_dim << hline << c_reset << "\n";

    // 4. Progress bars: VRAM, Host RAM (when reported), and KV Cache
    const int bar_w = std::clamp(width - 42, 16, 36);

    const uint64_t vram_ceil = (snap.vram_total_mib > 0)
                                   ? snap.vram_total_mib
                                   : estimate_vram_ceiling_mib(snap.vram_used_mib);
    const double vram_frac = (snap.vram_used_mib == 0 || vram_ceil == 0)
                                 ? 0.0
                                 : static_cast<double>(snap.vram_used_mib) / static_cast<double>(vram_ceil);
    const char* vram_col = (vram_frac >= 0.90) ? c_red : (vram_frac >= 0.75 ? c_yellow : c_cyan);
    out << " VRAM   : " << make_bar(vram_frac, bar_w, plain, vram_col) << " "
        << c_bold << snap.vram_used_mib << " MiB" << c_reset;
    if (snap.has_separate_vram_used && snap.vram_total_mib > 0) {
        out << c_dim << " / " << snap.vram_total_mib << " MiB" << c_reset;
    }
    if (snap.gpu_temp_c > 0.0f) {
        out << c_dim << "  (" << format_double(snap.gpu_temp_c, 0) << "C)" << c_reset;
    }
    out << "\n";

    if (snap.host_mem_total_mib > 0) {
        const uint64_t ram_used_mib = snap.host_mem_used_mib();
        const double ram_frac = static_cast<double>(ram_used_mib) / static_cast<double>(snap.host_mem_total_mib);
        const char* ram_col = (ram_frac >= 0.90) ? c_red : (ram_frac >= 0.75 ? c_yellow : c_cyan);
        out << " RAM    : " << make_bar(ram_frac, bar_w, plain, ram_col) << " "
            << c_bold << format_double(static_cast<double>(ram_used_mib) / 1024.0, 1)
            << "/" << format_double(static_cast<double>(snap.host_mem_total_mib) / 1024.0, 1)
            << " GiB" << c_reset
            << " (" << format_double(ram_frac * 100.0, 1) << "%)\n";
    }

    const float kv_pct = snap.kv_usage_pct();
    const double kv_frac = static_cast<double>(kv_pct) / 100.0;
    const char* kv_col = (kv_pct >= 85.0f) ? c_red : (kv_pct >= 65.0f ? c_yellow : c_green);
    out << " KV     : " << make_bar(kv_frac, bar_w, plain, kv_col) << " "
        << c_bold << snap.kv_blocks_used << "/" << snap.kv_blocks_total << c_reset
        << " (" << format_double(kv_pct, 1) << "%)\n";
    out << c_dim << hline << c_reset << "\n";

    // 5. Latency (TTFT p50/p95), Prefix Cache Hit %, Requests/Slots, Advisor
    out << " TTFT   : p50 " << c_bold << format_double(snap.ttft_ms_p50, 1) << " ms" << c_reset
        << "  |  p95 " << c_bold << format_double(snap.ttft_ms_p95, 1) << " ms" << c_reset
        << "  |  Prefix Hit " << c_bold << format_double(prefix_pct, 1) << "%" << c_reset << "\n";

    out << " Reqs   : Ativos " << c_bold << snap.requests_active << "/"
        << (snap.max_slots > 0 ? snap.max_slots : 1) << c_reset
        << "  |  Total " << c_bold << format_commas(snap.requests_total) << c_reset
        << "  |  Erros " << (snap.requests_error > 0 ? c_red : c_green) << snap.requests_error << c_reset;
    if (snap.requests_pending > 0) {
        out << "  |  Fila " << c_yellow << snap.requests_pending << c_reset;
    }
    out << "\n";

    const std::string adv_summary = format_advisor_summary(adv);
    const char* adv_col = (!adv.online) ? c_dim : (adv.is_noop() ? c_green : c_yellow);
    out << " Advisor: " << adv_col << adv_summary << c_reset << "\n";
    out << c_dim << hline << c_reset << "\n";

    // 6. Subsystem row: mako-daemon & Collie
    out << " Daemon : " << (daemon_online ? c_green : c_red)
        << (daemon_online ? "ONLINE" : "OFFLINE") << c_reset
        << "   |   Collie : " << (collie_online ? c_green : c_red)
        << (collie_online ? "ONLINE" : "OFFLINE") << c_reset
        << c_dim << "  (hint: collie status)" << c_reset << "\n";

    // 7. Footer controls
    out << c_dim << hline << c_reset << "\n";
    out << c_dim << " [q/Esc] Sair  [r] Atualizar"
        << "   |   poll " << std::max(100, opts.interval_ms) << "ms" << c_reset << "\n";

    return out.str();
}

int run_dashboard_tui(const DashboardOptions& opts) {
    g_dash_stop = 0;
    auto prev_int  = std::signal(SIGINT, dash_signal_handler);
    auto prev_term = std::signal(SIGTERM, dash_signal_handler);

    const std::string daemon_sock = opts.daemon_socket.empty()
                                        ? default_daemon_socket_path()
                                        : opts.daemon_socket;
    const std::string collie_sock = opts.collie_socket.empty()
                                        ? default_collie_socket_path()
                                        : opts.collie_socket;
    const bool headless = is_headless_env();
    const int interval_ms = std::clamp(opts.interval_ms, 100, 60000);

    wh::WarpGridTelemetryClient client;
    wh::WarpGridAdvisor advisor;
    std::vector<double> tps_history;
    tps_history.reserve(64);

    auto poll_once = [&](wh::WarpGridSnapshot& snap,
                         wh::AdvisorActions& adv,
                         bool& daemon_on,
                         bool& collie_on) {
        snap = wh::WarpGridSnapshot{};
        std::string err;
        const int http_timeout = std::clamp(interval_ms, 300, 1500);
        const bool ok = client.fetch_status(opts.endpoint, snap, err, http_timeout);
        if (!ok) {
            snap.online = false;
        }
        adv = advisor.evaluate(snap);
        tps_history.push_back(snap.online ? static_cast<double>(snap.decode_tps) : 0.0);
        if (tps_history.size() > 48) {
            tps_history.erase(tps_history.begin(),
                              tps_history.begin() + static_cast<std::ptrdiff_t>(tps_history.size() - 48));
        }
        daemon_on = probe_unix_socket_online(daemon_sock, 80);
        collie_on = probe_unix_socket_online(collie_sock, 80);
    };

    if (opts.once) {
        wh::WarpGridSnapshot snap{};
        wh::AdvisorActions adv{};
        bool daemon_on = false;
        bool collie_on = false;
        poll_once(snap, adv, daemon_on, collie_on);

        const std::string frame = render_dashboard_frame(
            snap, adv, tps_history, opts, daemon_on, collie_on, headless);
        std::fwrite(frame.data(), 1, frame.size(), stdout);
        std::fflush(stdout);

        std::signal(SIGINT, prev_int);
        std::signal(SIGTERM, prev_term);
        return 0;
    }

    {
        TerminalGuard tty_guard(opts.plain);
        DashboardOptions live_opts = opts;

        while (!g_dash_stop) {
#ifdef _WIN32
            CONSOLE_SCREEN_BUFFER_INFO csbi{};
            HANDLE hOut = ::GetStdHandle(STD_OUTPUT_HANDLE);
            const bool stdout_is_tty = (hOut != INVALID_HANDLE_VALUE && ::GetConsoleScreenBufferInfo(hOut, &csbi));
            if (stdout_is_tty) {
                int cols = static_cast<int>(csbi.srWindow.Right - csbi.srWindow.Left + 1);
                int rows = static_cast<int>(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
                if (cols > 0 && rows > 0) {
                    live_opts.width  = cols;
                    live_opts.height = rows;
                }
            }
#else
            const bool stdout_is_tty = (::isatty(STDOUT_FILENO) != 0);
            if (stdout_is_tty) {
                struct winsize ws{};
                if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
                    live_opts.width  = static_cast<int>(ws.ws_col);
                    live_opts.height = static_cast<int>(ws.ws_row);
                }
            }
#endif

            wh::WarpGridSnapshot snap{};
            wh::AdvisorActions adv{};
            bool daemon_on = false;
            bool collie_on = false;
            poll_once(snap, adv, daemon_on, collie_on);

            const std::string frame = render_dashboard_frame(
                snap, adv, tps_history, live_opts, daemon_on, collie_on, headless);

            if (!live_opts.plain && stdout_is_tty) {
                std::fputs("\033[H\033[J", stdout);
            }
            std::fwrite(frame.data(), 1, frame.size(), stdout);
            std::fflush(stdout);

            // Wait up to interval_ms while listening for keys ('q', Esc, Ctrl+C, 'r')
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(interval_ms);
            bool force_refresh = false;
            bool quit = false;
            while (!g_dash_stop && !force_refresh && !quit) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) break;
                const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        deadline - now)
                                        .count();
                const int wait_slice = static_cast<int>(std::min<long long>(rem_ms, 100));

#ifdef _WIN32
                if (::_kbhit()) {
                    int ch = ::_getch();
                    if (ch == 'q' || ch == 'Q' || ch == '\x03' || ch == '\x1b') {
                        quit = true;
                        break;
                    }
                    if (ch == 'r' || ch == 'R') {
                        force_refresh = true;
                        break;
                    }
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(std::max(1, std::min(wait_slice, 30))));
                }
#else
                struct pollfd pfd{};
                pfd.fd     = STDIN_FILENO;
                pfd.events = POLLIN;
                const int prc = ::poll(&pfd, 1, std::max(1, wait_slice));
                if (prc > 0 && (pfd.revents & POLLIN)) {
                    char ch = 0;
                    const ssize_t n = ::read(STDIN_FILENO, &ch, 1);
                    if (n <= 0) {
                        quit = true;
                        break;
                    }
                    if (ch == 'q' || ch == 'Q' || ch == '\x03' || ch == '\x1b') {
                        quit = true;
                        break;
                    }
                    if (ch == 'r' || ch == 'R') {
                        force_refresh = true;
                        break;
                    }
                } else if (prc > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) {
                    quit = true;
                    break;
                }
#endif
            }
            if (quit) break;
        }
    }

    std::signal(SIGINT, prev_int);
    std::signal(SIGTERM, prev_term);
    return 0;
}

void print_dashboard_help(const char* argv0) {
    std::printf(
        "mako dashboard (alias: dash) — Zero-dependency WarpGrid + MAKO live TUI dashboard\n"
        "Usage: %s dashboard [options]\n\n"
        "Options:\n"
        "  --endpoint <url>         WarpGrid HTTP endpoint (default: http://127.0.0.1:38471)\n"
        "  --interval-ms <N>        Poll interval in milliseconds (default: 500)\n"
        "  --once                   Poll once, print frame to stdout, and exit 0\n"
        "  --plain                  Disable ANSI colors and alternate screen (plain UTF-8)\n"
        "  --width <N>              Target frame width in columns (default: 80)\n"
        "  --height <N>             Target frame height in rows (default: 24)\n"
        "  --daemon-socket <path>   Override mako-daemon AF_UNIX socket path\n"
        "  --collie-socket <path>   Override Collie durable AF_UNIX socket path\n"
        "  -h, --help               Show this help\n",
        argv0 ? argv0 : "mako");
}

int run_dashboard_subcommand(const char* argv0, const std::vector<std::string>& args) {
    DashboardOptions opts;
    auto parse_int = [](const std::string& s, int& out) -> bool {
        try {
            size_t pos = 0;
            const int v = std::stoi(s, &pos);
            if (pos != s.size()) return false;
            out = v;
            return true;
        } catch (...) {
            return false;
        }
    };

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "-h" || a == "--help") {
            print_dashboard_help(argv0);
            return 0;
        } else if (a == "--once") {
            opts.once = true;
        } else if (a == "--plain") {
            opts.plain = true;
        } else if (a == "--endpoint" && i + 1 < args.size()) {
            opts.endpoint = args[++i];
        } else if (a == "--interval-ms" && i + 1 < args.size()) {
            int v = 0;
            if (!parse_int(args[++i], v) || v < 50) {
                std::fprintf(stderr, "Invalid --interval-ms value (expected integer >= 50)\n");
                return 1;
            }
            opts.interval_ms = v;
        } else if (a == "--width" && i + 1 < args.size()) {
            int v = 0;
            if (!parse_int(args[++i], v) || v < 40) {
                std::fprintf(stderr, "Invalid --width value (expected integer >= 40)\n");
                return 1;
            }
            opts.width = v;
        } else if (a == "--height" && i + 1 < args.size()) {
            int v = 0;
            if (!parse_int(args[++i], v) || v < 10) {
                std::fprintf(stderr, "Invalid --height value (expected integer >= 10)\n");
                return 1;
            }
            opts.height = v;
        } else if (a == "--daemon-socket" && i + 1 < args.size()) {
            opts.daemon_socket = args[++i];
        } else if (a == "--collie-socket" && i + 1 < args.size()) {
            opts.collie_socket = args[++i];
        } else {
            std::fprintf(stderr, "Unknown dashboard option: %s (try: %s dashboard --help)\n",
                         a.c_str(), argv0 ? argv0 : "mako");
            return 1;
        }
    }
    return run_dashboard_tui(opts);
}

} // namespace wh::cli
