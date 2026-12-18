// End-to-end live integration test suite for MAKO Harness v4 Track F3C:
//  1. Live mako-daemon with LibVTermBackend (pane.screen IPC + ANSI/SGR dim/cursor + resize + DSR)
//  2. SQLite WAL MakoStore durability across daemon shutdown & restart (--db)
//  3. Live loopback WarpGrid HTTP /status server -> `mako --warpgrid-status` & `mako status-wg`
//     (parsed KV%, VRAM, TPS, TTFT, and WarpGridAdvisor actions + graceful offline fallback)
//  4. Live ShadowGit (CheckpointTracker) + Linux inotify FileContextTracker in temp git workspace

#include "daemon/daemon_client.hpp"
#include "daemon/ipc_protocol.hpp"
#include "daemon/mako_daemon.hpp"
#include "daemon/pty_manager.hpp"
#include "harness/json.hpp"
#include "storage/file_context_tracker.hpp"
#include "storage/mako_store.hpp"
#include "storage/shadow_git.hpp"
#include "warpgrid/telemetry_client.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <variant>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

#define CHECK(cond, msg)                                                               \
    do {                                                                               \
        if (cond) {                                                                    \
            ++g_pass;                                                                  \
            std::printf("  [PASS] %s\n", (msg));                                       \
        } else {                                                                       \
            ++g_fail;                                                                  \
            std::fprintf(stderr, "  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);  \
        }                                                                              \
    } while (0)

std::string find_sibling_binary(const char* argv0, const char* env_name, const char* name) {
    if (const char* env = std::getenv(env_name); env && env[0] != '\0') {
        return env;
    }
    if (argv0) {
        std::string p(argv0);
        const size_t slash = p.find_last_of('/');
        if (slash != std::string::npos) {
            std::string candidate = p.substr(0, slash + 1) + name;
            if (::access(candidate.c_str(), X_OK) == 0) return candidate;
        }
    }
    return std::string("./") + name;
}

bool wait_for_unix_socket(const std::string& path, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        struct stat st{};
        if (::lstat(path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) {
            int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd >= 0) {
                struct sockaddr_un addr{};
                addr.sun_family = AF_UNIX;
                std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
                if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
                    ::close(fd);
                    return true;
                }
                ::close(fd);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    return false;
}

pid_t spawn_daemon_process(const std::string& daemon_bin,
                           const std::string& sock_path,
                           const std::string& db_path) {
    pid_t pid = ::fork();
    if (pid == 0) {
        ::execl(daemon_bin.c_str(),
                daemon_bin.c_str(),
                "--socket", sock_path.c_str(),
                "--db", db_path.c_str(),
                "--foreground",
                static_cast<char*>(nullptr));
        _exit(127);
    }
    return pid;
}

bool wait_process_exit(pid_t pid, int& out_status, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        pid_t r = ::waitpid(pid, &out_status, WNOHANG);
        if (r == pid) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    (void)::kill(pid, SIGKILL);
    (void)::waitpid(pid, &out_status, 0);
    return false;
}

bool run_command_capture(const std::vector<std::string>& argv,
                         std::string& out_stdout,
                         int& out_exit_code) {
    out_stdout.clear();
    out_exit_code = -1;
    int pipefd[2] = {-1, -1};
    if (::pipe(pipefd) != 0) return false;

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::close(pipefd[1]);
        std::vector<char*> cargv;
        cargv.reserve(argv.size() + 1);
        for (const auto& s : argv) cargv.push_back(const_cast<char*>(s.c_str()));
        cargv.push_back(nullptr);
        ::execvp(cargv[0], cargv.data());
        _exit(127);
    }

    ::close(pipefd[1]);
    char buf[4096];
    while (true) {
        ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
        if (n > 0) {
            out_stdout.append(buf, static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    ::close(pipefd[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status)) out_exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) out_exit_code = 128 + WTERMSIG(status);
    return true;
}

bool lines_contain(const std::vector<std::string>& lines, const std::string& needle) {
    for (const auto& l : lines) {
        if (l.find(needle) != std::string::npos) return true;
    }
    return false;
}

void write_text_file(const std::filesystem::path& p, const std::string& content) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << content;
}

std::string read_text_file(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Minimal single-thread loopback HTTP server serving WarpGrid v1 /status JSON.
class LoopbackWarpGridMock {
public:
    explicit LoopbackWarpGridMock(std::string status_body)
        : status_body_(std::move(status_body)) {}

    ~LoopbackWarpGridMock() { stop(); }

    bool start() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listen_fd_ < 0) return false;
        int yes = 1;
        (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

        struct sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        addr.sin_port        = 0;
        if (::bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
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
        port_ = ::ntohs(addr.sin_port);
        if (::listen(listen_fd_, 8) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        stop_.store(false);
        th_ = std::thread([this]() { serve_loop(); });
        return true;
    }

    void stop() {
        stop_.store(true);
        if (listen_fd_ >= 0) {
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
        if (th_.joinable()) th_.join();
    }

    int port() const { return port_; }

private:
    void serve_loop() {
        while (!stop_.load()) {
            int cfd = ::accept(listen_fd_, nullptr, nullptr);
            if (cfd < 0) {
                if (stop_.load()) break;
                continue;
            }
            char req[2048];
            ssize_t n = ::recv(cfd, req, sizeof(req) - 1, 0);
            if (n > 0) {
                std::string resp =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json\r\n"
                    "Connection: close\r\n"
                    "Content-Length: " + std::to_string(status_body_.size()) + "\r\n\r\n" +
                    status_body_;
                size_t sent = 0;
                while (sent < resp.size()) {
                    ssize_t w = ::send(cfd, resp.data() + sent, resp.size() - sent, MSG_NOSIGNAL);
                    if (w <= 0) break;
                    sent += static_cast<size_t>(w);
                }
            }
            ::close(cfd);
        }
    }

    std::string       status_body_;
    int               listen_fd_ = -1;
    int               port_      = 0;
    std::atomic<bool> stop_{false};
    std::thread       th_;
};

// ---------------------------------------------------------------------------
// Test 1 + 2 + 3: Live mako-daemon VT screen + SQLite WAL restart survival
// ---------------------------------------------------------------------------
void test_daemon_vt_and_sqlite_wal_restart(const std::string& daemon_bin,
                                           const std::filesystem::path& tmp_root) {
    std::printf("\n[F3C Test 1-3] Live mako-daemon LibVTermBackend + pane.screen + SQLite WAL restart\n");

    const std::filesystem::path sock_dir  = tmp_root / "run";
    const std::string           sock_path = (sock_dir / "daemon.sock").string();
    const std::string           db_path   = (tmp_root / "mako_live.db").string();

    pid_t d1 = spawn_daemon_process(daemon_bin, sock_path, db_path);
    CHECK(d1 > 0, "spawned real mako-daemon instance #1 with --socket and --db");
    CHECK(wait_for_unix_socket(sock_path, 4000), "mako-daemon #1 socket ready");

    wh::daemon::DaemonClient client;
    wh::daemon::WelcomeInfo welcome;
    std::string err;
    CHECK(client.connect(sock_path, "f3c-e2e-1", 100, 30, &welcome, &err),
          "DaemonClient connected to mako-daemon #1");

    std::string space_id;
    CHECK(client.create_space("f3c_live_space", tmp_root.string(), "feat/v4-w4-wiring", space_id, &err) &&
              !space_id.empty(),
          "created space 'f3c_live_space'");

    std::string pane_id;
    int shell_pid = -1;
    CHECK(client.create_pane(space_id, "vt-shell", {"/bin/sh"}, tmp_root.string(),
                             100, 30, {}, pane_id, shell_pid, &err) &&
              !pane_id.empty() && shell_pid > 0,
          "created PTY pane running /bin/sh with LibVTermBackend");

    // Emit ANSI SGR 2 (dim) + 24-bit RGB + cursor positioning output.
    // Split the literal across printf args so PTY input echo cannot match "HELLO_VT_LIVE" prematurely.
    const std::string cmd =
        "printf '\\033[2J\\033[3;5H\\033[2;38;2;10;200;100m%s_%s\\033[0m\\n' HELLO VT_LIVE\n";
    CHECK(client.send_input(pane_id, cmd, &err),
          "sent ANSI colored + SGR dim + cursor-positioned command to PTY");

    wh::daemon::VtScreenSnapshot snap;
    bool got_hello = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4000);
    while (std::chrono::steady_clock::now() < deadline) {
        (void)client.poll_events(40, nullptr);
        if (client.get_pane_screen(pane_id, snap, &err) && snap.valid &&
            lines_contain(snap.plain_lines, "HELLO_VT_LIVE")) {
            got_hello = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }

    CHECK(got_hello, "client.get_pane_screen() rendered 'HELLO_VT_LIVE' via LibVTermBackend");
    CHECK(snap.cols == 100 && snap.rows == 30,
          "pane.screen reports exact VT dimensions (100x30)");
    CHECK(snap.plain_lines.size() == 30u,
          "pane.screen returned all 30 rendered grid rows");
    // Cursor positioned at row 3 (0-based index 2), col 5 (0-based index 4) before printing
    bool row2_has_hello = (snap.plain_lines.size() > 2 &&
                           snap.plain_lines[2].find("HELLO_VT_LIVE") != std::string::npos);
    CHECK(row2_has_hello, "VT cursor move ESC[3;5H placed HELLO_VT_LIVE on 0-based row 2");
    CHECK(snap.cursor_y >= 2 && snap.cursor_y < 30 && snap.cursor_x >= 0 && snap.cursor_x < 100,
          "pane.screen reports valid cursor coordinates within grid bounds");
    CHECK(!snap.alt_screen, "primary screen active (alt_screen=false)");

    // Verify resize propagates live to LibVTermBackend
    CHECK(client.resize_pane(pane_id, 120, 36, &err), "resized PTY pane to 120x36");
    wh::daemon::VtScreenSnapshot snap2;
    CHECK(client.get_pane_screen(pane_id, snap2, &err) && snap2.cols == 120 && snap2.rows == 36,
          "pane.screen reflects resized LibVTermBackend dimensions (120x36)");

    // M4: Verify malformed huge cols/rows (65535x65535) are safely clamped (<= 1000x500) without crashing daemon
    CHECK(client.resize_pane(pane_id, 65535, 65535, &err), "malformed huge resize 65535x65535 handled safely");
    wh::daemon::VtScreenSnapshot snap_clamped;
    CHECK(client.get_pane_screen(pane_id, snap_clamped, &err) &&
              snap_clamped.cols == 1000 && snap_clamped.rows == 500,
          "M4: huge cols/rows clamped cleanly to 1000x500");
    CHECK(client.resize_pane(pane_id, 120, 36, &err), "restored pane dimensions to 120x36");

    // H4: Type a non-echoed secret password into PTY (like sudo/ssh) — MUST NOT be persisted to SQLite!
    const std::string pty_secret = "SUPER_SECRET_SUDO_PW_9911";
    CHECK(client.send_input(pane_id, "stty -echo; read _mako_pw; stty echo\n", &err),
          "armed non-echo PTY password prompt");
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    CHECK(client.send_input(pane_id, pty_secret + "\n", &err),
          "sent non-echoed PTY password via pane.input");
    std::this_thread::sleep_for(std::chrono::milliseconds(80));

    // Cleanly shut down daemon #1
    CHECK(client.shutdown_daemon(&err), "sent clean shutdown IPC to mako-daemon #1");
    int st1 = 0;
    CHECK(wait_process_exit(d1, st1, 4000) && WIFEXITED(st1) && WEXITSTATUS(st1) == 0,
          "mako-daemon #1 exited cleanly (exit code 0)");

    // Direct SQLite WAL + H4 security verification on disk
    {
        struct stat db_st{};
        CHECK(::stat(db_path.c_str(), &db_st) == 0 && (db_st.st_mode & 0777) == 0600,
              "H4: daemon SQLite DB file has strict 0600 permissions");

        wh::storage::MakoStore direct_store;
        std::string serr;
        CHECK(direct_store.open(db_path, &serr), "opened daemon SQLite DB directly");
        CHECK(direct_store.journal_mode() == "wal", "SQLite DB persisted in WAL journal_mode");
        auto hits_space  = direct_store.search_fts("f3c_live_space", 10);
        auto hits_vt     = direct_store.search_fts("HELLO_VT_LIVE", 10);
        auto hits_secret = direct_store.search_fts(pty_secret, 10);
        CHECK(!hits_space.empty(), "MakoStore FTS5 preserved space metadata ('f3c_live_space') after shutdown");
        CHECK(!hits_vt.empty(),    "MakoStore FTS5 preserved VT screen snapshot ('HELLO_VT_LIVE') after shutdown");
        CHECK(hits_secret.empty(), "H4: typed PTY password string is NOT stored in SQLite!");
        direct_store.close();
    }

    // Restart mako-daemon #2 against the SAME --db and query via IPC
    pid_t d2 = spawn_daemon_process(daemon_bin, sock_path, db_path);
    CHECK(d2 > 0, "spawned restarted mako-daemon instance #2 with SAME --db");
    CHECK(wait_for_unix_socket(sock_path, 4000), "mako-daemon #2 socket ready");

    wh::daemon::DaemonClient client2;
    CHECK(client2.connect(sock_path, "f3c-e2e-2", 80, 24, nullptr, &err),
          "DaemonClient connected to restarted mako-daemon #2");

    std::vector<wh::Json> ipc_hits;
    CHECK(client2.search_store("HELLO_VT_LIVE", ipc_hits, 10, &err) && !ipc_hits.empty(),
          "restarted mako-daemon #2 returned persisted FTS5 VT snapshot via store.search IPC");

    std::vector<wh::Json> secret_ipc_hits;
    CHECK(client2.search_store(pty_secret, secret_ipc_hits, 10, &err) && secret_ipc_hits.empty(),
          "H4: restarted mako-daemon #2 store.search confirms PTY password never persisted");

    std::vector<wh::Json> space_hits;
    CHECK(client2.search_store("f3c_live_space", space_hits, 10, &err) && !space_hits.empty(),
          "restarted mako-daemon #2 returned persisted space metadata via store.search IPC");

    CHECK(client2.shutdown_daemon(&err), "sent clean shutdown IPC to mako-daemon #2");
    int st2 = 0;
    CHECK(wait_process_exit(d2, st2, 4000) && WIFEXITED(st2) && WEXITSTATUS(st2) == 0,
          "mako-daemon #2 exited cleanly (exit code 0)");

    // Codex H10 addendum: mako-daemon MUST reject symlink --db path and symlink --db parent dir
    {
        std::error_code ec;
        const std::filesystem::path h10_dir = tmp_root / "h10_db_sym";
        std::filesystem::create_directories(h10_dir, ec);
        const std::filesystem::path target_db = h10_dir / "real_target.db";
        const std::filesystem::path sym_db    = h10_dir / "symlink.db";
        std::filesystem::create_symlink(target_db, sym_db, ec);

        const std::string bad_sock = (h10_dir / "bad.sock").string();
        pid_t d_bad = spawn_daemon_process(daemon_bin, bad_sock, sym_db.string());
        int st_bad = 0;
        CHECK(d_bad > 0 && wait_process_exit(d_bad, st_bad, 4000) &&
                  WIFEXITED(st_bad) && WEXITSTATUS(st_bad) != 0,
              "Codex H10: mako-daemon rejects symlink --db target cleanly");
        CHECK(!std::filesystem::exists(target_db, ec),
              "Codex H10: symlink --db target was NOT created by mako-daemon");

        const std::filesystem::path sym_parent = h10_dir / "sym_parent";
        std::filesystem::create_symlink(h10_dir, sym_parent, ec);
        pid_t d_par = spawn_daemon_process(daemon_bin, bad_sock, (sym_parent / "mako.db").string());
        int st_par = 0;
        CHECK(d_par > 0 && wait_process_exit(d_par, st_par, 4000) &&
                  WIFEXITED(st_par) && WEXITSTATUS(st_par) != 0,
              "Codex H10: mako-daemon rejects symlink --db parent directory cleanly");
    }
}

// ---------------------------------------------------------------------------
// Test 4: Live loopback mock WarpGrid HTTP /status -> mako --warpgrid-status
// ---------------------------------------------------------------------------
void test_warpgrid_status_cli(const std::string& mako_bin) {
    std::printf("\n[F3C Test 4] Live loopback mock WarpGrid /status -> mako --warpgrid-status & status-wg\n");

    const std::string mock_json = R"({
        "schema_version": 1,
        "kv_blocks_used": 900,
        "kv_blocks_total": 1000,
        "prefix_cache_hit_rate": 0.92,
        "vram_tier_hit_rate": 0.61,
        "ram_tier_hit_rate": 0.30,
        "nvme_reads": 12,
        "ttft_ms_p50": 42.5,
        "ttft_ms_p95": 88.0,
        "decode_tps": 74.2,
        "spec_accept_rate": 0.78,
        "loop_stop_events": 0,
        "gpu_temp_c": 63.0,
        "vram_used_mib": 14336,
        "tc_dtype": "fp8",
        "moe_tc_dtype": "mxfp4"
    })";

    LoopbackWarpGridMock mock(mock_json);
    CHECK(mock.start() && mock.port() > 0, "started loopback mock WarpGrid HTTP /status server");

    const std::string endpoint = "http://127.0.0.1:" + std::to_string(mock.port());
    std::string stdout_str;
    int exit_code = -1;
    CHECK(run_command_capture({mako_bin, "--warpgrid-status", "--endpoint", endpoint},
                              stdout_str, exit_code) && exit_code == 0,
          "mako --warpgrid-status exited 0 against live mock server");

    wh::Json parsed;
    CHECK(wh::Json::try_parse(stdout_str, parsed) && parsed.is_object(),
          "mako --warpgrid-status printed valid JSON");
    CHECK(parsed.get("online").as_bool(false), "parsed online=true");
    CHECK(std::fabs(parsed.get("kv_usage_pct").as_num(0.0) - 90.0) < 0.1,
          "parsed kv_usage_pct == 90.0%");
    CHECK(std::fabs(parsed.get("decode_tps").as_num(0.0) - 74.2) < 0.2,
          "parsed decode_tps == 74.2");
    CHECK(std::fabs(parsed.get("ttft_ms_p50").as_num(0.0) - 42.5) < 0.2,
          "parsed ttft_ms_p50 == 42.5 ms");
    CHECK(parsed.get("vram_used_mib").as_int(0) == 14336,
          "parsed vram_used_mib == 14336");
    const wh::Json& adv = parsed.get("advisor");
    CHECK(adv.is_object() &&
              adv.get("trigger_microcompact_n0").as_bool(false) &&
              adv.get("throttle_local_concurrency").as_bool(false) &&
              adv.get("max_concurrent_local").as_int(0) == 1,
          "WarpGridAdvisor triggered microcompact_n0 + throttle_local_concurrency(1) at 90% KV & 61% VRAM tier");

    // Also test `mako status-wg` subcommand alias
    std::string sub_out;
    int sub_rc = -1;
    CHECK(run_command_capture({mako_bin, "status-wg", "--endpoint", endpoint}, sub_out, sub_rc) &&
              sub_rc == 0,
          "mako status-wg subcommand exited 0 against live mock server");
    wh::Json sub_parsed;
    CHECK(wh::Json::try_parse(sub_out, sub_parsed) && sub_parsed.get("online").as_bool(false),
          "mako status-wg returned live online JSON");

    mock.stop();

    // Test graceful offline fallback
    std::string off_out;
    int off_rc = -1;
    CHECK(run_command_capture({mako_bin, "--warpgrid-status", "--endpoint", "http://127.0.0.1:19999"},
                              off_out, off_rc) && off_rc == 0,
          "mako --warpgrid-status gracefully exited 0 when offline");
    wh::Json off_parsed;
    CHECK(wh::Json::try_parse(off_out, off_parsed) &&
              !off_parsed.get("online").as_bool(true) &&
              off_parsed.get("advisor").get("noop").as_bool(false),
          "offline status reports online=false and advisor.noop=true");
}

// ---------------------------------------------------------------------------
// Test 5: Live ShadowGit (CheckpointTracker) + FileContextTracker (inotify)
// ---------------------------------------------------------------------------
void test_shadowgit_and_inotify_wiring(const std::filesystem::path& tmp_root) {
    std::printf("\n[F3C Test 5] Live ShadowGit CheckpointTracker + Linux inotify FileContextTracker\n");

    const std::filesystem::path ws = tmp_root / "git_ws";
    std::filesystem::create_directories(ws);

    // Initialize a real user git repo to prove ShadowGit never touches user HEAD
    std::string git_out;
    int git_rc = -1;
    (void)run_command_capture({"git", "-C", ws.string(), "init", "-q"}, git_out, git_rc);
    (void)run_command_capture({"git", "-C", ws.string(), "config", "user.email", "f3c@mako.local"}, git_out, git_rc);
    (void)run_command_capture({"git", "-C", ws.string(), "config", "user.name", "F3C Test"}, git_out, git_rc);

    const std::filesystem::path main_file = ws / "app.cpp";
    write_text_file(main_file, "int version() { return 1; }\n");
    (void)run_command_capture({"git", "-C", ws.string(), "add", "app.cpp"}, git_out, git_rc);
    (void)run_command_capture({"git", "-C", ws.string(), "commit", "-q", "-m", "initial"}, git_out, git_rc);

    std::string head_before;
    (void)run_command_capture({"git", "-C", ws.string(), "rev-parse", "HEAD"}, head_before, git_rc);

    // Wire ShadowGit CheckpointTracker
    wh::storage::CheckpointTracker tracker(ws.string());
    std::string err;
    CHECK(tracker.init(&err), "ShadowGit CheckpointTracker initialized in temp git workspace");

    auto snap = tracker.snapshot("before-refactor", "ckpt-1");
    CHECK(snap.ok && snap.created && !snap.commit_hash.empty(),
          "ShadowGit created isolated checkpoint commit");

    // Wire Linux inotify FileContextTracker
    wh::storage::FileContextTracker ftracker;
    CHECK(ftracker.is_watching_enabled(), "FileContextTracker initialized Linux inotify fd");
    CHECK(ftracker.record_read(main_file.string(), read_text_file(main_file), 1),
          "FileContextTracker recorded initial read and attached inotify watch");

    // External modification + untracked file creation + second checkpoint
    write_text_file(main_file, "int version() { return 2; } // external edit\n");
    const std::filesystem::path scratch = ws / "unwanted_scratch.txt";
    write_text_file(scratch, "temporary drift\n");
    auto snap2 = tracker.snapshot("after-drift", "ckpt-2");
    CHECK(snap2.ok && snap2.created && !snap2.commit_hash.empty(),
          "ShadowGit created second checkpoint tracking workspace drift");

    auto ext_events = ftracker.poll_external_changes();
    bool saw_app_edit = false;
    for (const auto& ev : ext_events) {
        if (ev.path.find("app.cpp") != std::string::npos && !ev.deleted) {
            saw_app_edit = true;
        }
    }
    CHECK(saw_app_edit, "FileContextTracker non-blocking inotify detected external edit to app.cpp");

    auto reread = ftracker.check_reread(main_file.string(), read_text_file(main_file));
    CHECK(std::holds_alternative<wh::storage::Changed>(reread),
          "FileContextTracker check_reread detected content hash change");

    // Restore workspace via ShadowGit FilesOnly
    auto rres = tracker.restore(snap.commit_hash, wh::storage::RestoreMode::FilesOnly, nullptr, &err);
    CHECK(rres.ok, "ShadowGit restore(FilesOnly) succeeded");
    CHECK(read_text_file(main_file) == "int version() { return 1; }\n",
          "ShadowGit restored app.cpp to exact v1 content");
    CHECK(!std::filesystem::exists(scratch),
          "ShadowGit removed post-checkpoint scratch file");

    std::string head_after;
    (void)run_command_capture({"git", "-C", ws.string(), "rev-parse", "HEAD"}, head_after, git_rc);
    CHECK(!head_before.empty() && head_before == head_after,
          "user .git HEAD remained completely untouched by ShadowGit");
}

} // namespace

int main(int argc, char** argv) {
    const char* argv0 = argc > 0 ? argv[0] : nullptr;
    const std::string daemon_bin = find_sibling_binary(argv0, "MAKO_DAEMON_BIN", "mako-daemon");
    const std::string mako_bin   = find_sibling_binary(argv0, "MAKO_CLI_BIN", "mako");

    const std::filesystem::path tmp_root =
        std::filesystem::path("/tmp") / ("mako_f3c_e2e_" + std::to_string(static_cast<long>(::getpid())));
    std::error_code ec;
    std::filesystem::remove_all(tmp_root, ec);
    std::filesystem::create_directories(tmp_root, ec);

    std::printf("=== MAKO Harness v4 Track F3C Live End-to-End Wiring Suite ===\n");
    std::printf("daemon_bin=%s\nmako_bin=%s\n", daemon_bin.c_str(), mako_bin.c_str());

    test_daemon_vt_and_sqlite_wal_restart(daemon_bin, tmp_root);
    test_warpgrid_status_cli(mako_bin);
    test_shadowgit_and_inotify_wiring(tmp_root);

    std::filesystem::remove_all(tmp_root, ec);

    std::printf("\n=== F3C Live Wiring E2E Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
