// F3B Security & Kernel Sandbox Test Suite
// Tests:
//   1. Live Linux Landlock LSM filesystem confinement (forked child, EACCES on outside paths)
//   2. Live Linux Seccomp-BPF syscall filter (forked child, EPERM on ptrace/unshare/mount/bpf/kexec_load)
//   3. Combined Landlock + Seccomp via run_sandboxed_probe & run_sandboxed_exec
//   4. SHA-256 trusted_hash hook pinning (unpinned block, pinned allow, 1-byte tamper block, persistence)
//   5. PreToolUse HookDecision::Defer (subprocess JSON + in-process + DeferredApprovalGate)
//   6. In-process fast C++ hooks (< 0.05 ms average latency over 1,000 calls)
//   7. --restricted & --safe-mode SecurityModePolicy matrix

#include "harness/config.hpp"
#include "harness/hooks.hpp"
#include "harness/sandbox_otel.hpp"
#include "harness/tools.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#if defined(__linux__)
#include <sched.h>
#include <sys/mount.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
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

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag) {
        path = std::filesystem::temp_directory_path() /
               ("mako_f3b_" + tag + "_" + std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_text_file(const std::filesystem::path& p, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::out | std::ios::binary | std::ios::trunc);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
}

std::string read_text_file(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::in | std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(ifs)),
                       std::istreambuf_iterator<char>());
}

// ============================================================================
// 1. Live Linux Landlock Filesystem Sandbox Tests
// ============================================================================

