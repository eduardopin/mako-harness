#pragma once
// Opt-in OS sandbox command wrapper (Bubblewrap / Nono inspired) and
// zero-overhead opt-in OpenTelemetry / Langfuse-compatible JSONL trace exporter.
// Pure C++20, zero external dependencies, zero UI / TTY dependencies.

#include "hooks.hpp"
#include "json.hpp"
#include "platform.hpp"
#include "types.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace wh {

// ============================================================================
// 1. Opt-In OS Sandbox Command Wrapper (Bubblewrap bwrap / Nono inspired)
// ============================================================================

enum class SandboxBackend : uint8_t {
    None       = 0,
    Bubblewrap = 1
};

inline const char* sandbox_backend_name(SandboxBackend b) {
    switch (b) {
        case SandboxBackend::None:       return "none";
        case SandboxBackend::Bubblewrap: return "bubblewrap";
    }
    return "none";
}

struct SandboxConfig {
    SandboxBackend backend        = SandboxBackend::None;
    bool           block_network  = true;
    bool           read_only_root = true;
    std::string    workspace_dir;
};

SandboxBackend detect_available_sandbox();

struct WrappedCommand {
    std::string              executable;
    std::vector<std::string> args;
    bool                     sandboxed = false;
};

WrappedCommand wrap_command_in_sandbox(const SandboxConfig& cfg,
                                       const std::string& executable,
                                       const std::vector<std::string>& args);

// ============================================================================
// 2. Opt-In OpenTelemetry / Langfuse-Compatible JSONL Trace Exporter
// ============================================================================

std::string generate_trace_id();
std::string generate_span_id();

struct TraceSpan {
    std::string trace_id;
    std::string span_id;
    std::string parent_span_id;
    std::string name;
    std::string model;
    std::string profile_id;
    int64_t     start_ms          = 0;
    int64_t     end_ms            = 0;
    uint32_t    prompt_tokens     = 0;
    uint32_t    cached_tokens     = 0;
    uint32_t    completion_tokens = 0;
    std::string verdict;
    bool        ok                = true;
    std::string error;
};

class JsonlTraceExporter {
    std::atomic<bool>     enabled_{false};
    std::atomic<uint64_t> spans_written_{0};
    mutable std::mutex    mu_;
    std::string           output_path_;

    bool record_span_slow(const TraceSpan& span);

public:
    JsonlTraceExporter() = default;

    explicit JsonlTraceExporter(std::string path, bool enabled = false)
        : output_path_(std::move(path)) {
        enabled_.store(enabled && !output_path_.empty(), std::memory_order_release);
    }

    bool is_enabled() const {
        return enabled_.load(std::memory_order_acquire);
    }

    void enable(const std::string& path);

    // Like enable(), but first opens the file for append (creating it). On failure it returns false with
    // the reason in err and leaves the exporter as it was. It does not create missing directories.
    bool enable_checked(const std::string& path, std::string& err);

    void disable() {
        enabled_.store(false, std::memory_order_release);
    }

    std::string output_path() const;

    uint64_t spans_written() const {
        return spans_written_.load(std::memory_order_relaxed);
    }

    // Immediate inline no-op when disabled: 0 mutexes, 0 I/O, 0 allocations.
    inline bool record_span(const TraceSpan& span) {
        if (!enabled_.load(std::memory_order_relaxed)) {
            return false;
        }
        return record_span_slow(span);
    }

    static std::string generate_trace_id() {
        return wh::generate_trace_id();
    }

    static std::string generate_span_id() {
        return wh::generate_span_id();
    }
};

// ============================================================================
// 3. Security Modes (--restricted / --safe-mode)
//    (SecurityMode enum & security_mode_name live in harness/types.hpp)
// ============================================================================

struct SecurityModeProfile {
    SecurityMode mode                        = SecurityMode::Standard;
    bool         enforce_landlock            = false;
    bool         enforce_seccomp             = false;
    bool         allow_shell_exec            = true;
    bool         allow_workspace_writes      = true;
    bool         allow_external_writes       = false;
    bool         defer_all_mutations         = false;
    bool         require_pinned_repo_hooks   = true;
    bool         block_all_repo_hooks        = false;
    bool         block_untrusted_mcp_servers = false;
};

class SecurityModePolicy {
public:
    static SecurityModeProfile profile_for(SecurityMode mode);
    static bool parse_mode(const std::string& name_or_flag, SecurityMode& out);

    static bool is_read_only_tool(const std::string& tool_name);
    static bool is_shell_or_exec_tool(const std::string& tool_name);
    static bool is_workspace_edit_tool(const std::string& tool_name);
    static bool is_mcp_tool(const std::string& tool_name);

