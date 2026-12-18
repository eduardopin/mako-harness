// End-to-end test suite for MAKO Harness v4 Track F1A:
// mako-daemon (epoll + AF_UNIX + SO_PEERCRED + POSIX PTY) <-> DaemonClient detach/reattach.

#include "daemon/daemon_client.hpp"
#include "daemon/ipc_protocol.hpp"
#include "daemon/mako_daemon.hpp"
#include "daemon/pty_manager.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace wh::daemon;

namespace {

int g_pass = 0;
int g_fail = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (cond) {                                                                \
            ++g_pass;                                                              \
            std::printf("  [PASS] %s\n", (msg));                                   \
        } else {                                                                   \
            ++g_fail;                                                              \
            std::fprintf(stderr, "  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__); \
        }                                                                          \
    } while (0)

std::string find_daemon_binary(const char* argv0) {
    if (const char* env = std::getenv("MAKO_DAEMON_BIN"); env && env[0] != '\0') {
        return env;
    }
    if (argv0) {
        std::string p(argv0);
        const size_t slash = p.find_last_of('/');
        if (slash != std::string::npos) {
            std::string candidate = p.substr(0, slash + 1) + "mako-daemon";
            if (::access(candidate.c_str(), X_OK) == 0) return candidate;
        }
    }
    return "./mako-daemon";
}

bool wait_for_socket(const std::string& path, int timeout_ms) {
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
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

bool read_proc_cpu_ms(pid_t pid, double& out_cpu_ms) {
    // Prefer /proc/<pid>/schedstat (nanosecond CPU runtime) when present
    {
        std::ifstream f("/proc/" + std::to_string(pid) + "/schedstat");
        uint64_t exec_ns = 0;
        if (f && (f >> exec_ns)) {
            out_cpu_ms = static_cast<double>(exec_ns) / 1e6;
            return true;
        }
    }
    // Fallback to /proc/<pid>/stat utime + stime
    std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    if (!f || !std::getline(f, line)) return false;
    const size_t rparen = line.rfind(')');
    if (rparen == std::string::npos || rparen + 2 >= line.size()) return false;
    std::istringstream iss(line.substr(rparen + 2));
    std::vector<std::string> fields;
    std::string tok;
    while (iss >> tok) fields.push_back(tok);
    if (fields.size() <= 12) return false;
    const uint64_t utime = std::stoull(fields[11]);
    const uint64_t stime = std::stoull(fields[12]);
    const long ticks = ::sysconf(_SC_CLK_TCK);
    if (ticks <= 0) return false;
    out_cpu_ms = (static_cast<double>(utime + stime) * 1000.0) / static_cast<double>(ticks);
    return true;
}

int count_zombie_children_of(pid_t parent_pid) {
    int zombies = 0;
    DIR* dir = ::opendir("/proc");
    if (!dir) return -1;
    while (struct dirent* ent = ::readdir(dir)) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        std::ifstream f(std::string("/proc/") + ent->d_name + "/stat");
        std::string line;
        if (!f || !std::getline(f, line)) continue;
        const size_t rparen = line.rfind(')');
        if (rparen == std::string::npos || rparen + 2 >= line.size()) continue;
        std::istringstream iss(line.substr(rparen + 2));
        char state = '?';
        pid_t ppid = -1;
        if ((iss >> state >> ppid) && ppid == parent_pid && state == 'Z') {
            ++zombies;
        }
    }
    ::closedir(dir);
    return zombies;
}

bool wait_for_output_substring(DaemonClient& client,
                               const std::string& pane_id,
                               const std::string& needle,
                               std::string& accum,
                               int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (accum.find(needle) == std::string::npos) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return false;
        const int rem = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        int rc = client.poll_events(std::min(rem, 50), [&](const DaemonEvent& ev) {
            if (ev.type == "pane.output" && ev.pane_id == pane_id) {
                accum += ev.data;
            }
        });
        if (rc < 0) return false;
    }
    return true;
}

void test_protocol_and_security_units() {
    std::printf("=== 1. Protocol, Base64, LineFramer & SO_PEERCRED Unit Checks ===\n");

    // Base64 round-trip across all 256 byte values
    std::string all_bytes;
    all_bytes.reserve(256);
    for (int i = 0; i < 256; ++i) all_bytes.push_back(static_cast<char>(i));
    std::string b64 = base64_encode(all_bytes);
    std::string dec;
    CHECK(base64_decode(b64, dec) && dec == all_bytes, "base64 round-trip for all 256 binary byte values");

    std::string bad_dec;
    CHECK(!base64_decode("not!valid", bad_dec), "base64 rejects invalid characters/lengths");

    // LineFramer partial + coalesced frames
    LineFramer framer(128);
    std::vector<std::string> lines;
    CHECK(framer.feed("{\"type\":\"hel", lines) == LineFramer::Status::Ok && lines.empty(),
          "LineFramer buffers partial frame without emitting");
    CHECK(framer.feed("lo\"}\n{\"type\":\"ok\"}\n{\"type\":\"p", lines) == LineFramer::Status::Ok &&
              lines.size() == 2 && lines[0] == "{\"type\":\"hello\"}" && lines[1] == "{\"type\":\"ok\"}",
          "LineFramer handles coalesced frames and preserves trailing partial");
    lines.clear();
    CHECK(framer.feed("ing\"}\n", lines) == LineFramer::Status::Ok &&
              lines.size() == 1 && lines[0] == "{\"type\":\"ping\"}",
          "LineFramer finishes split frame cleanly");

    // LineFramer 4 MiB / max cap enforcement
    std::string huge(200, 'A');
    lines.clear();
    CHECK(framer.feed(huge, lines) == LineFramer::Status::FrameTooLarge,
          "LineFramer enforces max frame size cap safely");

    // SO_PEERCRED UID verification logic
    const uid_t me = ::geteuid();
    CHECK(MakoDaemon::verify_peer_uid(me, me), "SO_PEERCRED accepts matching UID");
    CHECK(!MakoDaemon::verify_peer_uid(me + 1, me), "SO_PEERCRED rejects mismatched UID");

    // HIGH-1 regression: ensure_private_socket_dir rejects symlinks, non-dirs, shared /tmp,
    // and hardens loose owned dirs via fchmod without following symlinks.
    const std::string sec_base = "/tmp/mako_f1a_sec_" + std::to_string(::getpid());
    const std::string sec_target = sec_base + "/real_dir";
    const std::string sec_symlink = sec_base + "/sym_dir";
    const std::string sec_regfile = sec_base + "/not_a_dir";
    const std::string sec_loose = sec_base + "/loose_dir";
    (void)::mkdir(sec_base.c_str(), 0700);
    (void)::mkdir(sec_target.c_str(), 0755);
    (void)::chmod(sec_target.c_str(), 0755);
    (void)::unlink(sec_symlink.c_str());
    const bool sym_ok = (::symlink(sec_target.c_str(), sec_symlink.c_str()) == 0);
    CHECK(sym_ok, "created symlink fixture for HIGH-1 symlink-rejection test");

    std::string dir_err;
    CHECK(!ensure_private_socket_dir(sec_symlink, dir_err),
          "HIGH-1: ensure_private_socket_dir rejects symlink directory");
    struct stat tgt_st{};
    CHECK(::lstat(sec_target.c_str(), &tgt_st) == 0 && ((tgt_st.st_mode & 0777) == 0755),
          "HIGH-1: symlink target permissions untouched (no chmod through symlink)");

    // Also verify MakoDaemon::start refuses a symlink parent directory
    {
        DaemonConfig bad_cfg;
        bad_cfg.socket_path = sec_symlink + "/daemon.sock";
        bad_cfg.handle_signals = false;
        MakoDaemon bad_daemon(bad_cfg);
        std::string start_err;
        CHECK(!bad_daemon.start(&start_err),
              "HIGH-1: MakoDaemon::start refuses symlink socket parent dir");
    }

    // Reject regular file and shared /tmp
    {
        std::ofstream f(sec_regfile);
        f << "x";
    }
    CHECK(!ensure_private_socket_dir(sec_regfile, dir_err),
          "HIGH-1: ensure_private_socket_dir rejects regular file");
    CHECK(!ensure_private_socket_dir("/tmp", dir_err),
          "HIGH-1: ensure_private_socket_dir refuses shared /tmp directory");

    // Harden loose owned directory via fchmod(dirfd, 0700)
    (void)::mkdir(sec_loose.c_str(), 0755);
    (void)::chmod(sec_loose.c_str(), 0755);
    CHECK(ensure_private_socket_dir(sec_loose, dir_err),
          "HIGH-1: ensure_private_socket_dir accepts owned loose directory");
    struct stat loose_st{};
    CHECK(::lstat(sec_loose.c_str(), &loose_st) == 0 && ((loose_st.st_mode & 0777) == 0700),
          "HIGH-1: owned loose directory hardened to 0700 via fchmod");

    // Cleanup security fixtures
    (void)::unlink(sec_symlink.c_str());
    (void)::unlink(sec_regfile.c_str());
    (void)::rmdir(sec_target.c_str());
    (void)::rmdir(sec_loose.c_str());
    (void)::rmdir(sec_base.c_str());
}

} // namespace

int main(int argc, char** argv) {
    (void)argc;
    ::signal(SIGPIPE, SIG_IGN);

    test_protocol_and_security_units();

    const std::string daemon_bin = find_daemon_binary(argv[0]);
    const std::string tmp_dir = "/tmp/mako_f1a_test_" + std::to_string(::getpid());
    const std::string sock_dir = tmp_dir + "/run";
    const std::string sock_path = sock_dir + "/daemon.sock";

    // Pre-create a stale socket to verify stale socket cleanup
    ::mkdir(tmp_dir.c_str(), 0700);
    ::mkdir(sock_dir.c_str(), 0755); // intentionally loose, daemon must tighten to 0700
    {
        int stale = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (stale >= 0) {
            struct sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
            (void)::bind(stale, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
            ::close(stale); // leaves stale socket file on disk
        }
    }

    std::printf("=== 2. Spawn Real mako-daemon Process & Verify Socket Permissions ===\n");
    const auto cleanup_tmp = [&]() {
        (void)::unlink(sock_path.c_str());
        (void)::unlink((sock_path + ".lock").c_str());
        (void)::rmdir(sock_dir.c_str());
        (void)::rmdir(tmp_dir.c_str());
    };
    const auto kill_daemon_if_running = [&](pid_t dpid) {
        if (dpid > 0) {
            ::kill(dpid, SIGKILL);
            ::waitpid(dpid, nullptr, 0);
        }
    };

    pid_t daemon_pid = ::fork();
    if (daemon_pid < 0) {
        CHECK(false, "forked real mako-daemon process (fork failed)");
        cleanup_tmp();
        return 1;
    }
    if (daemon_pid == 0) {
        std::vector<char*> args;
        std::string a0 = daemon_bin;
        std::string a1 = "--socket";
        std::string a2 = sock_path;
        std::string a3 = "--foreground";
        args.push_back(a0.data());
        args.push_back(a1.data());
        args.push_back(a2.data());
        args.push_back(a3.data());
        args.push_back(nullptr);
        ::execv(daemon_bin.c_str(), args.data());
        std::perror("execv mako-daemon");
        _exit(127);
    }

    CHECK(daemon_pid > 0, "forked real mako-daemon process");
    const bool ready = wait_for_socket(sock_path, 3000);
    CHECK(ready, "mako-daemon cleaned stale socket and is accepting AF_UNIX connections");
    if (!ready) {
        kill_daemon_if_running(daemon_pid);
        cleanup_tmp();
        return 1;
    }

    // HIGH-2 regression: second MakoDaemon on same socket path must fail immediately via flock
    {
        DaemonConfig dup_cfg;
        dup_cfg.socket_path = sock_path;
        dup_cfg.handle_signals = false;
        MakoDaemon dup_daemon(dup_cfg);
        std::string dup_err;
        CHECK(!dup_daemon.start(&dup_err) &&
                  dup_err.find("already holds lock") != std::string::npos,
              "HIGH-2: concurrent MakoDaemon fails immediately via exclusive flock without racing");
    }

    struct stat dir_st{};
    struct stat sock_st{};
    CHECK(::stat(sock_dir.c_str(), &dir_st) == 0 && ((dir_st.st_mode & 0777) == 0700),
          "socket parent directory hardened to 0700");
    CHECK(::lstat(sock_path.c_str(), &sock_st) == 0 && S_ISSOCK(sock_st.st_mode) &&
              ((sock_st.st_mode & 0777) == 0600),
          "AF_UNIX socket permissions hardened to 0600");

    std::printf("=== 3. Client A Subprocess -> Real PTY Shell -> SIGKILL Crash Simulation ===\n");
    int info_pipe[2] = {-1, -1};
    const bool pipe_ok = (::pipe(info_pipe) == 0);
    CHECK(pipe_ok, "created pipe for Client A handoff");
    if (!pipe_ok) {
        kill_daemon_if_running(daemon_pid);
        cleanup_tmp();
        return 1;
    }

    pid_t client_a_pid = ::fork();
    if (client_a_pid < 0) {
        ::close(info_pipe[0]);
        ::close(info_pipe[1]);
        CHECK(false, "forked Client A subprocess (fork failed)");
        kill_daemon_if_running(daemon_pid);
        cleanup_tmp();
        return 1;
    }
    if (client_a_pid == 0) {
        ::close(info_pipe[0]);
        DaemonClient ca;
        WelcomeInfo w;
        std::string err;
        if (!ca.connect(sock_path, "client-A", 80, 24, &w, &err)) {
            std::fprintf(stderr, "Client A connect failed: %s\n", err.c_str());
            _exit(10);
        }

        // Verify SO_PEERCRED from client side as well
        struct ucred cred{};
        socklen_t clen = sizeof(cred);
        if (::getsockopt(ca.fd(), SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 ||
            cred.uid != ::geteuid() || cred.pid != daemon_pid) {
            std::fprintf(stderr, "Client A SO_PEERCRED mismatch\n");
            _exit(11);
        }

        std::string space_id;
        if (!ca.create_space("mako-v4", "/tmp", "feat/v4-f1a-daemon", space_id, &err)) {
            std::fprintf(stderr, "Client A create_space failed: %s\n", err.c_str());
            _exit(12);
        }

        std::string pane_id;
        int shell_pid = -1;
        if (!ca.create_pane(space_id, "main-sh", {"/bin/sh"}, "/tmp", 80, 24, {},
                            pane_id, shell_pid, &err)) {
            std::fprintf(stderr, "Client A create_pane failed: %s\n", err.c_str());
            _exit(13);
        }

        if (!ca.send_input(pane_id, "export MARKER=MAKO_ALIVE_42; printf 'READY_%s\\n' A\n", &err)) {
            std::fprintf(stderr, "Client A send_input failed: %s\n", err.c_str());
            _exit(14);
        }

        std::string accum;
        if (!wait_for_output_substring(ca, pane_id, "READY_A", accum, 3000)) {
            std::fprintf(stderr, "Client A did not receive READY_A over push stream (got: %s)\n",
                         accum.c_str());
            _exit(15);
        }

        // Report IDs to parent, then sit connected waiting to be SIGKILLed
        std::string payload = space_id + "\n" + pane_id + "\n" + std::to_string(shell_pid) + "\n";
        ssize_t wn = ::write(info_pipe[1], payload.data(), payload.size());
        (void)wn;
        ::close(info_pipe[1]);

        while (true) {
            ::pause();
        }
    }

    ::close(info_pipe[1]);
    std::string handoff;
    char pbuf[256];
    ssize_t rn = 0;
    while ((rn = ::read(info_pipe[0], pbuf, sizeof(pbuf))) > 0) {
        handoff.append(pbuf, static_cast<size_t>(rn));
    }
    ::close(info_pipe[0]);

    std::string space_id, pane_id;
    int shell_pid = -1;
    {
        std::istringstream iss(handoff);
        std::getline(iss, space_id);
        std::getline(iss, pane_id);
        std::string pid_str;
        std::getline(iss, pid_str);
        if (!pid_str.empty()) shell_pid = std::stoi(pid_str);
    }

    CHECK(!space_id.empty() && !pane_id.empty() && shell_pid > 0,
          "Client A connected, verified SO_PEERCRED, spawned /bin/sh PTY, and received READY_A");

    // Simulate hard SSH drop / client crash with SIGKILL! (CRITICAL-1: guard pid > 0)
    CHECK(client_a_pid > 0 && ::kill(client_a_pid, SIGKILL) == 0,
          "sent SIGKILL to Client A subprocess");
    int ca_status = 0;
    CHECK(client_a_pid > 0 && ::waitpid(client_a_pid, &ca_status, 0) == client_a_pid &&
              WIFSIGNALED(ca_status) && WTERMSIG(ca_status) == SIGKILL,
          "Client A confirmed terminated by SIGKILL");

    std::this_thread::sleep_for(std::chrono::milliseconds(60));

    std::printf("=== 4. Client B Reattach -> Verify PTY Survival, Scrollback & Live I/O ===\n");
    CHECK(shell_pid > 0 && ::kill(shell_pid, 0) == 0,
          "PTY shell PID is STILL ALIVE after Client A SIGKILL");

    DaemonClient cb;
    WelcomeInfo welcome;
    std::string err;
    CHECK(cb.connect(sock_path, "client-B", 100, 30, &welcome, &err),
          "Client B connected to same daemon socket and completed hello/welcome");
    CHECK(welcome.daemon_pid == daemon_pid, "welcome reports exact running daemon PID");
    CHECK(welcome.active_pane_id == pane_id, "welcome preserves active_pane_id across detach");
    CHECK(welcome.spaces.is_array() && !welcome.spaces.as_arr().empty(),
          "welcome restores existing spaces list");

    ScrollbackResult sb;
    CHECK(cb.get_scrollback(pane_id, sb, kDefaultScrollbackBytes, &err),
          "Client B fetched pane.scrollback");
    CHECK(sb.alive && sb.pid == shell_pid, "scrollback reports pane alive with original shell PID");
    CHECK(sb.data.find("READY_A") != std::string::npos,
          "scrollback contains READY_A captured before Client A died");

    CHECK(cb.send_input(pane_id, "echo $MARKER && echo AFTER_REATTACH\n", &err),
          "Client B sent live command to surviving PTY shell");
    std::string live_out;
    // Wait specifically for evaluated "$MARKER" (never present in echoed input)
    // followed by evaluated "AFTER_REATTACH" output.
    bool got_marker = false;
    bool got_after_after_marker = false;
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!got_after_after_marker && std::chrono::steady_clock::now() < deadline) {
            int rc = cb.poll_events(50, [&](const DaemonEvent& ev) {
                if (ev.type == "pane.output" && ev.pane_id == pane_id) {
                    live_out += ev.data;
                }
            });
            if (rc < 0) break;
            const size_t mpos = live_out.find("MAKO_ALIVE_42");
            if (mpos != std::string::npos) {
                got_marker = true;
                if (live_out.find("AFTER_REATTACH", mpos) != std::string::npos) {
                    got_after_after_marker = true;
                }
            }
        }
    }
    CHECK(got_marker,
          "surviving shell preserved env var MARKER=MAKO_ALIVE_42 across SIGKILL detach");
    CHECK(got_after_after_marker,
          "Client B received AFTER_REATTACH live via push stream after MAKO_ALIVE_42");

    std::printf("=== 5. Test pane.resize (TIOCSWINSZ) ===\n");
    CHECK(cb.resize_pane(pane_id, 132, 42, &err), "pane.resize(132x42) succeeded");
    CHECK(cb.send_input(pane_id, "stty size\n", &err), "sent stty size after resize");
    std::string resize_out;
    CHECK(wait_for_output_substring(cb, pane_id, "42 132", resize_out, 3000),
          "PTY kernel winsize updated to 42 rows x 132 cols (verified by stty size)");

    std::printf("=== 6. Test pane.close & Natural Exit -> 0 Zombie Processes ===\n");
    CHECK(cb.close_pane(pane_id, &err), "pane.close succeeded");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(shell_pid > 0 && ::kill(shell_pid, 0) != 0 && errno == ESRCH,
          "closed PTY shell process is completely gone (ESRCH)");
    CHECK(count_zombie_children_of(daemon_pid) == 0,
          "daemon has 0 zombie processes after pane.close");

    // Also test natural child exit -> pane.exited push notification + 0 zombies
    std::string short_pane;
    int short_pid = -1;
    CHECK(cb.create_pane(space_id, "short", {"/bin/sh", "-c", "echo SHORT_DONE; exit 7"},
                         "/tmp", 80, 24, {}, short_pane, short_pid, &err),
          "spawned short-lived PTY pane (exit 7)");
    bool saw_short_out = false;
    bool saw_exited = false;
    int got_exit_code = -1;
    {
        std::string buf;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while ((!saw_short_out || !saw_exited) && std::chrono::steady_clock::now() < deadline) {
            cb.poll_events(50, [&](const DaemonEvent& ev) {
                if (ev.type == "pane.output" && ev.pane_id == short_pane) {
                    buf += ev.data;
                    if (buf.find("SHORT_DONE") != std::string::npos) saw_short_out = true;
                } else if (ev.type == "pane.exited" && ev.pane_id == short_pane) {
                    saw_exited = true;
                    got_exit_code = ev.exit_code;
                }
            });
        }
    }
    CHECK(saw_short_out, "received output from short-lived PTY before exit");
    CHECK(saw_exited && got_exit_code == 7, "received pane.exited push event with exit_code=7");
    CHECK(count_zombie_children_of(daemon_pid) == 0,
          "daemon has 0 zombie processes after natural PTY exit (SIGCHLD signalfd reap)");
    CHECK(cb.close_pane(short_pane, &err), "cleaned up exited pane");

    // HIGH-3 regression: PTY child writes >128 KiB (~160 KiB) and exits immediately.
    // Must drain full output to true EOF/EIO without truncating final bytes on EPOLLHUP/SIGCHLD.
    std::printf("=== 6b. HIGH-3 Regression: >128 KiB (~160 KiB) Burst + Immediate Exit Drain ===\n");
    std::string burst_pane;
    int burst_pid = -1;
    const std::string burst_cmd =
        "awk 'BEGIN{"
        "for(i=0;i<2900;i++) printf \"LINE_%04d_ABCDEFGHIJKLMNOPQRSTUVWXYZ01234567890123456789\\n\", i;"
        "printf \"TAIL_SENTINEL_160K_OK\\n\""
        "}'";
    CHECK(cb.create_pane(space_id, "burst160k", {"/bin/sh", "-c", burst_cmd},
                         "/tmp", 80, 24, {}, burst_pane, burst_pid, &err),
          "HIGH-3: spawned 160 KiB burst + immediate-exit PTY pane");
    std::string burst_buf;
    bool burst_exited = false;
    int burst_exit_code = -1;
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!burst_exited && std::chrono::steady_clock::now() < deadline) {
            cb.poll_events(50, [&](const DaemonEvent& ev) {
                if (ev.type == "pane.output" && ev.pane_id == burst_pane) {
                    burst_buf += ev.data;
                } else if (ev.type == "pane.exited" && ev.pane_id == burst_pane) {
                    burst_exited = true;
                    burst_exit_code = ev.exit_code;
                }
            });
        }
        // Scoop any queued trailing events already in client buffer
        cb.poll_events(20, [&](const DaemonEvent& ev) {
            if (ev.type == "pane.output" && ev.pane_id == burst_pane) {
                burst_buf += ev.data;
            }
        });
    }
    std::printf("  [INFO] HIGH-3 160 KiB burst received %zu bytes\n", burst_buf.size());
    CHECK(burst_exited && burst_exit_code == 0,
          "HIGH-3: 160 KiB burst child exited cleanly with code 0");
    CHECK(burst_buf.size() >= 168000u,
          "HIGH-3: received full >160 KiB PTY output stream without 64 KiB truncation");
    CHECK(burst_buf.find("LINE_0000_") != std::string::npos &&
              burst_buf.find("LINE_1450_") != std::string::npos &&
              burst_buf.find("LINE_2899_") != std::string::npos &&
              burst_buf.find("TAIL_SENTINEL_160K_OK") != std::string::npos,
          "HIGH-3: head, mid, last numbered line, and tail sentinel all arrived intact");
    ScrollbackResult burst_sb;
    CHECK(cb.get_scrollback(burst_pane, burst_sb, kDefaultScrollbackBytes, &err) &&
              burst_sb.data.find("TAIL_SENTINEL_160K_OK") != std::string::npos,
          "HIGH-3: scrollback also preserves tail sentinel completely");
    CHECK(count_zombie_children_of(daemon_pid) == 0,
          "HIGH-3: 0 zombie processes after 160 KiB burst exit");
    CHECK(cb.close_pane(burst_pane, &err), "HIGH-3: cleaned up burst pane");

    StatusInfo st_info{};
    CHECK(cb.get_status(st_info, &err) && st_info.daemon_pid == daemon_pid &&
              st_info.clients == 1 && st_info.panes == 0,
          "status.get returns accurate daemon telemetry");
    CHECK(cb.detach(&err), "Client B detached cleanly");

    std::printf("=== 7. Idle CPU Check (500 ms epoll_wait sleep) ===\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // let detach finish
    double cpu_before_ms = 0.0;
    double cpu_after_ms  = 0.0;
    const bool r1 = read_proc_cpu_ms(daemon_pid, cpu_before_ms);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const bool r2 = read_proc_cpu_ms(daemon_pid, cpu_after_ms);
    const double cpu_delta_ms = cpu_after_ms - cpu_before_ms;
    const double cpu_pct = (cpu_delta_ms / 500.0) * 100.0;
    std::printf("  [INFO] Daemon idle CPU over 500 ms wall: %.3f ms (%.3f%%)\n",
                cpu_delta_ms, cpu_pct);
    CHECK(r1 && r2 && cpu_delta_ms < 2.0, "daemon consumes < 2 ms CPU in 500 ms idle (< 0.4%, ~0.0% idle)");

    std::printf("=== 8. Graceful Shutdown ===\n");
    DaemonClient cc;
    CHECK(cc.connect(sock_path, "client-C", 80, 24, nullptr, &err),
          "Client C connected for graceful shutdown");
    CHECK(cc.shutdown_daemon(&err), "shutdown IPC accepted");

    int d_status = 0;
    bool d_exited = false;
    if (daemon_pid > 0) {
        for (int i = 0; i < 100; ++i) {
            pid_t w = ::waitpid(daemon_pid, &d_status, WNOHANG);
            if (w == daemon_pid) {
                d_exited = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (!d_exited) {
            ::kill(daemon_pid, SIGKILL);
            ::waitpid(daemon_pid, &d_status, 0);
        }
    }
    CHECK(d_exited && WIFEXITED(d_status) && WEXITSTATUS(d_status) == 0,
          "mako-daemon exited cleanly with status 0");

    struct stat gone_st{};
    CHECK(::lstat(sock_path.c_str(), &gone_st) != 0 && errno == ENOENT,
          "mako-daemon unlinked AF_UNIX socket on clean shutdown");
    CHECK(::lstat((sock_path + ".lock").c_str(), &gone_st) != 0 && errno == ENOENT,
          "HIGH-2: mako-daemon unlinked flock file on clean shutdown");

    // Clean temp directory
    cleanup_tmp();

    std::printf("\n============================================\n");
    std::printf("F1A E2E Results: %d passed, %d failed\n", g_pass, g_fail);
    std::printf("============================================\n");
    return g_fail == 0 ? 0 : 1;
}