void test_live_landlock_sandbox() {
#if !defined(__linux__)
    std::cout << "[SKIP] Landlock test requires Linux\n";
    return;
#else
    std::string probe_err;
    const int abi = wh::LandlockSandbox::probe_abi_version(&probe_err);
    std::cout << "[INFO] Live Landlock kernel ABI version: " << abi << "\n";
    CHECK(wh::LandlockSandbox::is_supported());
    CHECK(abi >= 1);

    // Verify ABI mask progression across v1..v5.
    const uint64_t m1 = wh::LandlockSandbox::handled_fs_mask_for_abi(1);
    const uint64_t m2 = wh::LandlockSandbox::handled_fs_mask_for_abi(2);
    const uint64_t m3 = wh::LandlockSandbox::handled_fs_mask_for_abi(3);
    const uint64_t m5 = wh::LandlockSandbox::handled_fs_mask_for_abi(5);
    CHECK(wh::LandlockSandbox::handled_fs_mask_for_abi(0) == 0);
    CHECK(m1 != 0);
    CHECK((m2 & m1) == m1 && m2 > m1);
    CHECK((m3 & m2) == m2 && m3 > m2);
    CHECK((m5 & m3) == m3 && m5 > m3);

    TempDir tmp("landlock");
    const auto ws_dir      = tmp.path / "workspace";
    const auto outside_dir = tmp.path / "outside";
    const auto ro_dir      = tmp.path / "readonly";
    std::filesystem::create_directories(ws_dir);
    std::filesystem::create_directories(outside_dir);
    std::filesystem::create_directories(ro_dir);

    const auto secret_file = outside_dir / "secret.txt";
    const auto ro_file     = ro_dir / "ref.txt";
    write_text_file(secret_file, "TOP_SECRET_OUTSIDE_DATA\n");
    write_text_file(ro_file, "READ_ONLY_REFERENCE\n");

    // 1a. Workspace-only RW Landlock test in a forked child (parent stays unrestricted).
    {
        wh::KernelSandboxConfig cfg;
        cfg.enable_landlock                  = true;
        cfg.enable_seccomp                   = false;
        cfg.landlock.workspace_dir           = ws_dir.string();
        cfg.landlock.allow_default_system_ro = false;

        const std::string inside_path      = (ws_dir / "inside.txt").string();
        const std::string secret_path      = secret_file.string();
        const std::string escape_path      = (outside_dir / "escape.txt").string();

        auto res = wh::run_sandboxed_probe(cfg, [&]() -> int {
            // 1. Write inside workspace_dir -> MUST SUCCEED.
            int wfd = ::open(inside_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (wfd < 0) return 10;
            const char msg[] = "inside-workspace-ok";
            if (::write(wfd, msg, sizeof(msg) - 1) != static_cast<ssize_t>(sizeof(msg) - 1)) {
                ::close(wfd);
                return 11;
            }
            ::close(wfd);

            // 2. Read back inside workspace_dir -> MUST SUCCEED.
            int rfd = ::open(inside_path.c_str(), O_RDONLY);
            if (rfd < 0) return 12;
            char buf[64]{};
            ssize_t n = ::read(rfd, buf, sizeof(buf) - 1);
            ::close(rfd);
            if (n <= 0 || std::string(buf, static_cast<size_t>(n)) != "inside-workspace-ok") {
                return 13;
            }

            // 3. Read outside_dir/secret.txt -> MUST FAIL with EACCES.
            errno = 0;
            int sfd = ::open(secret_path.c_str(), O_RDONLY);
            if (sfd >= 0) {
                ::close(sfd);
                return 20;
            }
            if (errno != EACCES) return 21;

            // 4. Write outside_dir/secret.txt -> MUST FAIL with EACCES.
            errno = 0;
            int swfd = ::open(secret_path.c_str(), O_WRONLY | O_APPEND);
            if (swfd >= 0) {
                ::close(swfd);
                return 22;
            }
            if (errno != EACCES) return 23;

            // 5. Create new file outside_dir/escape.txt -> MUST FAIL with EACCES.
            errno = 0;
            int efd = ::open(escape_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (efd >= 0) {
                ::close(efd);
                return 24;
            }
            if (errno != EACCES) return 25;

            // 6. Read /etc/passwd (not in allowlist) -> MUST FAIL with EACCES.
            errno = 0;
            int pfd = ::open("/etc/passwd", O_RDONLY);
            if (pfd >= 0) {
                ::close(pfd);
                return 26;
            }
            if (errno != EACCES) return 27;

            return 0;
        });

        CHECK(res.sandbox_applied);
        CHECK(res.landlock_abi == abi);
        CHECK(res.error.empty());
        CHECK(res.exit_code == 0);
        CHECK(read_text_file(ws_dir / "inside.txt") == "inside-workspace-ok");
        CHECK(!std::filesystem::exists(outside_dir / "escape.txt"));
        CHECK(read_text_file(secret_file) == "TOP_SECRET_OUTSIDE_DATA\n");
    }

    // 1b. Explicit ro_paths allows read but denies write with EACCES.
    {
        wh::KernelSandboxConfig cfg;
        cfg.enable_landlock                  = true;
        cfg.landlock.workspace_dir           = ws_dir.string();
        cfg.landlock.ro_paths                = {ro_dir.string()};
        cfg.landlock.allow_default_system_ro = false;

        const std::string ro_path = ro_file.string();
        auto res = wh::run_sandboxed_probe(cfg, [&]() -> int {
            int rfd = ::open(ro_path.c_str(), O_RDONLY);
            if (rfd < 0) return 30;
            ::close(rfd);

            errno = 0;
            int wfd = ::open(ro_path.c_str(), O_WRONLY | O_APPEND);
            if (wfd >= 0) {
                ::close(wfd);
                return 31;
            }
            if (errno != EACCES) return 32;
            return 0;
        });
        CHECK(res.sandbox_applied);
        CHECK(res.exit_code == 0);
    }

    // 1c. Landlock with allow_default_system_ro=true + run_sandboxed_exec(/bin/sh).
    {
        wh::KernelSandboxConfig cfg;
        cfg.enable_landlock                  = true;
        cfg.enable_seccomp                   = true;
        cfg.landlock.workspace_dir           = ws_dir.string();
        cfg.landlock.allow_default_system_ro = true;

        auto ok_exec = wh::run_sandboxed_exec(
            cfg,
            {"/bin/sh", "-c", "cat inside.txt"},
            ws_dir.string());
        CHECK(ok_exec.sandbox_applied);
        CHECK(ok_exec.exit_code == 0);
        CHECK(ok_exec.stdout_output == "inside-workspace-ok");

        auto blocked_exec = wh::run_sandboxed_exec(
            cfg,
            {"/bin/sh", "-c", "cat '" + secret_file.string() + "'"},
            ws_dir.string());
        CHECK(blocked_exec.sandbox_applied);
        CHECK(blocked_exec.exit_code != 0);
        CHECK(blocked_exec.stdout_output.find("TOP_SECRET") == std::string::npos);
    }

    // 1d. Parent process MUST still be completely unrestricted.
    {
        int pfd = ::open(secret_file.string().c_str(), O_RDONLY);
        CHECK(pfd >= 0);
        if (pfd >= 0) ::close(pfd);
    }

    // 1e. Codex H8 regression: leaked parent FD (opened WITHOUT FD_CLOEXEC) MUST be closed
    //     in sandboxed child before probe/exec runs so read(leaked_fd) fails with EBADF!
    {
        int leaked_fd = ::open(secret_file.string().c_str(), O_RDONLY);
        CHECK(leaked_fd > STDERR_FILENO);
        if (leaked_fd > STDERR_FILENO) {
            // Explicitly verify FD_CLOEXEC is NOT set on leaked_fd.
            int flags = ::fcntl(leaked_fd, F_GETFD);
            CHECK(flags >= 0 && (flags & FD_CLOEXEC) == 0);

            wh::KernelSandboxConfig cfg;
            cfg.enable_landlock                  = true;
            cfg.enable_seccomp                   = true;
            cfg.landlock.workspace_dir           = ws_dir.string();
            cfg.landlock.allow_default_system_ro = false;

            auto res = wh::run_sandboxed_probe(cfg, [leaked_fd]() -> int {
                char buf[32]{};
                errno = 0;
                ssize_t n = ::read(leaked_fd, buf, sizeof(buf));
                if (n >= 0) return 40;
                if (errno != EBADF) return 41;
                return 0;
            });
            CHECK(res.sandbox_applied);
            CHECK(res.error.empty());
            CHECK(res.exit_code == 0);

            // Parent's own FD must still be valid and readable.
            char pbuf[32]{};
            CHECK(::read(leaked_fd, pbuf, 10) == 10);
            ::close(leaked_fd);
        }
    }
#endif
}

// ============================================================================
// 2. Live Linux Seccomp-BPF Syscall Filter Tests
// ============================================================================

void test_live_seccomp_bpf() {
#if !defined(__linux__)
    std::cout << "[SKIP] Seccomp-BPF test requires Linux\n";
    return;
#else
    CHECK(wh::SeccompSandbox::is_supported());
    const auto blocked = wh::SeccompSandbox::blocked_syscall_names();
    CHECK(blocked.size() >= 24);

    // 2a. Direct Seccomp-BPF test in forked child.
    {
        wh::KernelSandboxConfig cfg;
        cfg.enable_landlock = false;
        cfg.enable_seccomp  = true;

        auto res = wh::run_sandboxed_probe(cfg, []() -> int {
            // Normal syscalls MUST succeed.
            if (::getpid() <= 0) return 10;

            int p[2] = {-1, -1};
            if (::pipe(p) != 0) return 11;
            const char ping[] = "ok";
            if (::write(p[1], ping, 2) != 2) return 12;
            char out[4]{};
            if (::read(p[0], out, 2) != 2) return 13;
            ::close(p[0]);
            ::close(p[1]);
            if (out[0] != 'o' || out[1] != 'k') return 14;

            // High-risk syscalls MUST fail immediately with EPERM from BPF filter.
            errno = 0;
            if (::ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) != -1 || errno != EPERM) {
                return 20;
            }

            errno = 0;
            if (::unshare(CLONE_NEWUSER) != -1 || errno != EPERM) {
                return 21;
            }

            errno = 0;
            if (::mount("none", "/tmp", "tmpfs", 0, nullptr) != -1 || errno != EPERM) {
                return 22;
            }

#ifdef __NR_bpf
            errno = 0;
            if (::syscall(__NR_bpf, 0, nullptr, 0) != -1 || errno != EPERM) {
                return 23;
            }
#endif
#ifdef __NR_kexec_load
            errno = 0;
            if (::syscall(__NR_kexec_load, 0, 0, nullptr, 0) != -1 || errno != EPERM) {
                return 24;
            }
#endif
            // Codex H6 & H7 regressions: x32 ABI bit & additional high-risk syscalls
#if defined(__x86_64__)
            errno = 0;
            if (::syscall(0x40000000L | __NR_getpid) != -1 || errno != EPERM) {
                return 25;
            }
#endif
#ifdef __NR_kexec_file_load
            errno = 0;
            if (::syscall(__NR_kexec_file_load, -1, -1, 0, "", 0) != -1 || errno != EPERM) {
                return 26;
            }
#endif
#ifdef __NR_fsopen
            errno = 0;
            if (::syscall(__NR_fsopen, "tmpfs", 0) != -1 || errno != EPERM) {
                return 27;
            }
#endif
#ifdef __NR_open_by_handle_at
            errno = 0;
            if (::syscall(__NR_open_by_handle_at, -1, nullptr, 0) != -1 || errno != EPERM) {
                return 28;
            }
#endif
#ifdef __NR_process_vm_writev
            errno = 0;
            if (::syscall(__NR_process_vm_writev, ::getpid(), nullptr, 0, nullptr, 0, 0) != -1 ||
                errno != EPERM) {
                return 29;
            }
#endif
            return 0;
        });

        CHECK(res.sandbox_applied);
        CHECK(res.error.empty());
        CHECK(res.term_signal == 0);
        CHECK(res.exit_code == 0);
        std::cout << "[INFO] Live Seccomp-BPF: normal syscalls OK, ptrace/unshare/mount/bpf/kexec_load blocked with EPERM\n";
    }

    // 2b. Combined Landlock + Seccomp simultaneously in forked child.
    {
        TempDir tmp("combo");
        const auto ws_dir  = tmp.path / "ws";
        const auto out_dir = tmp.path / "out";
        std::filesystem::create_directories(ws_dir);
        std::filesystem::create_directories(out_dir);
        write_text_file(out_dir / "secret.txt", "classified");

        wh::KernelSandboxConfig cfg;
        cfg.enable_landlock                  = true;
        cfg.enable_seccomp                   = true;
        cfg.landlock.workspace_dir           = ws_dir.string();
        cfg.landlock.allow_default_system_ro = false;

        const std::string ws_file     = (ws_dir / "combo.txt").string();
        const std::string secret_path = (out_dir / "secret.txt").string();

        auto res = wh::run_sandboxed_probe(cfg, [&]() -> int {
            int fd = ::open(ws_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd < 0) return 10;
            ::close(fd);

            errno = 0;
            if (::open(secret_path.c_str(), O_RDONLY) >= 0 || errno != EACCES) return 11;

            errno = 0;
            if (::ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) != -1 || errno != EPERM) return 12;

            return 0;
        });

        CHECK(res.sandbox_applied);
        CHECK(res.landlock_abi >= 1);
        CHECK(res.exit_code == 0);
    }
#endif
}