    // Evaluates a tool invocation under Standard / Restricted (--restricted) / SafeMode (--safe-mode).
    static HookOutcome evaluate_tool(SecurityMode mode,
                                     const std::string& tool_name,
                                     const std::string& target_path = "",
                                     const std::string& workspace_dir = "",
                                     bool mcp_server_trusted = false);

    // Evaluates whether a hook of `origin` may execute under `mode`.
    static HookOutcome evaluate_hook(SecurityMode mode,
                                     HookOrigin origin,
                                     bool is_pinned_and_verified);

    // Evaluates whether an MCP server may be connected/called under `mode`.
    static HookOutcome evaluate_mcp_server(SecurityMode mode,
                                           const std::string& server_name,
                                           bool is_trusted);
};

// ============================================================================
// 4. Real Linux Kernel Sandboxing (Landlock LSM + Seccomp-BPF, Zero Deps)
// ============================================================================

struct LandlockPolicy {
    std::string              workspace_dir;
    std::vector<std::string> rw_paths;
    std::vector<std::string> ro_paths;
    // When enabled, adds default system RO roots (/usr, /bin, /lib, /lib64, /etc) + /dev/null.
    bool                     allow_default_system_ro    = false;
    bool                     allow_execute_in_workspace = true;
    // When true, mounts workspace_dir strictly READ-ONLY (e.g. for LSP / read-only sandboxes).
    bool                     workspace_read_only        = false;
};

class LandlockSandbox {
public:
    // Probes the running kernel's Landlock ABI version (>= 1), or -1 if unsupported.
    static int probe_abi_version(std::string* err = nullptr, int* out_errno = nullptr);
    static bool is_supported();
    static uint64_t handled_fs_mask_for_abi(int abi_version);

    // Applies Landlock filesystem restrictions irreversibly to the calling process.
    // IMPORTANT: Call ONLY inside a forked child process!
    static bool apply_in_current_process(const LandlockPolicy& policy,
                                         std::string& err,
                                         int* out_abi_version = nullptr);
};

class SeccompSandbox {
public:
    static bool is_supported();
    static std::vector<std::string> blocked_syscall_names();

    // Installs a minimal Seccomp-BPF filter returning EPERM on high-risk syscalls
    // (ptrace, mount, umount2, kexec_load, kexec_file_load, bpf, init_module,
    //  finit_module, delete_module, reboot, swapon, swapoff, pivot_root, chroot,
    //  unshare, setns, perf_event_open, keyctl, add_key, request_key,
    //  io_uring_setup/enter/register, socket(AF_UNIX), plus x32 ABI)
    // while allowing normal syscalls (including socketpair).
    // IMPORTANT: Call ONLY inside a forked child process!
    static bool apply_in_current_process(std::string& err, int* out_errno = nullptr);
};

struct KernelSandboxConfig {
    bool           enable_landlock = false;
    bool           enable_seccomp  = false;
    // When true, if Landlock (or Seccomp) returns ENOSYS/EOPNOTSUPP on an unsupported kernel,
    // degrade gracefully and populate a warning instead of failing closed.
    // If supported by the kernel, any unexpected setup failure still fails closed.
    bool           allow_unsupported_kernel_fallback = false;
    LandlockPolicy landlock;
    // Optional environment variable overrides applied inside the child process before execvp.
    std::vector<std::pair<std::string, std::string>> env_overrides;
    size_t output_limit = 2 * 1024 * 1024;
};

// Applies enabled Landlock + Seccomp restrictions inside the current (child) process.
bool apply_kernel_sandbox_in_current_process(const KernelSandboxConfig& cfg,
                                             std::string& err,
                                             int* out_landlock_abi = nullptr,
                                             std::string* out_warning = nullptr,
                                             bool* out_seccomp_applied = nullptr);

struct SandboxedProbeResult {
    bool        sandbox_applied = false;
    int         landlock_abi    = -1;
    bool        seccomp_applied = false;
    bool        fallback_used   = false;
    bool        timed_out       = false;
    std::string warning;
    int         exit_code       = -1;
    int         term_signal     = 0;
    std::string stdout_output;
    std::string error;
};

// Forks a child process, applies KernelSandboxConfig inside the child (parent stays unrestricted),
// and executes `child_fn()`. Returns sandbox status, child exit code, and captured output.
SandboxedProbeResult run_sandboxed_probe(const KernelSandboxConfig& cfg,
                                         const std::function<int()>& child_fn,
                                         int timeout_ms = 10000);

// Forks a child process, applies KernelSandboxConfig inside the child, optionally chdirs to `cwd`,
// and runs `argv` directly via execvp (zero shell invocation).
SandboxedProbeResult run_sandboxed_exec(const KernelSandboxConfig& cfg,
                                        const std::vector<std::string>& argv,
                                        const std::string& cwd = "",
                                        int timeout_ms = 10000);

} // namespace wh
