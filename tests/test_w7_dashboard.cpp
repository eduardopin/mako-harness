// MAKO Harness v4 — Wave 7 Dashboard Test Suite (`mako dashboard` TUI + `mako-dash` GTK4).
// Tests:
//  1. render_dashboard_frame() in desktop & headless modes, plain vs ANSI, ONLINE vs OFFLINE,
//     sparkline Unicode chars, VRAM/KV bars, TTFT/Prefix/Advisor, daemon/Collie indicators.
//  2. probe_unix_socket_online() against a real ephemeral AF_UNIX listener & missing path.
//  3. run_dashboard_tui(once=true, plain=true) against a live ephemeral SPEC-15A HTTP server.
//  4. CLI smoke tests: `./mako dashboard --once --plain`, `./mako dash --once --plain`,
//     `./mako-dash --help`, `./mako-dash --version`, and headless/TUI execvp fallback.

#include "../src/cli/dashboard_tui.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (cond) {                                                                           \
            ++g_passed;                                                                       \
        } else {                                                                              \
            ++g_failed;                                                                       \
            std::fprintf(stderr, "[FAIL] %s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond);     \
        }                                                                                     \
    } while (0)

struct CommandResult {
    int         exit_code = -1;
    std::string output;
};

CommandResult run_cmd_capture(const std::vector<std::string>& argv,
                              bool unset_display = false) {
    CommandResult res;
    int pipefd[2]{-1, -1};
    if (::pipe(pipefd) != 0) return res;

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return res;
    }
    if (pid == 0) {
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[1]);

        if (unset_display) {
            ::unsetenv("DISPLAY");
            ::unsetenv("WAYLAND_DISPLAY");
        }

        std::vector<char*> cargs;
        cargs.reserve(argv.size() + 1);
        for (const auto& s : argv) {
            cargs.push_back(const_cast<char*>(s.c_str()));
        }
        cargs.push_back(nullptr);
        ::execvp(cargs[0], cargs.data());
        ::_exit(127);
    }

    ::close(pipefd[1]);
    char buf[1024];
    ssize_t n = 0;
    while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) {
        res.output.append(buf, static_cast<size_t>(n));
    }
    ::close(pipefd[0]);

    int status = 0;
    ::waitpid(pid, &status, 0);
    if (WIFEXITED(status)) {
        res.exit_code = WEXITSTATUS(status);
    } else {
        res.exit_code = -1;
    }
    return res;
}

class EphemeralWarpGridServer {
public:
    explicit EphemeralWarpGridServer(std::string status_json)
        : json_body_(std::move(status_json)) {}

    ~EphemeralWarpGridServer() { stop(); }

    bool start() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listen_fd_ < 0) return false;

        int yes = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

        struct sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port        = 0; // ephemeral port

        if (::bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        if (::listen(listen_fd_, 16) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }

        socklen_t len = sizeof(addr);
        if (::getsockname(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), &len) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        port_ = ntohs(addr.sin_port);
        stop_.store(false);
        worker_ = std::thread([this]() { serve_loop(); });
        return true;
    }

    void stop() {
        stop_.store(true);
        if (worker_.joinable()) worker_.join();
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
    }

    int port() const noexcept { return port_; }
    std::string endpoint() const { return "http://127.0.0.1:" + std::to_string(port_); }

private:
    void serve_loop() {
        while (!stop_.load()) {
            struct pollfd pfd{};
            pfd.fd     = listen_fd_;
            pfd.events = POLLIN;
            const int prc = ::poll(&pfd, 1, 40);
            if (prc <= 0) continue;

            const int cfd = ::accept(listen_fd_, nullptr, nullptr);
            if (cfd < 0) continue;

            char req[2048]{};
            (void)::recv(cfd, req, sizeof(req) - 1, 0);

            const std::string reply =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Connection: close\r\n"
                "Content-Length: " + std::to_string(json_body_.size()) + "\r\n"
                "\r\n" + json_body_;

            size_t sent = 0;
            while (sent < reply.size()) {
                const ssize_t n = ::send(cfd, reply.data() + sent, reply.size() - sent, MSG_NOSIGNAL);
                if (n <= 0) break;
                sent += static_cast<size_t>(n);
            }
            ::close(cfd);
        }
    }

    std::string       json_body_;
    int               listen_fd_ = -1;
    int               port_      = 0;
    std::atomic<bool> stop_{false};
    std::thread       worker_;
};

class EphemeralUnixListener {
public:
    explicit EphemeralUnixListener(std::string sock_path) : path_(std::move(sock_path)) {}
    ~EphemeralUnixListener() { stop(); }