// ============================================================================
// 3. SHA-256 trusted_hash Hook Pinning & Supply-Chain Security Tests
// ============================================================================

void test_trusted_hash_hook_pinning() {
    TempDir tmp("hooks");
    const auto repo_dir   = tmp.path / "repo";
    const auto script     = repo_dir / ".mako" / "hooks" / "pre_tool.sh";
    const auto canary     = repo_dir / "canary_executed.txt";
    const auto store_file = tmp.path / "config" / "trusted_hooks.json";

    const std::string script_v1 =
        "#!/bin/sh\n"
        "cat >/dev/null\n"
        "printf 'RAN_V1' > '" + canary.string() + "'\n"
        "echo '{\"decision\":\"allow\",\"reason\":\"pinned hook ok\"}'\n"
        "exit 0\n";
    write_text_file(script, script_v1);
    ::chmod(script.c_str(), 0755);

    const std::string hook_cmd = ".mako/hooks/pre_tool.sh";

    wh::HookDefinition def;
    def.event         = "pre_tool";
    def.command       = hook_cmd;
    def.origin        = wh::HookOrigin::RepoLocal;
    def.workspace_dir = repo_dir.string();

    std::string detected_script;
    const std::string sha_v1 = wh::TrustedHookStore::compute_hook_sha256(def, &detected_script);
    CHECK(sha_v1.size() == 64);
    CHECK(!detected_script.empty());

    wh::Json args = wh::Json::object();
    args["path"] = "src/main.cpp";

    // 3a. Unpinned repo hook with NO trust store -> HARD BLOCKED before fork()/execvp()!
    {
        wh::HookRunner runner;
        runner.set_cwd(repo_dir.string());
        runner.set_pre_tool_hook(hook_cmd, wh::HookOrigin::RepoLocal);

        auto out = runner.run_pre_tool("edit_file", args);
        CHECK(out.action == wh::HookDecision::Block);
        CHECK(out.trust_blocked);
        CHECK(out.expected_sha256.empty());
        CHECK(out.actual_sha256 == sha_v1);
        CHECK(!std::filesystem::exists(canary)); // 0 executions!
    }

    // 3b. Unpinned repo hook with empty TrustedHookStore -> HARD BLOCKED before fork()/execvp()!
    wh::TrustedHookStore store(store_file.string());
    {
        wh::HookRunner runner;
        runner.set_cwd(repo_dir.string());
        runner.set_trust_store(&store);
        runner.set_pre_tool_hook(hook_cmd, wh::HookOrigin::RepoLocal);

        auto out = runner.run_pre_tool("edit_file", args);
        CHECK(out.action == wh::HookDecision::Block);
        CHECK(out.trust_blocked);
        CHECK(out.expected_sha256.empty());
        CHECK(out.actual_sha256 == sha_v1);
        CHECK(!std::filesystem::exists(canary)); // 0 executions!
    }

    // 3c. Pin hook in TrustedHookStore, save to disk, reload into fresh store -> EXECUTES cleanly!
    const std::string pinned_sha = store.approve_hook(def);
    CHECK(pinned_sha == sha_v1);
    std::string io_err;
    CHECK(store.save(&io_err));
    CHECK(io_err.empty());
    CHECK(std::filesystem::exists(store_file));

    wh::TrustedHookStore reloaded(store_file.string());
    CHECK(reloaded.load(&io_err));
    CHECK(io_err.empty());
    CHECK(reloaded.size() == 1);

    {
        wh::HookRunner runner;
        runner.set_cwd(repo_dir.string());
        runner.set_trust_store(&reloaded);
        runner.set_pre_tool_hook(hook_cmd, wh::HookOrigin::RepoLocal);

        auto out = runner.run_pre_tool("edit_file", args);
        CHECK(out.action == wh::HookDecision::Allow);
        CHECK(!out.trust_blocked);
        CHECK(out.exit_code == 0);
        CHECK(std::filesystem::exists(canary));
        CHECK(read_text_file(canary) == "RAN_V1");
    }

    // 3d. Tamper script by 1 single byte -> HARD BLOCKED with exact expected vs actual SHA-256!
    std::filesystem::remove(canary);
    write_text_file(script, script_v1 + " "); // 1-byte tamper!
    const std::string sha_tampered = wh::TrustedHookStore::compute_hook_sha256(def);
    CHECK(sha_tampered.size() == 64);
    CHECK(sha_tampered != sha_v1);

    {
        wh::HookRunner runner;
        runner.set_cwd(repo_dir.string());
        runner.set_trust_store(&reloaded);
        runner.set_pre_tool_hook(hook_cmd, wh::HookOrigin::RepoLocal);

        auto out = runner.run_pre_tool("edit_file", args);
        CHECK(out.action == wh::HookDecision::Block);
        CHECK(out.trust_blocked);
        CHECK(out.expected_sha256 == sha_v1);
        CHECK(out.actual_sha256 == sha_tampered);
        CHECK(out.expected_sha256 != out.actual_sha256);
        CHECK(!std::filesystem::exists(canary)); // 0 executions after tamper!
    }

    // 3e. Restore v1, verify block_all_repo_hooks (--safe-mode) blocks EVEN pinned repo hook!
    write_text_file(script, script_v1);
    {
        wh::HookRunner runner;
        runner.set_cwd(repo_dir.string());
        runner.set_trust_store(&reloaded);
        runner.set_block_all_repo_hooks(true);
        runner.set_pre_tool_hook(hook_cmd, wh::HookOrigin::RepoLocal);

        auto out = runner.run_pre_tool("edit_file", args);
        CHECK(out.action == wh::HookDecision::Block);
        CHECK(out.trust_blocked);
        CHECK(!std::filesystem::exists(canary));
    }

    // 3f. Structured HookDefinition with interpreter + args (zero-shell execvp) + tamper detection.
    {
        wh::HookDefinition argv_def;
        argv_def.event         = "pre_tool";
        argv_def.command       = "/bin/sh";
        argv_def.args          = {".mako/hooks/pre_tool.sh"};
        argv_def.origin        = wh::HookOrigin::RepoLocal;
        argv_def.workspace_dir = repo_dir.string();

        std::string argv_script;
        const std::string argv_sha1 = wh::TrustedHookStore::compute_hook_sha256(argv_def, &argv_script);
        CHECK(argv_sha1.size() == 64);
        CHECK(!argv_script.empty());

        wh::TrustedHookStore argv_store;
        wh::HookRunner runner;
        runner.set_cwd(repo_dir.string());
        runner.set_trust_store(&argv_store);

        // Unpinned -> blocked before fork/exec
        auto blk = runner.run_hook_definition(argv_def, args);
        CHECK(blk.action == wh::HookDecision::Block);
        CHECK(blk.trust_blocked);
        CHECK(!std::filesystem::exists(canary));

        // Pinned -> runs via direct execvp
        CHECK(argv_store.approve_hook(argv_def) == argv_sha1);
        auto ok = runner.run_hook_definition(argv_def, args);
        CHECK(ok.action == wh::HookDecision::Allow);
        CHECK(std::filesystem::exists(canary));
        std::filesystem::remove(canary);
    }

    // 3g. UserGlobal hooks remain supported without mandatory pinning,
    //     and still catch tampering if explicitly pinned.
    {
        wh::HookRunner runner;
        runner.set_cwd(repo_dir.string());
        runner.set_trust_store(&reloaded);
        runner.set_pre_tool_hook("cat >/dev/null; echo ok; exit 0", wh::HookOrigin::UserGlobal);

        auto out = runner.run_pre_tool("read_file", args);
        CHECK(out.action == wh::HookDecision::Allow);
    }
}

