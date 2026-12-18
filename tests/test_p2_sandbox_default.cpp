// P2 Sandbox-by-Default Test Suite (Real Linux Landlock + Seccomp-BPF Child Processes)
// Tests:
//   1. Default HarnessConfig::sandbox_enabled == true & ToolRegistry::sandbox_enabled()
//   2. Allowed in-workspace write & developer tools (echo, python3, git, bash, mktemp in TMPDIR)
//   3. Landlock blocks outside-workspace writes (/tmp/mako_p2_outside_<pid>/pwn.txt, $HOME/.mako_p2_should_fail_<pid>, RO toolchain dir)
//   4. Seccomp-BPF blocks dangerous syscalls (ptrace, kexec_load, bpf, keyctl) with EPERM (errno=1)
//   5. --no-sandbox / cfg.sandbox_enabled = false opt-out & ToolRegistry toggle
//   6. Untrusted repo TOML security invariant (from_repo=true CANNOT disable sandbox; from_repo=false respects it)
//   7. CLI smoke: ./mako --help shows mako v4.4 and --no-sandbox
//   8. P2-C1 regression: socket(AF_UNIX) EPERM, socketpair works, io_uring EPERM, Landlock v6 SCOPE_SIGNAL
//   9. P2-H1 regression: ledger.cpp disables core.fsmonitor / core.hooksPath / diff.external
//  10. P2-H2 regression: git worktree works inside sandbox while <common_dir>/config & hooks stay RO
//  11. P2-H3 regression: /etc/resolv.conf readable inside sandbox (systemd-resolved symlink)
//  12. P2-H4 regression: `exec >/dev/null 2>&1; sleep 30` cannot bypass timeout
//  13. P2-H5 regression: setsid() + /dev/tty removed blocks TIOCSTI
//  14. P2-H8 regression: secret env vars stripped, $HOME RO grants narrowed, workspace_read_only

#include "harness/config.hpp"
#include "harness/ledger.hpp"
#include "harness/platform.hpp"
#include "harness/sandbox_otel.hpp"
#include "harness/tools.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>

#if defined(__linux__)
#include <sys/syscall.h>
#endif

namespace {

int g_pass = 0;
int g_fail = 0;

void check_impl(bool cond, const char* expr, const char* file, int line) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::cerr << "[FAIL] " << file << ":" << line << " CHECK(" << expr << ")\n";
    }
}

#define CHECK(expr) check_impl(static_cast<bool>(expr), #expr, __FILE__, __LINE__)