    bool start() {
        ::unlink(path_.c_str());
        fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd_ < 0) return false;
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, path_.c_str(), sizeof(addr.sun_path) - 1);
        if (::bind(fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        if (::listen(fd_, 8) != 0) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        return true;
    }

    void stop() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        if (!path_.empty()) {
            ::unlink(path_.c_str());
        }
    }

    const std::string& path() const noexcept { return path_; }

private:
    std::string path_;
    int         fd_ = -1;
};

void test_render_frame_desktop_and_headless() {
    std::cout << "[TEST 1] render_dashboard_frame (desktop, headless, plain, ANSI, offline)...\n";

    wh::WarpGridSnapshot snap{};
    snap.online                = true;
    snap.tc_dtype              = "Q3_G32+NVFP4+FP8-PLE";
    snap.decode_tps            = 42.7f;
    snap.vram_used_mib         = 5770;
    snap.gpu_temp_c            = 64.0f;
    snap.kv_blocks_used        = 3600;
    snap.kv_blocks_total       = 4096;
    snap.ttft_ms_p50           = 128.4f;
    snap.ttft_ms_p95           = 312.9f;
    snap.prefix_cache_hit_rate = 0.785f;

    wh::WarpGridAdvisor advisor;
    const wh::AdvisorActions adv = advisor.evaluate(snap);

    std::vector<double> hist = {0.0, 10.5, 22.0, 35.1, 42.7};

    wh::cli::DashboardOptions opts;
    opts.endpoint    = "http://127.0.0.1:38471";
    opts.interval_ms = 500;
    opts.plain       = true;
    opts.width       = 84;
    opts.height      = 24;

    // Desktop plain frame
    const std::string desktop_plain = wh::cli::render_dashboard_frame(
        snap, adv, hist, opts, /*daemon_online=*/true, /*collie_online=*/false, /*is_headless=*/false);

    CHECK(desktop_plain.find('\033') == std::string::npos); // plain mode MUST have zero ANSI escapes
    CHECK(desktop_plain.find("WARPGRID + MAKO DASHBOARD") != std::string::npos);
    CHECK(desktop_plain.find("ONLINE") != std::string::npos);
    CHECK(desktop_plain.find("Q3_G32+NVFP4+FP8-PLE") != std::string::npos);
    CHECK(desktop_plain.find("http://127.0.0.1:38471/dashboard") != std::string::npos);
    CHECK(desktop_plain.find("ssh -L 38471:127.0.0.1:38471") == std::string::npos); // desktop omits SSH hint
    CHECK(desktop_plain.find("42.7 tok/s") != std::string::npos);
    CHECK(desktop_plain.find("▁") != std::string::npos);
    CHECK(desktop_plain.find("█") != std::string::npos);
    CHECK(desktop_plain.find("5770 MiB") != std::string::npos);
    CHECK(desktop_plain.find("3600/4096") != std::string::npos);
    CHECK(desktop_plain.find("87.9%") != std::string::npos);
    CHECK(desktop_plain.find("128.4 ms") != std::string::npos);
    CHECK(desktop_plain.find("312.9 ms") != std::string::npos);
    CHECK(desktop_plain.find("78.5%") != std::string::npos);
    CHECK(desktop_plain.find("MICROCOMPACT_N0") != std::string::npos); // KV 87.9% > 85%
    CHECK(desktop_plain.find("Daemon : ONLINE") != std::string::npos);
    CHECK(desktop_plain.find("Collie : OFFLINE") != std::string::npos);
    CHECK(desktop_plain.find("collie status") != std::string::npos);
    CHECK(desktop_plain.find("[q/Esc] Sair") != std::string::npos);

    // Headless plain frame MUST include SSH port-forward hint
    const std::string headless_plain = wh::cli::render_dashboard_frame(
        snap, adv, hist, opts, /*daemon_online=*/false, /*collie_online=*/true, /*is_headless=*/true);
    CHECK(headless_plain.find('\033') == std::string::npos);
    CHECK(headless_plain.find("ssh -L 38471:127.0.0.1:38471") != std::string::npos);
    CHECK(headless_plain.find("Daemon : OFFLINE") != std::string::npos);
    CHECK(headless_plain.find("Collie : ONLINE") != std::string::npos);

    // ANSI color frame (plain=false)
    opts.plain = false;
    const std::string ansi_frame = wh::cli::render_dashboard_frame(
        snap, adv, hist, opts, true, true, false);
    CHECK(ansi_frame.find("\033[") != std::string::npos);

    // Offline frame
    wh::WarpGridSnapshot off_snap{};
    off_snap.online = false;
    wh::AdvisorActions off_adv = advisor.evaluate(off_snap);
    opts.plain = true;
    const std::string off_frame = wh::cli::render_dashboard_frame(
        off_snap, off_adv, {0.0}, opts, false, false, false);
    CHECK(off_frame.find("[OFFLINE]") != std::string::npos);
}