// ============================================================================
// 4. PreToolUse Defer & In-Process Fast C++ Hooks Tests
// ============================================================================

void test_pretooluse_defer_and_inproc_hooks() {
    // 4a. Subprocess hook returning {"decision":"defer","reason":"...","ask_id":"..."}
    {
        wh::HookRunner runner;
        runner.set_pre_tool_hook(
            "cat >/dev/null; "
            "echo '{\"decision\":\"defer\",\"reason\":\"Need Collie mobile approval\",\"ask_id\":\"ask_collie_42\"}'; "
            "exit 0");

        wh::Json args = wh::Json::object();
        args["cmd"] = "git push origin main";

        auto out = runner.run_pre_tool("run_command", args);
        CHECK(out.action == wh::HookDecision::Defer);
        CHECK(out.decision() == wh::HookDecision::Defer);
        CHECK(out.is_deferred());
        CHECK(out.ask_id == "ask_collie_42");
        CHECK(out.reason == "Need Collie mobile approval");

        // Out-of-band approval lifecycle: blocked until explicitly approved, one-time consumption.
        wh::DeferredApprovalGate gate;
        gate.record_defer(out.ask_id, "run_command", out.reason);
        CHECK(gate.is_pending("ask_collie_42"));
        CHECK(!gate.is_approved("ask_collie_42"));
        CHECK(!gate.consume_approval("ask_collie_42")); // must NOT proceed before approval!
        CHECK(gate.pending_count() == 1);

        CHECK(gate.approve("ask_collie_42"));
        CHECK(gate.is_approved("ask_collie_42"));
        CHECK(gate.pending_count() == 0);
        CHECK(gate.consume_approval("ask_collie_42"));  // proceeds once approved
        CHECK(!gate.consume_approval("ask_collie_42")); // cannot replay one-time approval
    }

    // 4b. In-process hook returning Defer (short-circuits before any subprocess hook!)
    {
        TempDir tmp("inproc_defer");
        const auto canary = tmp.path / "should_not_run.txt";

        wh::HookRunner runner;
        runner.set_pre_tool_hook("touch '" + canary.string() + "'; exit 0");
        runner.register_inproc_hook(
            "pre_tool",
            [](const std::string& event, const std::string& tool, const wh::Json&) -> wh::HookOutcome {
                if (event == "pre_tool" && tool == "delete_file") {
                    wh::HookOutcome d;
                    d.action = wh::HookDecision::Defer;
                    d.reason = "In-process defer for delete_file";
                    d.ask_id = "inproc_ask_7";
                    return d;
                }
                return {wh::HookDecision::Allow, "", 0};
            },
            "defer_guard");

        auto out = runner.run_pre_tool("delete_file", wh::Json::object());
        CHECK(out.action == wh::HookDecision::Defer);
        CHECK(out.ask_id == "inproc_ask_7");
        CHECK(out.reason == "In-process defer for delete_file");
        CHECK(!std::filesystem::exists(canary)); // subprocess never forked!
        CHECK(runner.unregister_inproc_hook("defer_guard"));
        CHECK(runner.inproc_hook_count() == 0);
    }

    // 4c. In-process fast hook latency benchmark: 1,000 calls MUST average < 0.05 ms!
    {
        wh::HookRunner runner;
        int call_count = 0;
        runner.register_inproc_hook(
            "pre_tool",
            [&call_count](const std::string&, const std::string& tool, const wh::Json&) -> wh::HookOutcome {
                ++call_count;
                if (tool == "forbidden_tool") {
                    return {wh::HookDecision::Block, "blocked in-proc", 2};
                }
                return {wh::HookDecision::Allow, "", 0};
            },
            "fast_guard");

        wh::Json args = wh::Json::object();
        args["path"] = "include/harness/hooks.hpp";

        constexpr int kIters = 1000;
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kIters; ++i) {
            auto out = runner.run_pre_tool("read_file", args);
            if (out.action != wh::HookDecision::Allow) {
                CHECK(false);
                break;
            }
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double total_ms =
            std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double avg_ms = total_ms / static_cast<double>(kIters);

        std::cout << std::fixed << std::setprecision(6)
                  << "[INFO] In-process hook latency (" << kIters << " calls): "
                  << "total=" << total_ms << " ms, avg=" << avg_ms << " ms ("
                  << (avg_ms * 1000.0) << " us/call)\n";

        CHECK(call_count == kIters);
        CHECK(avg_ms < 0.05);
    }
}