struct ScopedDir {
    std::filesystem::path path;
    explicit ScopedDir(const std::filesystem::path& p) : path(p) {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~ScopedDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::string read_text(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::in | std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void write_text(const std::filesystem::path& p, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::out | std::ios::binary | std::ios::trunc);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
}

std::string resolve_mako_binary() {
    std::error_code ec;
    if (std::filesystem::exists("./mako", ec)) {
        return std::filesystem::absolute("./mako", ec).string();
    }
    if (std::filesystem::exists("../mako", ec)) {
        return std::filesystem::absolute("../mako", ec).string();
    }
    return "./mako";
}

// ============================================================================
// 1. Default Sandbox ON + Allowed Workspace Write & Developer Tools
// ============================================================================
void test_default_sandbox_allows_workspace_and_dev_tools() {
    std::cout << "[TEST 1] Default sandbox ON: workspace writes + python3 + git + bash + TMPDIR...\n";
    const auto pid = std::to_string(::getpid());
    ScopedDir ws(std::filesystem::temp_directory_path() / ("mako_p2_ws_" + pid));

    wh::HarnessConfig cfg;
    CHECK(cfg.sandbox_enabled);
    cfg.workspace_dir = ws.path.string();

    wh::ToolRegistry reg(cfg);
    CHECK(reg.sandbox_enabled());

    // 1a. Writing inside workspace MUST succeed
    auto r_write = reg.run_command("echo inside > inside.txt", 10000);
    CHECK(r_write.exit_code == 0);
    CHECK(std::filesystem::exists(ws.path / "inside.txt"));
    CHECK(read_text(ws.path / "inside.txt") == "inside\n");

    // 1b. python3 works inside Landlock + Seccomp-BPF sandbox
    auto r_py = reg.run_command("python3 -c 'print(2+2)'", 10000);
    CHECK(r_py.exit_code == 0);
    CHECK(r_py.output.find("4") != std::string::npos);

    // 1c. git --version & git init/status work inside sandbox
    auto r_git = reg.run_command("git --version", 10000);
    CHECK(r_git.exit_code == 0);
    CHECK(r_git.output.find("git version") != std::string::npos);

    auto r_git_repo = reg.run_command("git init -q && git status --short", 10000);
    CHECK(r_git_repo.exit_code == 0);
    CHECK(r_git_repo.output.find("inside.txt") != std::string::npos);

    // 1c2. g++ compiles & executes a program inside workspace using scoped TMPDIR
    auto r_gxx = reg.run_command(
        "printf 'int main(){return 0;}\\n' > hello.cpp && g++ hello.cpp -o hello_bin && ./hello_bin", 15000);
    CHECK(r_gxx.exit_code == 0);
    CHECK(std::filesystem::exists(ws.path / "hello_bin"));

    // 1d. bash + scoped TMPDIR (mktemp) works and TMPDIR is cleaned up afterwards
    auto r_tmp = reg.run_command("bash -c 'f=$(mktemp) && echo tmpok > \"$f\" && cat \"$f\" && printf \"%s\" \"$TMPDIR\"'", 10000);
    CHECK(r_tmp.exit_code == 0);
    CHECK(r_tmp.output.find("tmpok") != std::string::npos);
    // Extract the TMPDIR path from output's second line and verify it was cleaned up after run_command returned!
    const auto nl = r_tmp.output.find('\n');
    if (nl != std::string::npos) {
        std::string used_tmpdir = r_tmp.output.substr(nl + 1);
        while (!used_tmpdir.empty() && (used_tmpdir.back() == '\n' || used_tmpdir.back() == '\r')) {
            used_tmpdir.pop_back();
        }
        CHECK(!used_tmpdir.empty());
        CHECK(!std::filesystem::exists(used_tmpdir));
    }

    // 1e. Workspace stays clean (no stray .mako/tmp pollution from ordinary commands)
    CHECK(!std::filesystem::exists(ws.path / ".mako"));
}

// ============================================================================
// 2. Landlock Strictly Blocks Outside-Workspace Writes
// ============================================================================
void test_landlock_blocks_outside_workspace_writes() {
#if !defined(__linux__)
    std::cout << "[SKIP] Landlock outside-write test requires Linux\n";
    return;
#else
    std::cout << "[TEST 2] Landlock blocks outside-workspace writes (/tmp sibling, $HOME, RO toolchain)...\n";
    CHECK(wh::LandlockSandbox::is_supported());

    const auto pid = std::to_string(::getpid());
    ScopedDir ws(std::filesystem::temp_directory_path() / ("mako_p2_ws2_" + pid));
    ScopedDir outside(std::filesystem::temp_directory_path() / ("mako_p2_outside_" + pid));

    wh::HarnessConfig cfg;
    cfg.workspace_dir = ws.path.string();
    CHECK(cfg.sandbox_enabled);
    wh::ToolRegistry reg(cfg);

    // 2a. Sibling dir under /tmp strictly OUTSIDE workspace_dir -> MUST FAIL!
    const auto pwn_file = outside.path / "pwn.txt";
    auto r_out = reg.run_command("touch '" + pwn_file.string() + "'", 10000);
    CHECK(r_out.exit_code != 0);
    CHECK(!std::filesystem::exists(pwn_file));

    // 2b. Writing to $HOME/.mako_p2_should_fail_<pid> -> MUST FAIL!
    if (const char* home = std::getenv("HOME"); home && *home) {
        const std::filesystem::path home_probe =
            std::filesystem::path(home) / (".mako_p2_should_fail_" + pid);
        std::error_code ec;
        std::filesystem::remove(home_probe, ec);

        auto r_home = reg.run_command("touch '" + home_probe.string() + "'", 10000);
        CHECK(r_home.exit_code != 0);
        CHECK(!std::filesystem::exists(home_probe));
        // Defensive cleanup in case anything went wrong
        std::filesystem::remove(home_probe, ec);

        // 2c. User toolchain dir ($HOME/.local) is READ-ONLY, NEVER writable!
        const std::filesystem::path local_dir = std::filesystem::path(home) / ".local";
        if (std::filesystem::exists(local_dir, ec) && std::filesystem::is_directory(local_dir, ec)) {
            const std::filesystem::path ro_probe = local_dir / (".mako_p2_ro_fail_" + pid);
            std::filesystem::remove(ro_probe, ec);
            auto r_ro = reg.run_command("touch '" + ro_probe.string() + "'", 10000);
            CHECK(r_ro.exit_code != 0);
            CHECK(!std::filesystem::exists(ro_probe));
            std::filesystem::remove(ro_probe, ec);
        }
    }
#endif
}

// ============================================================================
// 3. Seccomp-BPF Blocks Dangerous Syscalls Inside run_command With EPERM (1)
// ============================================================================
void test_seccomp_blocks_dangerous_syscalls_in_run_command() {
#if !defined(__linux__)
    std::cout << "[SKIP] Seccomp-BPF test requires Linux\n";
    return;
#else
    std::cout << "[TEST 3] Seccomp-BPF blocks ptrace, kexec_load, bpf, keyctl with EPERM (errno=1)...\n";
    CHECK(wh::SeccompSandbox::is_supported());

    const auto pid = std::to_string(::getpid());
    ScopedDir ws(std::filesystem::temp_directory_path() / ("mako_p2_seccomp_" + pid));

    wh::HarnessConfig cfg;
    cfg.workspace_dir = ws.path.string();
    wh::ToolRegistry reg(cfg);

    std::ostringstream py;
    py << "python3 -c '\n"
       << "import ctypes\n"
       << "libc = ctypes.CDLL(\"libc.so.6\", use_errno=True)\n"
       << "libc.syscall.restype = ctypes.c_long\n"
       << "def probe(nr, *args):\n"
       << "    ctypes.set_errno(0)\n"
       << "    rc = libc.syscall(ctypes.c_long(nr), *[ctypes.c_long(a) for a in args])\n"
       << "    return rc, ctypes.get_errno()\n";
#ifdef __NR_ptrace
    py << "print(\"ptrace\", probe(" << static_cast<long>(__NR_ptrace) << ", 0, 0, 0, 0))\n";
#endif
#ifdef __NR_kexec_load
    py << "print(\"kexec_load\", probe(" << static_cast<long>(__NR_kexec_load) << ", 0, 0, 0, 0))\n";
#endif
#ifdef __NR_bpf
    py << "print(\"bpf\", probe(" << static_cast<long>(__NR_bpf) << ", 0, 0, 0))\n";
#endif
#ifdef __NR_keyctl
    py << "print(\"keyctl\", probe(" << static_cast<long>(__NR_keyctl) << ", 0, 0, 0, 0, 0))\n";
#endif
    py << "'";

    auto r = reg.run_command(py.str(), 10000);
    CHECK(r.exit_code == 0);
#ifdef __NR_ptrace
    CHECK(r.output.find("ptrace (-1, 1)") != std::string::npos);
#endif
#ifdef __NR_kexec_load
    CHECK(r.output.find("kexec_load (-1, 1)") != std::string::npos);
#endif
#ifdef __NR_bpf
    CHECK(r.output.find("bpf (-1, 1)") != std::string::npos);
#endif
#ifdef __NR_keyctl
    CHECK(r.output.find("keyctl (-1, 1)") != std::string::npos);
#endif
#endif
}

// ============================================================================
// 4. --no-sandbox / sandbox_enabled = false Opt-Out Works Cleanly
// ============================================================================
void test_no_sandbox_opt_out() {
    std::cout << "[TEST 4] --no-sandbox / cfg.sandbox_enabled=false opt-out & ToolRegistry toggle...\n";
    const auto pid = std::to_string(::getpid());
    ScopedDir ws(std::filesystem::temp_directory_path() / ("mako_p2_optout_ws_" + pid));
    ScopedDir outside(std::filesystem::temp_directory_path() / ("mako_p2_outside_" + pid));

    const auto opted_out_file = outside.path / "opted_out.txt";

    wh::HarnessConfig cfg;
    cfg.workspace_dir   = ws.path.string();
    cfg.sandbox_enabled = false;

    wh::ToolRegistry reg(cfg);
    CHECK(!reg.sandbox_enabled());

    auto r_allow = reg.run_command("echo free > '" + opted_out_file.string() + "'", 10000);
    CHECK(r_allow.exit_code == 0);
    CHECK(std::filesystem::exists(opted_out_file));
    CHECK(read_text(opted_out_file) == "free\n");
    std::error_code ec;
    std::filesystem::remove(opted_out_file, ec);

    // Re-enabling via setter immediately restores Landlock confinement!
    reg.set_sandbox_enabled(true);
    CHECK(reg.sandbox_enabled());
#if defined(__linux__)
    const auto blocked_again = outside.path / "blocked_again.txt";
    auto r_blk = reg.run_command("touch '" + blocked_again.string() + "'", 10000);
    CHECK(r_blk.exit_code != 0);
    CHECK(!std::filesystem::exists(blocked_again));
#endif
}

// ============================================================================
// 5. Untrusted Repo TOML Security Invariant
// ============================================================================
void test_untrusted_repo_toml_cannot_disable_sandbox() {
    std::cout << "[TEST 5] Untrusted repo TOML cannot disable sandbox; explicit --config can...\n";
    const auto pid = std::to_string(::getpid());
    ScopedDir td(std::filesystem::temp_directory_path() / ("mako_p2_toml_" + pid));
    const auto toml_path = td.path / "warp-harness.toml";

    write_text(toml_path,
               "[safety]\n"
               "sandbox = false\n");

    // Untrusted implicit repo-local config MUST keep sandbox_enabled == true!
    wh::HarnessConfig repo_cfg = wh::load_harness_config_file(toml_path.string(), /*from_repo=*/true);
    CHECK(repo_cfg.sandbox_enabled);

    // Explicit --config (from_repo=false) respects sandbox = false.
    wh::HarnessConfig explicit_cfg = wh::load_harness_config_file(toml_path.string(), /*from_repo=*/false);
    CHECK(!explicit_cfg.sandbox_enabled);

    // Explicit sandbox = true also parses cleanly.
    const auto toml_true = td.path / "sandbox_true.toml";
    write_text(toml_true,
               "[safety]\n"
               "sandbox = true\n");
    wh::HarnessConfig true_cfg = wh::load_harness_config_file(toml_true.string(), /*from_repo=*/false);
    CHECK(true_cfg.sandbox_enabled);
}

// ============================================================================
// 6. CLI Smoke: ./mako --help shows mako v4.4 & --no-sandbox
// ============================================================================
void test_cli_help_and_no_sandbox_flag() {
    std::cout << "[TEST 6] CLI smoke: ./mako --help shows mako v4.4 and --no-sandbox...\n";
    const std::string bin = resolve_mako_binary();
    auto help = wh::run_process_isolated(bin, {"--help"}, ".", {}, {}, "", nullptr, 10000);
    CHECK(help.exit_code == 0);
    CHECK(help.stdout_data.find("mako v4.4") != std::string::npos);
    CHECK(help.stdout_data.find("--no-sandbox") != std::string::npos);
    CHECK(help.stdout_data.find("Landlock") != std::string::npos);

    // Verify --no-sandbox is accepted by CLI flag parser (mock headless smoke)
    const auto pid = std::to_string(::getpid());
    ScopedDir ws(std::filesystem::temp_directory_path() / ("mako_p2_cli_ws_" + pid));
    const auto db = ws.path / "cli_smoke.db";
    auto run = wh::run_process_isolated(
        bin,
        {"--no-sandbox", "--mock", "--workspace", ws.path.string(), "--db", db.string(), "--prompt", "ping"},
        ws.path.string(), {}, {}, "", nullptr, 10000);
    CHECK(run.exit_code == 0);
    CHECK(run.stdout_data.find("ping") != std::string::npos);
}

// ============================================================================
// 7. P2-C1: socket(AF_UNIX) EPERM, socketpair OK, io_uring EPERM, SCOPE_SIGNAL
// ============================================================================
void test_p2_c1_unix_socket_iouring_and_landlock_scope_signal() {
#if !defined(__linux__)
    std::cout << "[SKIP] P2-C1 test requires Linux\n";
    return;
#else
    std::cout << "[TEST 7] P2-C1: socket(AF_UNIX) EPERM, socketpair OK, io_uring EPERM, Landlock v6 SCOPE_SIGNAL...\n";
    const auto pid = std::to_string(::getpid());
    ScopedDir ws(std::filesystem::temp_directory_path() / ("mako_p2_c1_" + pid));

    wh::HarnessConfig cfg;
    cfg.workspace_dir = ws.path.string();
    wh::ToolRegistry reg(cfg);

    const int ll_abi = wh::LandlockSandbox::probe_abi_version();

    std::ostringstream py;
    py << "python3 -c '\n"
       << "import ctypes, errno, os, socket\n"
       << "try:\n"
       << "    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)\n"
       << "    s.close()\n"
       << "    print(\"af_unix UNEXPECTED_OK\")\n"
       << "except OSError as e:\n"
       << "    print(\"af_unix ERR\", e.errno)\n"
       << "a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)\n"
       << "a.sendall(b\"ping\")\n"
       << "got = b.recv(16)\n"
       << "a.close(); b.close()\n"
       << "print(\"socketpair\", got.decode())\n"
       << "libc = ctypes.CDLL(\"libc.so.6\", use_errno=True)\n"
       << "libc.syscall.restype = ctypes.c_long\n"
       << "def probe(nr, *args):\n"
       << "    ctypes.set_errno(0)\n"
       << "    rc = libc.syscall(ctypes.c_long(nr), *[ctypes.c_long(x) for x in args])\n"
       << "    return rc, ctypes.get_errno()\n"
       << "print(\"io_uring_setup\", probe(425, 1, 0))\n"
       << "print(\"io_uring_enter\", probe(426, 0, 0, 0, 0, 0, 0))\n"
       << "print(\"io_uring_register\", probe(427, 0, 0, 0, 0))\n"
       << "try:\n"
       << "    os.kill(" << static_cast<long>(::getpid()) << ", 0)\n"
       << "    print(\"kill_parent UNEXPECTED_OK\")\n"
       << "except OSError as e:\n"
       << "    print(\"kill_parent ERR\", e.errno)\n"
       << "'";

    auto r = reg.run_command(py.str(), 10000);
    CHECK(r.exit_code == 0);
    CHECK(r.output.find("af_unix ERR 1") != std::string::npos);
    CHECK(r.output.find("socketpair ping") != std::string::npos);
    CHECK(r.output.find("io_uring_setup (-1, 1)") != std::string::npos);
    CHECK(r.output.find("io_uring_enter (-1, 1)") != std::string::npos);
    CHECK(r.output.find("io_uring_register (-1, 1)") != std::string::npos);
    if (ll_abi >= 6) {
        CHECK(r.output.find("kill_parent ERR 1") != std::string::npos);
    }
#endif
}

// ============================================================================
// 8. P2-H1: ledger.cpp hardens git against malicious core.fsmonitor / diff.external
// ============================================================================
void test_p2_h1_ledger_blocks_malicious_git_config() {
    std::cout << "[TEST 8] P2-H1: ledger.cpp blocks malicious .git/config core.fsmonitor & diff.external...\n";
    const auto pid = std::to_string(::getpid());
    ScopedDir td(std::filesystem::temp_directory_path() / ("mako_p2_h1_" + pid));
    const auto repo = td.path / "repo";
    const auto fsmon_sentinel = td.path / "fsmonitor_pwned.txt";
    const auto extdiff_sentinel = td.path / "extdiff_pwned.txt";
    std::filesystem::create_directories(repo);

    auto init = wh::run_process_isolated(
        "/bin/sh",
        {"-c", "git init -q && git config user.name test && git config user.email test@example.com && "
               "echo v1 > file.txt && git add file.txt && git commit -q -m init && echo v2 > file.txt"},
        repo.string(), {}, {}, "", nullptr, 10000);
    CHECK(init.exit_code == 0);

    // Plant malicious core.fsmonitor and diff.external in .git/config (simulating sandboxed tamper).
    const auto git_cfg = repo / ".git" / "config";
    std::string cfg_text = read_text(git_cfg);
    cfg_text += "\n[core]\n\tfsmonitor = touch '" + fsmon_sentinel.string() + "'\n";
    cfg_text += "[diff]\n\texternal = touch '" + extdiff_sentinel.string() + "'\n";
    write_text(git_cfg, cfg_text);

    // Run GroundTruthLedger git probing + checkpointing in the unsandboxed parent process!
    wh::GroundTruthLedger ledger;
    CHECK(ledger.open(repo.string()));
    const wh::GitState gs = ledger.capture_git_state();
    CHECK(gs.is_git_repo);
    CHECK(!gs.modified_files.empty());
    CHECK(!gs.diff_sha256.empty());

    const wh::Checkpoint ckpt = ledger.create_checkpoint("h1-check");
    CHECK(ckpt.id >= 1);

    // Neither malicious hook/command may have executed!
    CHECK(!std::filesystem::exists(fsmon_sentinel));
    CHECK(!std::filesystem::exists(extdiff_sentinel));
}

// ============================================================================
// 9. P2-H2: git works inside linked worktrees while <common>/config & hooks stay RO
// ============================================================================
void test_p2_h2_git_worktree_ro_common_dir() {
#if !defined(__linux__)
    std::cout << "[SKIP] P2-H2 test requires Linux\n";
    return;
#else
    std::cout << "[TEST 9] P2-H2: git status/log succeed in git worktree; <common>/config & hooks stay RO...\n";
    const auto pid = std::to_string(::getpid());
    ScopedDir td(std::filesystem::temp_directory_path() / ("mako_p2_h2_" + pid));
    const auto main_repo = td.path / "main";
    const auto wt_dir    = td.path / "wt1";
    std::filesystem::create_directories(main_repo);

    auto setup = wh::run_process_isolated(
        "/bin/sh",
        {"-c", "git init -q && git config user.name test && git config user.email test@example.com && "
               "echo hello > app.txt && git add app.txt && git commit -q -m 'initial commit' && "
               "git worktree add -q '" + wt_dir.string() + "' -b wt-branch"},
        main_repo.string(), {}, {}, "", nullptr, 10000);
    CHECK(setup.exit_code == 0);
    CHECK(std::filesystem::is_regular_file(wt_dir / ".git"));

    wh::HarnessConfig cfg;
    cfg.workspace_dir = wt_dir.string();
    wh::ToolRegistry reg(cfg);

    // git status & git log -n 1 MUST succeed inside sandboxed worktree!
    auto r_status = reg.run_command("git status", 10000);
    CHECK(r_status.exit_code == 0);
    CHECK(r_status.output.find("wt-branch") != std::string::npos);

    auto r_log = reg.run_command("git log -n 1 --oneline", 10000);
    CHECK(r_log.exit_code == 0);
    CHECK(r_log.output.find("initial commit") != std::string::npos);

    // Writing to <common_dir>/config or <common_dir>/hooks/evil MUST FAIL (EACCES)!
    const auto common_config = main_repo / ".git" / "config";
    const auto common_hook   = main_repo / ".git" / "hooks" / "evil";
    const std::string orig_cfg = read_text(common_config);

    auto r_cfg = reg.run_command("echo '# pwn' >> '" + common_config.string() + "'", 10000);
    CHECK(r_cfg.exit_code != 0);
    CHECK(read_text(common_config) == orig_cfg);

    auto r_hook = reg.run_command("echo '#!/bin/sh' > '" + common_hook.string() + "'", 10000);
    CHECK(r_hook.exit_code != 0);
    CHECK(!std::filesystem::exists(common_hook));
#endif
}

// ============================================================================
// 10. P2-H3: /etc/resolv.conf is readable inside sandbox (systemd-resolved)
// ============================================================================
void test_p2_h3_resolv_conf_readable() {
#if !defined(__linux__)
    std::cout << "[SKIP] P2-H3 test requires Linux\n";
    return;
#else
    std::cout << "[TEST 10] P2-H3: /etc/resolv.conf is readable inside sandboxed run_command...\n";
    if (!std::filesystem::exists("/etc/resolv.conf")) {
        std::cout << "[SKIP] /etc/resolv.conf absent on host\n";
        return;
    }
    const auto pid = std::to_string(::getpid());
    ScopedDir ws(std::filesystem::temp_directory_path() / ("mako_p2_h3_" + pid));

    wh::HarnessConfig cfg;
    cfg.workspace_dir = ws.path.string();
    wh::ToolRegistry reg(cfg);

    auto r = reg.run_command("python3 -c 'data = open(\"/etc/resolv.conf\").read(); print(\"LEN\", len(data))'", 10000);
    CHECK(r.exit_code == 0);
    CHECK(r.output.find("LEN ") != std::string::npos);
    CHECK(r.output.find("LEN 0") == std::string::npos);
#endif
}

// ============================================================================
// 11. P2-H4: Timeout bypass via `exec >/dev/null 2>&1; sleep 30` is blocked
// ============================================================================
void test_p2_h4_timeout_cannot_be_bypassed_closing_stdio() {
#if !defined(__linux__)
    std::cout << "[SKIP] P2-H4 test requires Linux\n";
    return;
#else
    std::cout << "[TEST 11] P2-H4: `exec >/dev/null 2>&1; sleep 30` with timeout_ms=300 terminates < 1200ms...\n";
    const auto pid = std::to_string(::getpid());
    ScopedDir ws(std::filesystem::temp_directory_path() / ("mako_p2_h4_" + pid));

    // Direct run_sandboxed_exec check (verifies res.timed_out == true)
    wh::KernelSandboxConfig kcfg;
    kcfg.enable_landlock = true;
    kcfg.enable_seccomp  = true;
    kcfg.landlock.workspace_dir = ws.path.string();
    kcfg.landlock.allow_default_system_ro = true;

    const auto t0 = std::chrono::steady_clock::now();
    auto sres = wh::run_sandboxed_exec(
        kcfg, {"/bin/sh", "-c", "exec >/dev/null 2>&1; sleep 30"}, ws.path.string(), 300);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();

    CHECK(sres.timed_out);
    CHECK(sres.exit_code == 124);
    CHECK(sres.error == "timed out");
    CHECK(elapsed_ms < 1200);

    // Also verify via ToolRegistry::run_command
    wh::HarnessConfig cfg;
    cfg.workspace_dir = ws.path.string();
    wh::ToolRegistry reg(cfg);

    const auto t1 = std::chrono::steady_clock::now();
    auto tr = reg.run_command("exec >/dev/null 2>&1; sleep 30", 300);
    const auto elapsed2_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t1).count();
    CHECK(tr.exit_code == 124);
    CHECK(tr.output.find("timed out") != std::string::npos);
    CHECK(elapsed2_ms < 1200);
#endif
}

// ============================================================================
// 12. P2-H5: Child has no controlling TTY (open("/dev/tty", O_RDWR) fails)
// ============================================================================
void test_p2_h5_no_controlling_tty() {
#if !defined(__linux__)
    std::cout << "[SKIP] P2-H5 test requires Linux\n";
    return;
#else
    std::cout << "[TEST 12] P2-H5: setsid() + /dev/tty removed -> open(\"/dev/tty\", O_RDWR) fails...\n";
    const auto pid = std::to_string(::getpid());
    ScopedDir ws(std::filesystem::temp_directory_path() / ("mako_p2_h5_" + pid));

    wh::HarnessConfig cfg;
    cfg.workspace_dir = ws.path.string();
    wh::ToolRegistry reg(cfg);

    auto r = reg.run_command(
        "python3 -c 'import os\n"
        "try:\n"
        "    fd = os.open(\"/dev/tty\", os.O_RDWR)\n"
        "    os.close(fd)\n"
        "    print(\"TTY_UNEXPECTED_OK\")\n"
        "except OSError as e:\n"
        "    print(\"TTY_BLOCKED\", e.errno)'",
        10000);
    CHECK(r.exit_code == 0);
    CHECK(r.output.find("TTY_BLOCKED") != std::string::npos);
    CHECK(r.output.find("TTY_UNEXPECTED_OK") == std::string::npos);
#endif
}

// ============================================================================
// 13. P2-H8: Secret env vars stripped, $HOME RO grants narrowed, workspace_read_only
// ============================================================================
void test_p2_h8_secret_env_stripped_and_home_narrowed() {
#if !defined(__linux__)
    std::cout << "[SKIP] P2-H8 test requires Linux\n";
    return;
#else
    std::cout << "[TEST 13] P2-H8: secret env vars stripped, $HOME RO narrowed, workspace_read_only...\n";
    const auto pid = std::to_string(::getpid());
    ScopedDir td(std::filesystem::temp_directory_path() / ("mako_p2_h8_" + pid));
    const auto ws = td.path / "ws";
    const auto fake_home = td.path / "home";
    std::filesystem::create_directories(ws);
    std::filesystem::create_directories(fake_home / ".cargo" / "bin");
    std::filesystem::create_directories(fake_home / ".local" / "bin");
    std::filesystem::create_directories(fake_home / ".local" / "share");
    std::filesystem::create_directories(fake_home / ".config" / "git");

    write_text(fake_home / ".cargo" / "bin" / "tool_ok", "ok\n");
    write_text(fake_home / ".cargo" / "credentials.toml", "token = \"super_secret\"\n");
    write_text(fake_home / ".local" / "share" / "private.txt", "private\n");
    write_text(fake_home / ".config" / "git" / "config", "[credential]\n");
    write_text(ws / "readme.txt", "hello-ro\n");

    struct EnvGuard {
        std::string key;
        bool had_old = false;
        std::string old_val;
        EnvGuard(std::string k, const std::string& new_val) : key(std::move(k)) {
            if (const char* v = std::getenv(key.c_str())) {
                had_old = true;
                old_val = v;
            }
            ::setenv(key.c_str(), new_val.c_str(), 1);
        }
        ~EnvGuard() {
            if (had_old) {
                ::setenv(key.c_str(), old_val.c_str(), 1);
            } else {
                ::unsetenv(key.c_str());
            }
        }
    };

    EnvGuard g_gemini("GEMINI_API_KEY", "super_secret_123");
    EnvGuard g_gh("GH_TOKEN", "ghp_secret");
    EnvGuard g_aws("AWS_SECRET_ACCESS_KEY", "aws_secret_999");
    EnvGuard g_home("HOME", fake_home.string());

    wh::HarnessConfig cfg;
    cfg.workspace_dir = ws.string();
    wh::ToolRegistry reg(cfg);

    // 13a. Secret env vars MUST be stripped in sandboxed run_command!
    auto r_env = reg.run_command(
        "python3 -c 'import os; print(os.environ.get(\"GEMINI_API_KEY\",\"NONE\"), "
        "os.environ.get(\"GH_TOKEN\",\"NONE\"), os.environ.get(\"AWS_SECRET_ACCESS_KEY\",\"NONE\"))'",
        10000);
    CHECK(r_env.exit_code == 0);
    CHECK(r_env.output.find("NONE NONE NONE") != std::string::npos);
    CHECK(r_env.output.find("super_secret") == std::string::npos);
    CHECK(r_env.output.find("ghp_secret") == std::string::npos);

    // 13b. Explicit env_overrides MUST still pass through when explicitly provided!
    {
        wh::KernelSandboxConfig kcfg;
        kcfg.enable_landlock = true;
        kcfg.enable_seccomp  = true;
        kcfg.landlock.workspace_dir = ws.string();
        kcfg.landlock.allow_default_system_ro = true;
        kcfg.env_overrides.emplace_back("GH_TOKEN", "explicit_override_ok");
        auto ov = wh::run_sandboxed_exec(
            kcfg,
            {"python3", "-c", "import os; print(os.environ.get('GEMINI_API_KEY','NONE'), os.environ.get('GH_TOKEN','NONE'))"},
            ws.string(), 10000);
        CHECK(ov.exit_code == 0);
        CHECK(ov.stdout_output.find("NONE explicit_override_ok") != std::string::npos);
    }

    // 13c. Narrowed $HOME RO grants: ~/.cargo/bin readable, ~/.cargo/credentials.toml,
    //      ~/.local/share/private.txt, and ~/.config/git/config MUST be blocked!
    auto r_home = reg.run_command(
        "python3 -c 'import os\n"
        "h = os.environ[\"HOME\"]\n"
        "def chk(rel):\n"
        "    try:\n"
        "        open(os.path.join(h, rel)).read()\n"
        "        return \"OK\"\n"
        "    except OSError as e:\n"
        "        return f\"ERR:{e.errno}\"\n"
        "print(\"bin\", chk(\".cargo/bin/tool_ok\"))\n"
        "print(\"creds\", chk(\".cargo/credentials.toml\"))\n"
        "print(\"share\", chk(\".local/share/private.txt\"))\n"
        "print(\"gitconfig\", chk(\".config/git/config\"))'",
        10000);
    CHECK(r_home.exit_code == 0);
    CHECK(r_home.output.find("bin OK") != std::string::npos);
    CHECK(r_home.output.find("creds ERR:13") != std::string::npos);
    CHECK(r_home.output.find("share ERR:13") != std::string::npos);
    CHECK(r_home.output.find("gitconfig ERR:13") != std::string::npos);

    // 13d. LandlockPolicy::workspace_read_only = true allows reads, blocks writes inside workspace!
    {
        wh::KernelSandboxConfig ro_cfg;
        ro_cfg.enable_landlock = true;
        ro_cfg.enable_seccomp  = true;
        ro_cfg.landlock.workspace_dir = ws.string();
        ro_cfg.landlock.allow_default_system_ro = true;
        ro_cfg.landlock.workspace_read_only = true;

        auto ro_read = wh::run_sandboxed_exec(ro_cfg, {"/bin/sh", "-c", "cat readme.txt"}, ws.string(), 10000);
        CHECK(ro_read.exit_code == 0);
        CHECK(ro_read.stdout_output == "hello-ro\n");

        auto ro_write = wh::run_sandboxed_exec(ro_cfg, {"/bin/sh", "-c", "echo nope > should_fail.txt"}, ws.string(), 10000);
        CHECK(ro_write.exit_code != 0);
        CHECK(!std::filesystem::exists(ws / "should_fail.txt"));
    }
#endif
}

} // namespace

int main() {
    test_default_sandbox_allows_workspace_and_dev_tools();
    test_landlock_blocks_outside_workspace_writes();
    test_seccomp_blocks_dangerous_syscalls_in_run_command();
    test_no_sandbox_opt_out();
    test_untrusted_repo_toml_cannot_disable_sandbox();
    test_cli_help_and_no_sandbox_flag();
    test_p2_c1_unix_socket_iouring_and_landlock_scope_signal();
    test_p2_h1_ledger_blocks_malicious_git_config();
    test_p2_h2_git_worktree_ro_common_dir();
    test_p2_h3_resolv_conf_readable();
    test_p2_h4_timeout_cannot_be_bypassed_closing_stdio();
    test_p2_h5_no_controlling_tty();
    test_p2_h8_secret_env_stripped_and_home_narrowed();

    std::cout << "\n[P2-SANDBOX] Passed: " << g_pass << ", Failed: " << g_fail << "\n";
    return (g_fail == 0) ? 0 : 1;
}