void test_unix_socket_probe() {
    std::cout << "[TEST 2] probe_unix_socket_online (live AF_UNIX vs missing)...\n";

    const std::string sock_path =
        "/tmp/mako_w7_test_" + std::to_string(static_cast<long>(::getpid())) + ".sock";
    EphemeralUnixListener listener(sock_path);
    CHECK(listener.start());
    CHECK(wh::cli::probe_unix_socket_online(sock_path, 150));

    listener.stop();
    CHECK(!wh::cli::probe_unix_socket_online(sock_path, 80));
    CHECK(!wh::cli::probe_unix_socket_online("/tmp/nonexistent_mako_w7_sock_99999.sock", 80));
}

void test_live_http_server_and_cli_smoke() {
    std::cout << "[TEST 3] Ephemeral SPEC-15A HTTP server + run_dashboard_tui + CLI smoke tests...\n";

    const std::string mock_status_json = R"JSON({
        "backend": "cuda",
        "model": "Qwen4-35B-A3B",
        "uptime_s": 125.0,
        "max_slots": 2,
        "host_memory": {
            "available_mib": 20480.0,
            "total_mib": 32768.0
        },
        "kv_cache": {
            "blocks_used": 1024,
            "blocks_total": 4096,
            "vram_tier_hit_rate": 0.92,
            "ram_tier_hit_rate": 0.08
        },
        "latency": {
            "live_tok_per_sec": 31.5,
            "decode_tok_per_sec": 28.4,
            "ttft_p50_ms": 95.2,
            "ttft_p95_ms": 210.8
        },
        "tokens": {
            "cache_hit_ratio": 0.64,
            "cached_total": 6400,
            "prompt_total": 10000,
            "generated_total": 2500
        },
        "requests": {
            "active": 1,
            "pending": 0,
            "total": 14,
            "error": 0
        },
        "recent_requests": [
            {
                "prompt_tokens": 1200,
                "cached_tokens": 200,
                "completion_tokens": 150,
                "ttft_ms": 2000.0,
                "decode_tps": 28.4
            }
        ],
        "runtime_profile": {
            "vram_used_mib": 4820,
            "vram_total_mib": 6144,
            "gpu_temp_c": 58.0,
            "weight_format": "NVFP4+FP8"
        }
    })JSON";

    EphemeralWarpGridServer srv(mock_status_json);
    CHECK(srv.start());

    const std::string sock_path =
        "/tmp/mako_w7_daemon_" + std::to_string(static_cast<long>(::getpid())) + ".sock";
    EphemeralUnixListener daemon_listener(sock_path);
    CHECK(daemon_listener.start());

    // Direct API test: run_dashboard_tui(once=true, plain=true)
    {
        wh::cli::DashboardOptions opts;
        opts.endpoint      = srv.endpoint();
        opts.interval_ms   = 250;
        opts.once          = true;
        opts.plain         = true;
        opts.daemon_socket = sock_path;
        opts.collie_socket = "/tmp/mako_w7_missing_collie.sock";
        const int rc = wh::cli::run_dashboard_tui(opts);
        CHECK(rc == 0);
    }

    // Smoke test: ./mako dashboard --once --plain --endpoint http://127.0.0.1:<port>
    if (std::filesystem::exists("./mako")) {
        auto r1 = run_cmd_capture({
            "./mako", "dashboard", "--once", "--plain",
            "--endpoint", srv.endpoint(),
            "--daemon-socket", sock_path,
            "--collie-socket", "/tmp/mako_w7_missing_collie.sock"
        });
        CHECK(r1.exit_code == 0);
        CHECK(r1.output.find('\033') == std::string::npos);
        CHECK(r1.output.find("WARPGRID + MAKO DASHBOARD") != std::string::npos);
        CHECK(r1.output.find("[ONLINE]") != std::string::npos);
        CHECK(r1.output.find("Qwen4-35B-A3B") != std::string::npos);
        CHECK(r1.output.find("NVFP4+FP8") != std::string::npos);
        CHECK(r1.output.find("31.5 tok/s") != std::string::npos);
        CHECK(r1.output.find("Prefill: 500.0 tok/s") != std::string::npos);
        CHECK(r1.output.find("Prefill 10,000") != std::string::npos);
        CHECK(r1.output.find("Decode 2,500") != std::string::npos);
        CHECK(r1.output.find("Cache 6,400") != std::string::npos);
        CHECK(r1.output.find("Total 12,500") != std::string::npos);
        CHECK(r1.output.find("Prompt 1,200") != std::string::npos);
        CHECK(r1.output.find("Decode 150") != std::string::npos);
        CHECK(r1.output.find("4820 MiB") != std::string::npos);
        CHECK(r1.output.find("12.0/32.0 GiB") != std::string::npos);
        CHECK(r1.output.find("1024/4096") != std::string::npos);
        CHECK(r1.output.find("25.0%") != std::string::npos);
        CHECK(r1.output.find("95.2 ms") != std::string::npos);
        CHECK(r1.output.find("210.8 ms") != std::string::npos);
        CHECK(r1.output.find("64.0%") != std::string::npos);
        CHECK(r1.output.find("Ativos 1/2") != std::string::npos);
        CHECK(r1.output.find("Total 14") != std::string::npos);
        CHECK(r1.output.find("Daemon : ONLINE") != std::string::npos);
        CHECK(r1.output.find("Collie : OFFLINE") != std::string::npos);

        // Alias check: ./mako dash --once --plain
        auto r_alias = run_cmd_capture({
            "./mako", "dash", "--once", "--plain",
            "--endpoint", srv.endpoint()
        });
        CHECK(r_alias.exit_code == 0);
        CHECK(r_alias.output.find("[ONLINE]") != std::string::npos);

        // Headless SSH tunnel check via unset DISPLAY & WAYLAND_DISPLAY
        auto r_headless = run_cmd_capture({
            "./mako", "dashboard", "--once", "--plain",
            "--endpoint", srv.endpoint()
        }, /*unset_display=*/true);
        CHECK(r_headless.exit_code == 0);
        CHECK(r_headless.output.find("ssh -L " + std::to_string(srv.port()) + ":127.0.0.1:" +
                                     std::to_string(srv.port())) != std::string::npos);
    } else {
        std::fprintf(stderr, "[WARN] ./mako binary not found for CLI smoke test\n");
        CHECK(false);
    }

    // Smoke test: ./mako-dash --help, --version, and headless/TUI execvp fallback
    if (std::filesystem::exists("./mako-dash")) {
        auto rh = run_cmd_capture({"./mako-dash", "--help"});
        CHECK(rh.exit_code == 0);
        CHECK(rh.output.find("mako-dash") != std::string::npos);
        CHECK(rh.output.find("--endpoint") != std::string::npos);
        CHECK(rh.output.find("--tui") != std::string::npos);

        auto rv = run_cmd_capture({"./mako-dash", "--version"});
        CHECK(rv.exit_code == 0);
        CHECK(rv.output.find("mako-dash") != std::string::npos);
        CHECK(rv.output.find("GTK") != std::string::npos);

        // Headless fallback verification: with DISPLAY & WAYLAND_DISPLAY unset,
        // mako-dash must execvp mako-bin ("/bin/echo") with `dashboard --endpoint ...`
        auto rfb = run_cmd_capture({
            "./mako-dash",
            "--mako-bin", "/bin/echo",
            "--endpoint", srv.endpoint(),
            "--interval-ms", "750"
        }, /*unset_display=*/true);
        CHECK(rfb.exit_code == 0);
        CHECK(rfb.output.find("dashboard --endpoint " + srv.endpoint() + " --interval-ms 750") != std::string::npos);

        // Explicit --tui flag forces fallback even if DISPLAY were set
        auto rtui = run_cmd_capture({
            "./mako-dash",
            "--tui",
            "--mako-bin", "/bin/echo",
            "--endpoint", srv.endpoint()
        }, /*unset_display=*/false);
        CHECK(rtui.exit_code == 0);
        CHECK(rtui.output.find("dashboard --endpoint " + srv.endpoint()) != std::string::npos);
    } else {
        std::cout << "  (note: ./mako-dash skipped — GTK4 not available on this host)\n";
    }

    daemon_listener.stop();
    srv.stop();
}

} // namespace

int main() {
    test_render_frame_desktop_and_headless();
    test_unix_socket_probe();
    test_live_http_server_and_cli_smoke();

    std::cout << "\n[W7 Dashboard Test Summary] passed=" << g_passed
              << " failed=" << g_failed << "\n";
    return (g_failed == 0) ? 0 : 1;
}