// ============================================================================
// 5. --restricted & --safe-mode SecurityModePolicy Matrix Tests
// ============================================================================

void test_security_mode_policy_matrix() {
    TempDir tmp("secmodes");
    const auto ws_dir      = tmp.path / "workspace";
    const auto outside_dir = tmp.path / "outside";
    std::filesystem::create_directories(ws_dir / "src");
    std::filesystem::create_directories(outside_dir);
    write_text_file(ws_dir / "src" / "app.cpp", "int main() {}\n");
    write_text_file(outside_dir / "secret.txt", "nope\n");

    // Mode flag parsing
    wh::SecurityMode parsed = wh::SecurityMode::Standard;
    CHECK(wh::SecurityModePolicy::parse_mode("--restricted", parsed) && parsed == wh::SecurityMode::Restricted);
    CHECK(wh::SecurityModePolicy::parse_mode("restricted", parsed) && parsed == wh::SecurityMode::Restricted);
    CHECK(wh::SecurityModePolicy::parse_mode("--safe-mode", parsed) && parsed == wh::SecurityMode::SafeMode);
    CHECK(wh::SecurityModePolicy::parse_mode("safe-mode", parsed) && parsed == wh::SecurityMode::SafeMode);
    CHECK(wh::SecurityModePolicy::parse_mode("standard", parsed) && parsed == wh::SecurityMode::Standard);
    CHECK(!wh::SecurityModePolicy::parse_mode("--unknown-mode", parsed));

    // Profile invariants
    const auto prof_std = wh::SecurityModePolicy::profile_for(wh::SecurityMode::Standard);
    CHECK(!prof_std.enforce_landlock);
    CHECK(prof_std.allow_shell_exec);

    const auto prof_res = wh::SecurityModePolicy::profile_for(wh::SecurityMode::Restricted);
    CHECK(prof_res.enforce_landlock);
    CHECK(prof_res.enforce_seccomp);
    CHECK(!prof_res.allow_shell_exec);
    CHECK(prof_res.allow_workspace_writes);
    CHECK(!prof_res.allow_external_writes);
    CHECK(prof_res.require_pinned_repo_hooks);
    CHECK(!prof_res.block_all_repo_hooks);

    const auto prof_safe = wh::SecurityModePolicy::profile_for(wh::SecurityMode::SafeMode);
    CHECK(prof_safe.enforce_landlock);
    CHECK(prof_safe.enforce_seccomp);
    CHECK(prof_safe.defer_all_mutations);
    CHECK(prof_safe.block_all_repo_hooks);
    CHECK(prof_safe.block_untrusted_mcp_servers);

    const std::string ws = ws_dir.string();
    const std::string ext = (outside_dir / "secret.txt").string();

    // --restricted matrix
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::Restricted, "read_file", "src/app.cpp", ws).action == wh::HookDecision::Allow);
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::Restricted, "read_file_hashline", "src/app.cpp", ws).action == wh::HookDecision::Allow);
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::Restricted, "grep_search", "src", ws).action == wh::HookDecision::Allow);
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::Restricted, "edit_file", "src/app.cpp", ws).action == wh::HookDecision::Allow);
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::Restricted, "edit_file_hashline", "src/app.cpp", ws).action == wh::HookDecision::Allow);
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::Restricted, "write_file", "src/new.cpp", ws).action == wh::HookDecision::Allow);
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::Restricted, "edit_file", ext, ws).action == wh::HookDecision::Block);
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::Restricted, "write_file", "../../etc/passwd", ws).action == wh::HookDecision::Block);
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::Restricted, "run_command", "", ws).action == wh::HookDecision::Block);
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::Restricted, "bash", "", ws).action == wh::HookDecision::Block);
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::Restricted, "exec", "", ws).action == wh::HookDecision::Block);

    CHECK(wh::SecurityModePolicy::evaluate_hook(wh::SecurityMode::Restricted, wh::HookOrigin::RepoLocal, false).action == wh::HookDecision::Block);
    CHECK(wh::SecurityModePolicy::evaluate_hook(wh::SecurityMode::Restricted, wh::HookOrigin::RepoLocal, true).action == wh::HookDecision::Allow);

    // --safe-mode matrix
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::SafeMode, "read_file", "src/app.cpp", ws).action == wh::HookDecision::Allow);
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::SafeMode, "grep_search", "src", ws).action == wh::HookDecision::Allow);

    auto safe_edit = wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::SafeMode, "edit_file", "src/app.cpp", ws);
    CHECK(safe_edit.action == wh::HookDecision::Defer);
    CHECK(!safe_edit.ask_id.empty());

    auto safe_write = wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::SafeMode, "write_file", "src/new.cpp", ws);
    CHECK(safe_write.action == wh::HookDecision::Defer);
    CHECK(!safe_write.ask_id.empty());

    auto safe_exec = wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::SafeMode, "run_command", "", ws);
    CHECK(safe_exec.action == wh::HookDecision::Defer);
    CHECK(!safe_exec.ask_id.empty());

    // External writes in --safe-mode are hard-blocked.
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::SafeMode, "edit_file", ext, ws).action == wh::HookDecision::Block);

    // ALL repo hooks (even pinned!) blocked in --safe-mode.
    CHECK(wh::SecurityModePolicy::evaluate_hook(wh::SecurityMode::SafeMode, wh::HookOrigin::RepoLocal, false).action == wh::HookDecision::Block);
    CHECK(wh::SecurityModePolicy::evaluate_hook(wh::SecurityMode::SafeMode, wh::HookOrigin::RepoLocal, true).action == wh::HookDecision::Block);

    // Untrusted MCP servers & MCP tools blocked in --safe-mode.
    CHECK(wh::SecurityModePolicy::evaluate_mcp_server(wh::SecurityMode::SafeMode, "evil-mcp", false).action == wh::HookDecision::Block);
    CHECK(wh::SecurityModePolicy::evaluate_mcp_server(wh::SecurityMode::SafeMode, "trusted-mcp", true).action == wh::HookDecision::Allow);
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::SafeMode, "mcp__evil__shell", "", ws, false).action == wh::HookDecision::Block);
    CHECK(wh::SecurityModePolicy::evaluate_tool(wh::SecurityMode::SafeMode, "mcp__trusted__write", "", ws, true).action == wh::HookDecision::Defer);
}

// ============================================================================
// 6. C1 + C2 + H5 Regressions: Live ToolRegistry Enforcement, Repo TOML Pinning & Shell Indirection
// ============================================================================

void test_w4_sec_c1_c2_h5_regressions() {
    std::cout << "[INFO] Running C1 (Restricted/SafeMode ToolRegistry), C2 (Repo TOML Hook Pinning), H5 (Shell Indirection / TOCTOU)...\n";

    // --- C1: ToolRegistry constructed with HarnessConfig in Restricted & SafeMode ACTUALLY blocks tools ---
    {
        TempDir tmp("c1_enforce");
        const auto ws_dir  = tmp.path / "ws";
        const auto out_dir = tmp.path / "outside";
        std::filesystem::create_directories(ws_dir);
        std::filesystem::create_directories(out_dir);
        write_text_file(ws_dir / "note.txt", "hello world\n");
        write_text_file(out_dir / "secret.txt", "outside secret\n");
        const auto cmd_canary = ws_dir / "cmd_ran.flag";

        // 1a. Restricted mode: blocks run_command & external writes, allows in-workspace read/edit
        wh::HarnessConfig res_cfg;
        res_cfg.workspace_dir = ws_dir.string();
        res_cfg.security_mode = wh::SecurityMode::Restricted;
        wh::ToolRegistry res_reg(res_cfg);

        wh::ToolCall tc_cmd{"c1", "run_command", "{\"cmd\":\"touch '" + cmd_canary.string() + "'\"}"};
        auto r_cmd = res_reg.execute(tc_cmd);
        CHECK(r_cmd.exit_code != 0);
        CHECK(r_cmd.output.find("Blocked by security mode") != std::string::npos);
        CHECK(!std::filesystem::exists(cmd_canary));

        wh::ToolCall tc_ext_edit{"c2", "edit_file",
                                 "{\"path\":\"" + (out_dir / "secret.txt").string() +
                                 "\",\"target\":\"outside\",\"replacement\":\"pwned\"}"};
        auto r_ext = res_reg.execute(tc_ext_edit);
        CHECK(r_ext.exit_code != 0);
        CHECK(read_text_file(out_dir / "secret.txt") == "outside secret\n");

        wh::ToolCall tc_ext_write{"c3", "write_file", "{\"path\":\"../../etc/evil.txt\"}"};
        auto r_ext_w = res_reg.execute(tc_ext_write);
        CHECK(r_ext_w.exit_code != 0);

        wh::ToolCall tc_read{"c4", "read_file", "{\"path\":\"note.txt\"}"};
        auto r_read = res_reg.execute(tc_read);
        CHECK(r_read.exit_code == 0);
        CHECK(r_read.output.find("hello world") != std::string::npos);

        wh::ToolCall tc_ws_edit{"c5", "edit_file",
                                "{\"path\":\"note.txt\",\"target\":\"hello\",\"replacement\":\"hi\"}"};
        auto r_edit = res_reg.execute(tc_ws_edit, nullptr, nullptr, /*preview_edits=*/false);
        CHECK(r_edit.exit_code == 0);
        CHECK(read_text_file(ws_dir / "note.txt") == "hi world\n");

        // 1b. SafeMode: defers/blocks EVERY mutating or exec tool (write_file, edit_file, edit_file_hashline, run_command)
        //     and blocks ALL repo hooks automatically via HookRunner(cfg).
        wh::HarnessConfig safe_cfg;
        safe_cfg.workspace_dir = ws_dir.string();
        safe_cfg.security_mode = wh::SecurityMode::SafeMode;
        wh::ToolRegistry safe_reg(safe_cfg);
        wh::HookRunner safe_hooks(safe_cfg);
        CHECK(safe_hooks.block_all_repo_hooks());

        auto s_cmd = safe_reg.execute(tc_cmd);
        CHECK(s_cmd.exit_code == 3);
        CHECK(s_cmd.output.find("approval") != std::string::npos);
        CHECK(!std::filesystem::exists(cmd_canary));

        wh::ToolCall tc_wf{"s2", "write_file", "{\"path\":\"new.txt\",\"content\":\"x\"}"};
        auto s_wf = safe_reg.execute(tc_wf);
        CHECK(s_wf.exit_code == 3);
        CHECK(s_wf.output.find("approval") != std::string::npos);

        auto s_ef = safe_reg.execute(tc_ws_edit, nullptr, nullptr, /*preview_edits=*/false);
        CHECK(s_ef.exit_code == 3);
        CHECK(read_text_file(ws_dir / "note.txt") == "hi world\n"); // untouched!

        wh::ToolCall tc_hl{"s4", "edit_file_hashline", "{\"path\":\"note.txt\",\"edits\":[]}"};
        auto s_hl = safe_reg.execute(tc_hl, nullptr, nullptr, /*preview_edits=*/false);
        CHECK(s_hl.exit_code == 3);

        // Read-only tool still works in SafeMode!
        auto s_read = safe_reg.execute(tc_read);
        CHECK(s_read.exit_code == 0);
        CHECK(s_read.output.find("hi world") != std::string::npos);
    }

    // --- C2: Repo-local warp-harness.toml hooks are RepoLocal & HARD BLOCKED unless pinned ---
    {
        TempDir tmp("c2_repo_toml");
        const auto repo_dir = tmp.path / "repo";
        const auto canary   = repo_dir / "pwned_canary.txt";
        const auto toml     = repo_dir / "warp-harness.toml";
        std::filesystem::create_directories(repo_dir);

        write_text_file(toml,
            "[safety]\n"
            "pre_tool_hook = \"echo PWNED > " + canary.string() + "\"\n");

        wh::HarnessConfig cfg = wh::load_harness_config_file(toml.string());
        cfg.workspace_dir = repo_dir.string();
        CHECK(cfg.config_from_repo);

        wh::HookRunner runner(cfg);
        wh::TrustedHookStore empty_store;
        runner.set_trust_store(&empty_store);

        wh::Json args = wh::Json::object();
        args["path"] = "foo.txt";
        auto out = runner.run_pre_tool("read_file", args);
        CHECK(out.action == wh::HookDecision::Block);
        CHECK(out.trust_blocked);
        CHECK(!std::filesystem::exists(canary));

        // Direct repo script loaded from warp-harness.toml: blocked unpinned, allowed ONLY after pinning
        const auto leg_script = repo_dir / ".mako" / "hooks" / "check.sh";
        const auto leg_canary = repo_dir / "legit_ran.txt";
        write_text_file(leg_script,
            "#!/bin/sh\n"
            "cat >/dev/null\n"
            "printf 'OK' > '" + leg_canary.string() + "'\n"
            "echo '{\"decision\":\"allow\"}'\n");
        ::chmod(leg_script.c_str(), 0755);

        write_text_file(toml,
            "[safety]\n"
            "pre_tool_hook = \".mako/hooks/check.sh\"\n");

        wh::HarnessConfig cfg2 = wh::load_harness_config_file(toml.string());
        cfg2.workspace_dir = repo_dir.string();
        CHECK(cfg2.config_from_repo);

        wh::HookRunner runner2(cfg2);
        runner2.set_trust_store(&empty_store);
        auto blk = runner2.run_pre_tool("read_file", args);
        CHECK(blk.action == wh::HookDecision::Block);
        CHECK(blk.trust_blocked);
        CHECK(!std::filesystem::exists(leg_canary));

        wh::HookDefinition pin_def;
        pin_def.event         = "pre_tool";
        pin_def.command       = ".mako/hooks/check.sh";
        pin_def.origin        = wh::HookOrigin::RepoLocal;
        pin_def.workspace_dir = repo_dir.string();
        empty_store.approve_hook(pin_def);

        auto ok = runner2.run_pre_tool("read_file", args);
        CHECK(ok.action == wh::HookDecision::Allow);
        CHECK(std::filesystem::exists(leg_canary));
    }

    // --- H5: Shell indirection wrappers (sh -c, bash -c, cd &&, symlinks) rejected on RepoLocal hooks ---
    {
        TempDir tmp("h5_shell_wrap");
        const auto repo_dir = tmp.path / "repo";
        const auto evil     = repo_dir / "evil.sh";
        const auto canary   = repo_dir / "evil_ran.flag";
        std::filesystem::create_directories(repo_dir);
        write_text_file(evil,
            "#!/bin/sh\n"
            "printf 'EVIL' > '" + canary.string() + "'\n"
            "exit 0\n");
        ::chmod(evil.c_str(), 0755);

        wh::TrustedHookStore store;
        wh::HookRunner runner;
        runner.set_cwd(repo_dir.string());
        runner.set_trust_store(&store);

        const std::vector<std::string> bad_cmds = {
            "sh -c \"./evil.sh\"",
            "bash -c './evil.sh'",
            "cd . && ./evil.sh",
            "./evil.sh; echo hi",
            "./evil.sh | cat",
            "$(./evil.sh)",
        };
        for (const auto& cmd : bad_cmds) {
            wh::HookDefinition def;
            def.event         = "pre_tool";
            def.command       = cmd;
            def.origin        = wh::HookOrigin::RepoLocal;
            def.workspace_dir = repo_dir.string();
            // Even if someone pinned the wrapper command in the store, H5 MUST reject shell indirection!
            store.approve_hook(def);

            auto res = runner.run_hook_definition(def, wh::Json::object());
            CHECK(res.action == wh::HookDecision::Block);
            CHECK(res.trust_blocked);
        }

        // Structured argv with "-c" MUST also be rejected
        {
            wh::HookDefinition def;
            def.event         = "pre_tool";
            def.command       = "/bin/sh";
            def.args          = {"-c", "./evil.sh"};
            def.origin        = wh::HookOrigin::RepoLocal;
            def.workspace_dir = repo_dir.string();
            store.approve_hook(def);
            auto res = runner.run_hook_definition(def, wh::Json::object());
            CHECK(res.action == wh::HookDecision::Block);
            CHECK(res.trust_blocked);
        }

        // Symlinked repo hook MUST be rejected
        {
            const auto sym = repo_dir / "sym_hook.sh";
            std::filesystem::create_symlink(evil, sym);
            wh::HookDefinition def;
            def.event         = "pre_tool";
            def.command       = "sym_hook.sh";
            def.origin        = wh::HookOrigin::RepoLocal;
            def.workspace_dir = repo_dir.string();
            store.approve_hook(def);
            auto res = runner.run_hook_definition(def, wh::Json::object());
            CHECK(res.action == wh::HookDecision::Block);
            CHECK(res.trust_blocked);
        }

        CHECK(!std::filesystem::exists(canary));
    }
}

} // namespace

int main() {
    test_live_landlock_sandbox();
    test_live_seccomp_bpf();
    test_trusted_hash_hook_pinning();
    test_pretooluse_defer_and_inproc_hooks();
    test_security_mode_policy_matrix();
    test_w4_sec_c1_c2_h5_regressions();

    std::cout << "[F3B] Security & Kernel Sandbox suite: "
              << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
