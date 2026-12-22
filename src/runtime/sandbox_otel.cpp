#include "harness/sandbox_otel.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>

#if defined(__linux__)
#include <climits>
#include <cstddef>
#include <csignal>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char** environ;

#ifndef SYS_landlock_create_ruleset
#define SYS_landlock_create_ruleset 444
#endif
#ifndef SYS_landlock_add_rule
#define SYS_landlock_add_rule 445
#endif
#ifndef SYS_landlock_restrict_self
#define SYS_landlock_restrict_self 446
#endif
#ifndef LANDLOCK_CREATE_RULESET_VERSION
#define LANDLOCK_CREATE_RULESET_VERSION (1U << 0)
#endif
#ifndef LANDLOCK_ACCESS_FS_REFER
#define LANDLOCK_ACCESS_FS_REFER (1ULL << 13)
#endif
#ifndef LANDLOCK_ACCESS_FS_TRUNCATE
#define LANDLOCK_ACCESS_FS_TRUNCATE (1ULL << 14)
#endif
#ifndef LANDLOCK_ACCESS_FS_IOCTL_DEV
#define LANDLOCK_ACCESS_FS_IOCTL_DEV (1ULL << 15)
#endif
#ifndef LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET
#define LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET (1ULL << 0)
#endif
#ifndef LANDLOCK_SCOPE_SIGNAL
#define LANDLOCK_SCOPE_SIGNAL (1ULL << 1)
#endif
#ifndef __NR_io_uring_setup
#define __NR_io_uring_setup 425
#endif
#ifndef __NR_io_uring_enter
#define __NR_io_uring_enter 426
#endif
#ifndef __NR_io_uring_register
#define __NR_io_uring_register 427
#endif
#ifndef AF_UNIX
#define AF_UNIX 1
#endif
#ifndef SECCOMP_SET_MODE_FILTER
#define SECCOMP_SET_MODE_FILTER 1
#endif
#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS 0x80000000U
#endif
#endif

namespace wh {

SandboxBackend detect_available_sandbox() {
#if defined(__linux__)
    if (!find_executable_in_path("bwrap").empty()) {
        return SandboxBackend::Bubblewrap;
    }
#endif
    return SandboxBackend::None;
}

WrappedCommand wrap_command_in_sandbox(const SandboxConfig& cfg,
                                       const std::string& executable,
                                       const std::vector<std::string>& args) {
    if (cfg.backend == SandboxBackend::None || executable.empty()) {
        return WrappedCommand{executable, args, false};
    }

    if (cfg.backend == SandboxBackend::Bubblewrap) {
        WrappedCommand out;
        out.executable = "bwrap";
        out.sandboxed  = true;

        // Build argv directly (zero shell invocation / zero shell injection).
        out.args.reserve(args.size() + 20);
        out.args.push_back("--die-with-parent");

        if (cfg.read_only_root) {
            out.args.push_back("--ro-bind");
        } else {
            out.args.push_back("--bind");
        }
        out.args.push_back("/");
        out.args.push_back("/");

        out.args.push_back("--dev");
        out.args.push_back("/dev");

        out.args.push_back("--proc");
        out.args.push_back("/proc");

        out.args.push_back("--tmpfs");
        out.args.push_back("/tmp");

        if (!cfg.workspace_dir.empty()) {
            out.args.push_back("--bind");
            out.args.push_back(cfg.workspace_dir);
            out.args.push_back(cfg.workspace_dir);

            out.args.push_back("--chdir");
            out.args.push_back(cfg.workspace_dir);
        }

        if (cfg.block_network) {
            out.args.push_back("--unshare-net");
        }

        out.args.push_back("--");
        out.args.push_back(executable);
        for (const auto& a : args) {
            out.args.push_back(a);
        }
        return out;
    }

    return WrappedCommand{executable, args, false};
}

namespace {

uint64_t next_random_u64() {
    static std::atomic<uint64_t> s_seq{1};
    thread_local std::mt19937_64 rng([]() {
        std::random_device rd;
        const uint64_t t = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const uint64_t seq = s_seq.fetch_add(0x9E3779B97F4A7C15ULL, std::memory_order_relaxed);
        std::seed_seq seeds{
            rd(), rd(),
            static_cast<uint32_t>(t), static_cast<uint32_t>(t >> 32),
            static_cast<uint32_t>(seq), static_cast<uint32_t>(seq >> 32)
        };
        return std::mt19937_64(seeds);
    }());
    uint64_t v = rng();
    if (v == 0) v = 1; // W3C Trace Context forbids all-zero trace/span IDs
    return v;
}

void append_hex_u64(std::string& out, uint64_t v) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (int shift = 60; shift >= 0; shift -= 4) {
        out.push_back(kHex[(v >> shift) & 0xFU]);
    }
}

} // namespace

std::string generate_trace_id() {
    std::string out;
    out.reserve(32);
    append_hex_u64(out, next_random_u64());
    append_hex_u64(out, next_random_u64());
    return out;
}

std::string generate_span_id() {
    std::string out;
    out.reserve(16);
    append_hex_u64(out, next_random_u64());
    return out;
}

bool JsonlTraceExporter::record_span_slow(const TraceSpan& span) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!enabled_.load(std::memory_order_relaxed) || output_path_.empty()) {
        return false;
    }

    const std::filesystem::path file_path(output_path_);
    const std::filesystem::path parent = file_path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
    }

    const int64_t duration_ms = (span.end_ms >= span.start_ms) ? (span.end_ms - span.start_ms) : 0;
    const std::string status  = span.ok ? "OK" : "ERROR";
    const std::string tid     = span.trace_id.empty() ? generate_trace_id() : span.trace_id;
    const std::string sid     = span.span_id.empty() ? generate_span_id() : span.span_id;

    Json obj = Json::object();
    obj["trace_id"]       = tid;
    obj["span_id"]        = sid;
    obj["parent_span_id"] = span.parent_span_id;
    obj["name"]           = span.name;
    obj["profile_id"]     = span.profile_id;
    obj["start_ms"]       = span.start_ms;
    obj["end_ms"]         = span.end_ms;
    obj["duration_ms"]    = duration_ms;
    obj["status"]         = status;
    obj["ok"]             = span.ok;
    obj["verdict"]        = span.verdict;
    if (!span.error.empty()) {
        obj["error"] = span.error;
    }

    // Top-level OTel GenAI / Langfuse semantic fields for direct JSONL consumption.
    obj["gen_ai.request.model"]                 = span.model;
    obj["gen_ai.usage.input_tokens"]            = span.prompt_tokens;
    obj["gen_ai.usage.cache_read_input_tokens"] = span.cached_tokens;
    obj["gen_ai.usage.output_tokens"]           = span.completion_tokens;

    // Nested OTel attributes block for standard OTel collectors.
    Json attrs = Json::object();
    attrs["gen_ai.request.model"]                 = span.model;
    attrs["gen_ai.usage.input_tokens"]            = span.prompt_tokens;
    attrs["gen_ai.usage.cache_read_input_tokens"] = span.cached_tokens;
    attrs["gen_ai.usage.output_tokens"]           = span.completion_tokens;
    attrs["harness.profile_id"]                   = span.profile_id;
    attrs["harness.verdict"]                      = span.verdict;
    obj["attributes"] = std::move(attrs);

    std::ofstream ofs(file_path, std::ios::out | std::ios::app | std::ios::binary);
    if (!ofs.is_open()) {
        return false;
    }
    const std::string line = obj.dump();
    ofs.write(line.data(), static_cast<std::streamsize>(line.size()));
    ofs.put('\n');
    ofs.flush();
    if (!ofs.good()) {
        return false;
    }
    spans_written_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void JsonlTraceExporter::enable(const std::string& path) {
    std::lock_guard<std::mutex> lk(mu_);
    output_path_ = path;
    enabled_.store(!output_path_.empty(), std::memory_order_release);
}

bool JsonlTraceExporter::enable_checked(const std::string& path, std::string& err) {
    errno = 0;
    std::ofstream probe(path, std::ios::out | std::ios::app | std::ios::binary);
    if (!probe.is_open()) {
        err = "cannot write trace file '" + path + "': " +
              (errno != 0 ? std::strerror(errno) : "open failed");
        return false;
    }
    probe.close();
    enable(path);
    return true;
}

std::string JsonlTraceExporter::output_path() const {
    std::lock_guard<std::mutex> lk(mu_);
    return output_path_;
}

// ============================================================================
// 3. Security Modes (--restricted / --safe-mode)
// ============================================================================

namespace {

std::string normalize_flag_token(std::string s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    s = s.substr(a, b - a);
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string generate_safe_mode_ask_id(const std::string& tool_name) {
    static std::atomic<uint64_t> s_seq{1};
    const uint64_t n = s_seq.fetch_add(1, std::memory_order_relaxed);
    return "safe_" + tool_name + "_" + std::to_string(n);
}

} // namespace

SecurityModeProfile SecurityModePolicy::profile_for(SecurityMode mode) {
    SecurityModeProfile p;
    p.mode = mode;
    switch (mode) {
        case SecurityMode::Standard:
            p.enforce_landlock            = false;
            p.enforce_seccomp             = false;
            p.allow_shell_exec            = true;
            p.allow_workspace_writes      = true;
            p.allow_external_writes       = false;
            p.defer_all_mutations         = false;
            p.require_pinned_repo_hooks   = true;
            p.block_all_repo_hooks        = false;
            p.block_untrusted_mcp_servers = false;
            return p;
        case SecurityMode::Restricted:
            p.enforce_landlock            = true;
            p.enforce_seccomp             = true;
            p.allow_shell_exec            = false;
            p.allow_workspace_writes      = true;
            p.allow_external_writes       = false;
            p.defer_all_mutations         = false;
            p.require_pinned_repo_hooks   = true;
            p.block_all_repo_hooks        = false;
            p.block_untrusted_mcp_servers = false;
            return p;
        case SecurityMode::SafeMode:
            p.enforce_landlock            = true;
            p.enforce_seccomp             = true;
            p.allow_shell_exec            = false;
            p.allow_workspace_writes      = false;
            p.allow_external_writes       = false;
            p.defer_all_mutations         = true;
            p.require_pinned_repo_hooks   = true;
            p.block_all_repo_hooks        = true;
            p.block_untrusted_mcp_servers = true;
            return p;
    }
    return p;
}

bool SecurityModePolicy::parse_mode(const std::string& name_or_flag, SecurityMode& out) {
    const std::string s = normalize_flag_token(name_or_flag);
    if (s == "standard" || s == "--standard" || s == "default") {
        out = SecurityMode::Standard;
        return true;
    }
    if (s == "restricted" || s == "--restricted") {
        out = SecurityMode::Restricted;
        return true;
    }
    if (s == "safe" || s == "safe-mode" || s == "safe_mode" || s == "--safe-mode" || s == "--safe") {
        out = SecurityMode::SafeMode;
        return true;
    }
    return false;
}

bool SecurityModePolicy::is_read_only_tool(const std::string& tool_name) {
    if (SafetyPolicy::is_read_only_tool(tool_name)) return true;
    return tool_name == "read_file_hashline" ||
           tool_name == "tool_search" ||
           tool_name == "git_log" ||
           tool_name == "list_dir";
}

bool SecurityModePolicy::is_shell_or_exec_tool(const std::string& tool_name) {
    return tool_name == "run_command" ||
           tool_name == "bash" ||
           tool_name == "sh" ||
           tool_name == "shell" ||
           tool_name == "exec" ||
           tool_name == "execute" ||
           tool_name == "terminal" ||
           tool_name == "run_shell" ||
           tool_name == "spawn_process";
}

bool SecurityModePolicy::is_workspace_edit_tool(const std::string& tool_name) {
    return tool_name == "edit_file" ||
           tool_name == "edit_file_hashline" ||
           tool_name == "write_file" ||
           tool_name == "create_file" ||
           tool_name == "patch_file" ||
           tool_name == "apply_patch" ||
           tool_name == "delete_file" ||
           tool_name == "rename_file" ||
           tool_name == "mkdir";
}

bool SecurityModePolicy::is_mcp_tool(const std::string& tool_name) {
    return tool_name.rfind("mcp__", 0) == 0 ||
           tool_name.rfind("mcp:", 0) == 0 ||
           tool_name.rfind("mcp.", 0) == 0;
}

HookOutcome SecurityModePolicy::evaluate_tool(SecurityMode mode,
                                              const std::string& tool_name,
                                              const std::string& target_path,
                                              const std::string& workspace_dir,
                                              bool mcp_server_trusted) {
    const bool has_path = !target_path.empty();
    const bool path_ok  = !has_path ||
                          (!workspace_dir.empty() &&
                           SafetyPolicy::is_path_within_workspace(workspace_dir, target_path));

    if (mode == SecurityMode::Standard) {
        if (has_path && !workspace_dir.empty() && !path_ok) {
            return {HookDecision::Block,
                    "Path outside workspace in standard mode: " + target_path, 2};
        }
        return {HookDecision::Allow, "", 0};
    }

    if (mode == SecurityMode::Restricted) {
        if (is_shell_or_exec_tool(tool_name)) {
            return {HookDecision::Block,
                    "Shell/exec tool blocked in --restricted mode: " + tool_name, 2};
        }
        if (has_path && !path_ok) {
            return {HookDecision::Block,
                    "External path access blocked in --restricted mode: " + target_path, 2};
        }
        if (is_read_only_tool(tool_name)) {
            return {HookDecision::Allow, "", 0};
        }
        if (is_workspace_edit_tool(tool_name)) {
            if (!has_path) {
                return {HookDecision::Block,
                        "Workspace edit tool requires an explicit in-workspace target path in --restricted mode: " +
                            tool_name,
                        2};
            }
            return {HookDecision::Allow, "Workspace-confined edit allowed in --restricted mode", 0};
        }
        return {HookDecision::Block,
                "Non-read-only tool blocked in --restricted mode: " + tool_name, 2};
    }

    // SecurityMode::SafeMode (--safe-mode)
    if (is_mcp_tool(tool_name) && !mcp_server_trusted) {
        return {HookDecision::Block,
                "Untrusted MCP tool blocked in --safe-mode: " + tool_name, 2};
    }
    if (has_path && !workspace_dir.empty() && !path_ok) {
        return {HookDecision::Block,
                "External path blocked in --safe-mode: " + target_path, 2};
    }
    if (is_read_only_tool(tool_name)) {
        return {HookDecision::Allow, "", 0};
    }

    HookOutcome deferred;
    deferred.action    = HookDecision::Defer;
    deferred.reason    = "Explicit approval required in --safe-mode for mutating/exec tool: " + tool_name;
    deferred.exit_code = 0;
    deferred.ask_id    = generate_safe_mode_ask_id(tool_name);
    return deferred;
}

HookOutcome SecurityModePolicy::evaluate_hook(SecurityMode mode,
                                              HookOrigin origin,
                                              bool is_pinned_and_verified) {
    if (origin == HookOrigin::InProcess) {
        return {HookDecision::Allow, "", 0};
    }
    if (mode == SecurityMode::SafeMode) {
        if (origin == HookOrigin::RepoLocal) {
            HookOutcome out;
            out.action        = HookDecision::Block;
            out.reason        = "All repo-local hooks are blocked in --safe-mode";
            out.exit_code     = 126;
            out.trust_blocked = true;
            return out;
        }
        return {HookDecision::Allow, "", 0};
    }
    if (mode == SecurityMode::Restricted) {
        if (origin == HookOrigin::RepoLocal && !is_pinned_and_verified) {
            HookOutcome out;
            out.action        = HookDecision::Block;
            out.reason        = "Unpinned repo-local hook disabled in --restricted mode";
            out.exit_code     = 126;
            out.trust_blocked = true;
            return out;
        }
        return {HookDecision::Allow, "", 0};
    }
    // Standard mode: still honors verified repo hooks if pinning enforced.
    if (origin == HookOrigin::RepoLocal && !is_pinned_and_verified) {
        HookOutcome out;
        out.action        = HookDecision::Block;
        out.reason        = "Unpinned repo-local hook blocked (trusted_hash required)";
        out.exit_code     = 126;
        out.trust_blocked = true;
        return out;
    }
    return {HookDecision::Allow, "", 0};
}

HookOutcome SecurityModePolicy::evaluate_mcp_server(SecurityMode mode,
                                                    const std::string& server_name,
                                                    bool is_trusted) {
    if (mode == SecurityMode::SafeMode && !is_trusted) {
        return {HookDecision::Block,
                "Untrusted MCP server blocked in --safe-mode: " + server_name, 2};
    }
    return {HookDecision::Allow, "", 0};
}

// ============================================================================
// 4. Real Linux Kernel Sandboxing (Landlock LSM + Seccomp-BPF)
// ============================================================================

uint64_t LandlockSandbox::handled_fs_mask_for_abi(int abi_version) {
#if defined(__linux__)
    if (abi_version < 1) return 0;
    uint64_t mask =
        LANDLOCK_ACCESS_FS_EXECUTE |
        LANDLOCK_ACCESS_FS_WRITE_FILE |
        LANDLOCK_ACCESS_FS_READ_FILE |
        LANDLOCK_ACCESS_FS_READ_DIR |
        LANDLOCK_ACCESS_FS_REMOVE_DIR |
        LANDLOCK_ACCESS_FS_REMOVE_FILE |
        LANDLOCK_ACCESS_FS_MAKE_CHAR |
        LANDLOCK_ACCESS_FS_MAKE_DIR |
        LANDLOCK_ACCESS_FS_MAKE_REG |
        LANDLOCK_ACCESS_FS_MAKE_SOCK |
        LANDLOCK_ACCESS_FS_MAKE_FIFO |
        LANDLOCK_ACCESS_FS_MAKE_BLOCK |
        LANDLOCK_ACCESS_FS_MAKE_SYM;
    if (abi_version >= 2) {
        mask |= LANDLOCK_ACCESS_FS_REFER;
    }
    if (abi_version >= 3) {
        mask |= LANDLOCK_ACCESS_FS_TRUNCATE;
    }
    if (abi_version >= 5) {
        mask |= LANDLOCK_ACCESS_FS_IOCTL_DEV;
    }
    return mask;
#else
    (void)abi_version;
    return 0;
#endif
}

int LandlockSandbox::probe_abi_version(std::string* err, int* out_errno) {
    if (err) err->clear();
    if (out_errno) *out_errno = 0;
#if defined(__linux__)
    long abi = ::syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 0) {
        const int saved = errno;
        if (out_errno) *out_errno = saved;
        if (err) *err = std::string("Landlock unavailable: ") + std::strerror(saved);
        return -1;
    }
    return static_cast<int>(abi);
#else
    if (out_errno) *out_errno = ENOSYS;
    if (err) *err = "Landlock is only supported on Linux";
    return -1;
#endif
}

bool LandlockSandbox::is_supported() {
    return probe_abi_version(nullptr) >= 1;
}

#if defined(__linux__)
namespace {

bool add_landlock_path_rule(int ruleset_fd,
                            const std::string& path,
                            uint64_t desired_access,
                            uint64_t handled_fs,
                            bool optional_if_missing,
                            std::string& err) {
    if (path.empty()) return true;

    int fd = ::open(path.c_str(), O_PATH | O_CLOEXEC);
    if (fd < 0) {
        if (optional_if_missing &&
            (errno == ENOENT || errno == ENOTDIR || errno == EACCES || errno == ENXIO || errno == ELOOP)) {
            return true;
        }
        err = "Landlock open(" + path + ") failed: " + std::strerror(errno);
        return false;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        const int saved = errno;
        ::close(fd);
        err = "Landlock fstat(" + path + ") failed: " + std::strerror(saved);
        return false;
    }

    uint64_t allowed = desired_access & handled_fs;
    if (!S_ISDIR(st.st_mode)) {
        // Non-directory inodes (regular files, char devices like /dev/null) only accept file access bits.
        constexpr uint64_t kFileRights =
            LANDLOCK_ACCESS_FS_EXECUTE |
            LANDLOCK_ACCESS_FS_WRITE_FILE |
            LANDLOCK_ACCESS_FS_READ_FILE |
            LANDLOCK_ACCESS_FS_TRUNCATE |
            LANDLOCK_ACCESS_FS_IOCTL_DEV;
        allowed &= kFileRights;
    }

    if (allowed == 0) {
        ::close(fd);
        return true;
    }

    struct landlock_path_beneath_attr path_beneath{};
    path_beneath.allowed_access = allowed;
    path_beneath.parent_fd      = fd;

    long rc = ::syscall(SYS_landlock_add_rule,
                        ruleset_fd,
                        LANDLOCK_RULE_PATH_BENEATH,
                        &path_beneath,
                        0);
    const int saved = errno;
    ::close(fd);

    if (rc < 0) {
        err = "Landlock add_rule(" + path + ") failed: " + std::strerror(saved);
        return false;
    }
    return true;
}

// Binary-compatible UAPI layout for struct landlock_ruleset_attr through ABI v6+.
struct LandlockRulesetAttrCompat {
    uint64_t handled_access_fs  = 0;
    uint64_t handled_access_net = 0;
    uint64_t scoped             = 0;
};
static_assert(sizeof(LandlockRulesetAttrCompat) == 24, "landlock_ruleset_attr ABI v6 layout");

std::string trim_ascii_ws(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool read_small_regular_file_nofollow(const std::filesystem::path& p,
                                      std::string& out,
                                      size_t max_bytes = 4096) {
    out.clear();
    int fd = ::open(p.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }
    char buf[512];
    while (out.size() < max_bytes) {
        const size_t want = std::min(sizeof(buf), max_bytes - out.size());
        const ssize_t n = ::read(fd, buf, want);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (n == 0) break;
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return true;
}

struct GitWorktreeDirs {
    std::string              common_dir;
    std::string              gitdir;
    std::vector<std::string> rw_subdirs;
};

// P2-H2: Safely parse `<workspace>/.git` (regular file `gitdir: <path>`) and
// `<gitdir>/commondir` (default `"../.."`). Validates git worktree structure
// (including `<gitdir>/gitdir` backlink to `<workspace>/.git`) so a forged `.git`
// file cannot trick the sandbox into granting writes to arbitrary directories.
bool resolve_git_worktree_dirs(const std::string& workspace_dir, GitWorktreeDirs& out) {
    out = GitWorktreeDirs{};
    if (workspace_dir.empty()) return false;

    std::error_code ec;
    const std::filesystem::path ws_canon =
        std::filesystem::weakly_canonical(std::filesystem::absolute(workspace_dir, ec), ec);
    if (ec || ws_canon.empty()) return false;

    const std::filesystem::path dot_git = ws_canon / ".git";
    std::string dot_git_content;
    if (!read_small_regular_file_nofollow(dot_git, dot_git_content)) {
        return false; // Either normal .git directory or not a git repo.
    }

    const std::string trimmed = trim_ascii_ws(dot_git_content);
    constexpr const char* kPrefix = "gitdir:";
    if (trimmed.rfind(kPrefix, 0) != 0) return false;

    const std::string raw_gitdir = trim_ascii_ws(trimmed.substr(7));
    if (raw_gitdir.empty()) return false;

    std::filesystem::path gitdir_path(raw_gitdir);
    if (gitdir_path.is_relative()) {
        gitdir_path = ws_canon / gitdir_path;
    }
    const std::filesystem::path gitdir_canon = std::filesystem::canonical(gitdir_path, ec);
    if (ec || gitdir_canon.empty() || !std::filesystem::is_directory(gitdir_canon, ec) || ec) {
        return false;
    }

    // Check linked worktree layout: `<gitdir>/HEAD` + `<gitdir>/gitdir` backlink -> `<ws>/.git`.
    std::string backlink_raw;
    const bool has_backlink = read_small_regular_file_nofollow(gitdir_canon / "gitdir", backlink_raw);
    if (has_backlink) {
        const std::string backlink_trimmed = trim_ascii_ws(backlink_raw);
        if (backlink_trimmed.empty()) return false;
        std::filesystem::path bl_path(backlink_trimmed);
        if (bl_path.is_relative()) {
            bl_path = gitdir_canon / bl_path;
        }
        std::error_code bl_ec;
        const std::filesystem::path bl_canon = std::filesystem::weakly_canonical(bl_path, bl_ec);
        const std::filesystem::path expected_dot_git = std::filesystem::weakly_canonical(dot_git, bl_ec);
        if (bl_ec || bl_canon != expected_dot_git) {
            return false; // Forged `.git` pointing at unrelated directory!
        }

        std::string commondir_raw;
        std::string commondir_rel = "../..";
        if (read_small_regular_file_nofollow(gitdir_canon / "commondir", commondir_raw)) {
            const std::string c = trim_ascii_ws(commondir_raw);
            if (!c.empty()) commondir_rel = c;
        }

        std::filesystem::path common_path(commondir_rel);
        if (common_path.is_relative()) {
            common_path = gitdir_canon / common_path;
        }
        std::error_code cm_ec;
        const std::filesystem::path common_canon = std::filesystem::canonical(common_path, cm_ec);
        if (cm_ec || common_canon.empty() || !std::filesystem::is_directory(common_canon, cm_ec) || cm_ec) {
            return false;
        }
        if (!std::filesystem::is_regular_file(common_canon / "HEAD", cm_ec) || cm_ec ||
            !std::filesystem::is_directory(common_canon / "objects", cm_ec) || cm_ec) {
            return false;
        }

        out.common_dir = common_canon.string();
        if (gitdir_canon != common_canon) {
            out.gitdir = gitdir_canon.string();
        }
        static constexpr const char* kRwSubdirs[] = {"objects", "refs", "logs"};
        for (const char* sub : kRwSubdirs) {
            std::error_code sub_ec;
            const auto p = common_canon / sub;
            if (std::filesystem::is_directory(p, sub_ec) && !sub_ec) {
                out.rw_subdirs.push_back(p.string());
            }
        }
        if (!out.gitdir.empty()) {
            out.rw_subdirs.push_back(out.gitdir);
        }
        return true;
    }

    // Fallback for git submodules (`gitdir` itself is the module git dir with HEAD + objects/):
    // Grant RO on `gitdir` and RW ONLY on objects/refs/logs (NEVER config or hooks!).
    std::error_code sm_ec;
    if (std::filesystem::is_regular_file(gitdir_canon / "HEAD", sm_ec) && !sm_ec &&
        std::filesystem::is_directory(gitdir_canon / "objects", sm_ec) && !sm_ec) {
        out.common_dir = gitdir_canon.string();
        static constexpr const char* kRwSubdirs[] = {"objects", "refs", "logs"};
        for (const char* sub : kRwSubdirs) {
            std::error_code sub_ec;
            const auto p = gitdir_canon / sub;
            if (std::filesystem::is_directory(p, sub_ec) && !sub_ec) {
                out.rw_subdirs.push_back(p.string());
            }
        }
        return true;
    }

    return false;
}

void push_unique_path(std::vector<std::string>& vec, const std::string& p) {
    if (p.empty()) return;
    if (std::find(vec.begin(), vec.end(), p) == vec.end()) {
        vec.push_back(p);
    }
}

void augment_landlock_policy_for_worktree(LandlockPolicy& policy) {
    GitWorktreeDirs wt;
    if (!resolve_git_worktree_dirs(policy.workspace_dir, wt)) {
        return;
    }
    push_unique_path(policy.ro_paths, wt.common_dir);
    if (policy.workspace_read_only) {
        if (!wt.gitdir.empty()) {
            push_unique_path(policy.ro_paths, wt.gitdir);
        }
    } else {
        for (const auto& rw : wt.rw_subdirs) {
            push_unique_path(policy.rw_paths, rw);
        }
    }
}

bool is_secret_env_var_name(const std::string& name) {
    if (name.empty()) return false;
    std::string up;
    up.reserve(name.size());
    for (char c : name) {
        up.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }

    if (up.find("_API_KEY") != std::string::npos ||
        up.find("_TOKEN") != std::string::npos ||
        up.find("_SECRET") != std::string::npos ||
        up.find("_PASSWORD") != std::string::npos ||
        up.find("_CREDENTIAL") != std::string::npos) {
        return true;
    }
    if (up == "API_KEY" || up == "TOKEN" || up == "SECRET" ||
        up == "PASSWORD" || up == "CREDENTIAL") {
        return true;
    }

    static constexpr const char* kSecretPrefixes[] = {
        "AWS_", "OPENAI_", "ANTHROPIC_", "GEMINI_", "GOOGLE_API",
        "OPENROUTER_", "DEEPINFRA_", "GH_TOKEN", "GITHUB_TOKEN",
        "NPM_TOKEN", "CARGO_REGISTRY_TOKEN"
    };
    for (const char* pref : kSecretPrefixes) {
        if (up.rfind(pref, 0) == 0) {
            return true;
        }
    }
    return false;
}

void strip_secret_env_vars(const std::vector<std::pair<std::string, std::string>>& overrides) {
    if (!environ) return;
    std::vector<std::string> to_unset;
    for (char** ep = environ; *ep != nullptr; ++ep) {
        const char* entry = *ep;
        const char* eq = std::strchr(entry, '=');
        const std::string key = eq ? std::string(entry, static_cast<size_t>(eq - entry)) : std::string(entry);
        if (!is_secret_env_var_name(key)) continue;

        bool explicitly_overridden = false;
        for (const auto& kv : overrides) {
            if (kv.first == key) {
                explicitly_overridden = true;
                break;
            }
        }
        if (!explicitly_overridden) {
            to_unset.push_back(key);
        }
    }
    for (const auto& key : to_unset) {
        ::unsetenv(key.c_str());
    }
}

} // namespace
#endif

bool LandlockSandbox::apply_in_current_process(const LandlockPolicy& policy,
                                               std::string& err,
                                               int* out_abi_version) {
    err.clear();
    if (out_abi_version) *out_abi_version = -1;

#if defined(__linux__)
    const int abi = probe_abi_version(&err);
    if (abi < 1) {
        return false;
    }
    if (out_abi_version) *out_abi_version = abi;

    const uint64_t handled_fs = handled_fs_mask_for_abi(abi);
    const uint64_t ro_rights  =
        (LANDLOCK_ACCESS_FS_READ_FILE |
         LANDLOCK_ACCESS_FS_READ_DIR |
         LANDLOCK_ACCESS_FS_EXECUTE) & handled_fs;
    const uint64_t ws_rights =
        policy.workspace_read_only
            ? (policy.allow_execute_in_workspace
                   ? ro_rights
                   : (ro_rights & ~static_cast<uint64_t>(LANDLOCK_ACCESS_FS_EXECUTE)))
            : (policy.allow_execute_in_workspace
                   ? handled_fs
                   : (handled_fs & ~static_cast<uint64_t>(LANDLOCK_ACCESS_FS_EXECUTE)));

    LandlockRulesetAttrCompat attr{};
    attr.handled_access_fs = handled_fs;
    size_t attr_size = 8; // ABI 1..3: handled_access_fs
    if (abi >= 6) {
        // P2-C1 + Codex H4: Block abstract Unix sockets AND signaling processes outside domain!
        attr.scoped = LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET | LANDLOCK_SCOPE_SIGNAL;
        attr_size = 24;   // ABI >= 6: handled_access_fs + handled_access_net + scoped
    } else if (abi >= 4) {
        attr_size = 16;   // ABI 4..5: handled_access_fs + handled_access_net
    }

    int ruleset_fd = static_cast<int>(
        ::syscall(SYS_landlock_create_ruleset, &attr, attr_size, 0));
    if (ruleset_fd < 0) {
        err = std::string("landlock_create_ruleset failed: ") + std::strerror(errno);
        return false;
    }

    auto fail_close = [&](const std::string& msg) {
        err = msg;
        ::close(ruleset_fd);
        return false;
    };

    if (!policy.workspace_dir.empty()) {
        std::error_code ec;
        std::filesystem::path ws_path(policy.workspace_dir);
        std::filesystem::path ws_canon = std::filesystem::weakly_canonical(std::filesystem::absolute(ws_path, ec), ec);
        const std::string ws_rule_path = (!ec && !ws_canon.empty()) ? ws_canon.string() : policy.workspace_dir;
        if (!add_landlock_path_rule(ruleset_fd, ws_rule_path, ws_rights, handled_fs, false, err)) {
            return fail_close(err);
        }

        // P2-H2: Fallback worktree rule resolution for direct callers of apply_in_current_process
        // (when not already pre-augmented by the trusted parent in run_sandboxed_child_impl).
        GitWorktreeDirs wt;
        if (resolve_git_worktree_dirs(ws_rule_path, wt) &&
            std::find(policy.ro_paths.begin(), policy.ro_paths.end(), wt.common_dir) == policy.ro_paths.end()) {
            const uint64_t git_ro_rights =
                (LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR) & handled_fs;
            const uint64_t git_rw_rights =
                handled_fs & ~static_cast<uint64_t>(LANDLOCK_ACCESS_FS_EXECUTE);
            if (!add_landlock_path_rule(ruleset_fd, wt.common_dir, git_ro_rights, handled_fs, true, err)) {
                return fail_close(err);
            }
            if (policy.workspace_read_only) {
                if (!wt.gitdir.empty() &&
                    !add_landlock_path_rule(ruleset_fd, wt.gitdir, git_ro_rights, handled_fs, true, err)) {
                    return fail_close(err);
                }
            } else {
                for (const auto& rw : wt.rw_subdirs) {
                    if (!add_landlock_path_rule(ruleset_fd, rw, git_rw_rights, handled_fs, true, err)) {
                        return fail_close(err);
                    }
                }
            }
        }
    }

    for (const auto& p : policy.rw_paths) {
        if (!add_landlock_path_rule(ruleset_fd, p, handled_fs, handled_fs, false, err)) {
            return fail_close(err);
        }
    }

    for (const auto& p : policy.ro_paths) {
        if (!add_landlock_path_rule(ruleset_fd, p, ro_rights, handled_fs, false, err)) {
            return fail_close(err);
        }
    }

    if (policy.allow_default_system_ro) {
        // Strictly read+exec system roots (NEVER writable).
        static constexpr const char* kSystemRoDirs[] = {
            "/usr", "/bin", "/sbin", "/lib", "/lib64", "/lib32",
            "/etc", "/proc", "/sys", "/opt"
        };
        for (const char* dir : kSystemRoDirs) {
            if (!add_landlock_path_rule(ruleset_fd, dir, ro_rights, handled_fs, true, err)) {
                return fail_close(err);
            }
        }

        // P2-H3: Resolve /etc/resolv.conf symlink (e.g. systemd-resolved's
        // /run/systemd/resolve/stub-resolv.conf) and allow strictly READ-ONLY access
        // so DNS resolution works inside the sandbox.
        {
            char resolved_resolv[PATH_MAX];
            if (::realpath("/etc/resolv.conf", resolved_resolv) != nullptr) {
                const std::string resolv_real(resolved_resolv);
                if (!add_landlock_path_rule(ruleset_fd, resolv_real, ro_rights, handled_fs, true, err)) {
                    return fail_close(err);
                }
                const std::filesystem::path parent = std::filesystem::path(resolv_real).parent_path();
                if (parent == "/run/systemd/resolve") {
                    if (!add_landlock_path_rule(ruleset_fd, parent.string(), ro_rights, handled_fs, true, err)) {
                        return fail_close(err);
                    }
                }
            }
        }

        // Standard character devices: /dev/null allows write/truncate (for >/dev/null);
        // /dev/zero, /dev/urandom, /dev/random are read-only + ioctl.
        // P2-H5: /dev/tty and /dev/pts are intentionally EXCLUDED (blocks TIOCSTI injection).
        const uint64_t devnull_rights =
            (LANDLOCK_ACCESS_FS_READ_FILE |
             LANDLOCK_ACCESS_FS_WRITE_FILE |
             LANDLOCK_ACCESS_FS_TRUNCATE |
             LANDLOCK_ACCESS_FS_IOCTL_DEV) & handled_fs;
        if (!add_landlock_path_rule(ruleset_fd, "/dev/null", devnull_rights, handled_fs, true, err)) {
            return fail_close(err);
        }

        const uint64_t dev_ro_rights =
            (LANDLOCK_ACCESS_FS_READ_FILE |
             LANDLOCK_ACCESS_FS_READ_DIR |
             LANDLOCK_ACCESS_FS_IOCTL_DEV) & handled_fs;
        static constexpr const char* kDeviceRoPaths[] = {
            "/dev/zero", "/dev/urandom", "/dev/random"
        };
        for (const char* dev : kDeviceRoPaths) {
            if (!add_landlock_path_rule(ruleset_fd, dev, dev_ro_rights, handled_fs, true, err)) {
                return fail_close(err);
            }
        }

        // P2-H8: Optional user toolchain directories — strictly executable/runtime subdirs
        // ONLY (READ-ONLY, NEVER writable; NEVER granting RO to ~/.cargo/credentials.toml,
        // ~/.local/share, ~/.config/git, or ~/.gitconfig!).
        if (const char* home = std::getenv("HOME"); home && *home) {
            const std::string h(home);
            static constexpr const char* kUserRoSuffixes[] = {
                "/.cargo/bin",
                "/.local/bin",
                "/.local/lib",
                "/.rustup/toolchains",
                "/.nvm",
                "/.pyenv"
            };
            for (const char* suf : kUserRoSuffixes) {
                if (!add_landlock_path_rule(ruleset_fd, h + suf, ro_rights, handled_fs, true, err)) {
                    return fail_close(err);
                }
            }
        }
    }

    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        return fail_close(std::string("prctl(PR_SET_NO_NEW_PRIVS) failed: ") + std::strerror(errno));
    }

    long rc = ::syscall(SYS_landlock_restrict_self, ruleset_fd, 0);
    const int saved = errno;
    ::close(ruleset_fd);

    if (rc < 0) {
        err = std::string("landlock_restrict_self failed: ") + std::strerror(saved);
        return false;
    }
    return true;
#else
    (void)policy;
    err = "Landlock is only supported on Linux";
    return false;
#endif
}

bool SeccompSandbox::is_supported() {
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
    return true;
#else
    return false;
#endif
}

std::vector<std::string> SeccompSandbox::blocked_syscall_names() {
    return {
        "ptrace", "mount", "umount2", "kexec_load", "kexec_file_load", "bpf",
        "init_module", "finit_module", "delete_module",
        "reboot", "unshare", "setns",
        "fsopen", "fsconfig", "fsmount", "move_mount",
        "open_tree", "mount_setattr", "open_by_handle_at", "process_vm_writev",
        "io_uring_setup", "io_uring_enter", "io_uring_register", "socket(AF_UNIX)"
    };
}

bool SeccompSandbox::apply_in_current_process(std::string& err, int* out_errno) {
    err.clear();
    if (out_errno) *out_errno = 0;
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
#if defined(__x86_64__)
    constexpr uint32_t kExpectedArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
    constexpr uint32_t kExpectedArch = AUDIT_ARCH_AARCH64;
#endif

    std::vector<uint32_t> denied_nrs;
#ifdef __NR_ptrace
    denied_nrs.push_back(static_cast<uint32_t>(__NR_ptrace));
#endif
#ifdef __NR_mount
    denied_nrs.push_back(static_cast<uint32_t>(__NR_mount));
#endif
#ifdef __NR_umount2
    denied_nrs.push_back(static_cast<uint32_t>(__NR_umount2));
#endif
#ifdef __NR_kexec_load
    denied_nrs.push_back(static_cast<uint32_t>(__NR_kexec_load));
#endif
#ifdef __NR_kexec_file_load
    denied_nrs.push_back(static_cast<uint32_t>(__NR_kexec_file_load));
#endif
#ifdef __NR_bpf
    denied_nrs.push_back(static_cast<uint32_t>(__NR_bpf));
#endif
#ifdef __NR_init_module
    denied_nrs.push_back(static_cast<uint32_t>(__NR_init_module));
#endif
#ifdef __NR_finit_module
    denied_nrs.push_back(static_cast<uint32_t>(__NR_finit_module));
#endif
#ifdef __NR_delete_module
    denied_nrs.push_back(static_cast<uint32_t>(__NR_delete_module));
#endif
#ifdef __NR_reboot
    denied_nrs.push_back(static_cast<uint32_t>(__NR_reboot));
#endif
#ifdef __NR_unshare
    denied_nrs.push_back(static_cast<uint32_t>(__NR_unshare));
#endif
#ifdef __NR_setns
    denied_nrs.push_back(static_cast<uint32_t>(__NR_setns));
#endif
#ifdef __NR_fsopen
    denied_nrs.push_back(static_cast<uint32_t>(__NR_fsopen));
#endif
#ifdef __NR_fsconfig
    denied_nrs.push_back(static_cast<uint32_t>(__NR_fsconfig));
#endif
#ifdef __NR_fsmount
    denied_nrs.push_back(static_cast<uint32_t>(__NR_fsmount));
#endif
#ifdef __NR_move_mount
    denied_nrs.push_back(static_cast<uint32_t>(__NR_move_mount));
#endif
#ifdef __NR_open_tree
    denied_nrs.push_back(static_cast<uint32_t>(__NR_open_tree));
#endif
#ifdef __NR_mount_setattr
    denied_nrs.push_back(static_cast<uint32_t>(__NR_mount_setattr));
#endif
#ifdef __NR_open_by_handle_at
    denied_nrs.push_back(static_cast<uint32_t>(__NR_open_by_handle_at));
#endif
#ifdef __NR_process_vm_writev
    denied_nrs.push_back(static_cast<uint32_t>(__NR_process_vm_writev));
#endif
#ifdef __NR_swapon
    denied_nrs.push_back(static_cast<uint32_t>(__NR_swapon));
#endif
#ifdef __NR_swapoff
    denied_nrs.push_back(static_cast<uint32_t>(__NR_swapoff));
#endif
#ifdef __NR_pivot_root
    denied_nrs.push_back(static_cast<uint32_t>(__NR_pivot_root));
#endif
#ifdef __NR_chroot
    denied_nrs.push_back(static_cast<uint32_t>(__NR_chroot));
#endif
#ifdef __NR_perf_event_open
    denied_nrs.push_back(static_cast<uint32_t>(__NR_perf_event_open));
#endif
#ifdef __NR_keyctl
    denied_nrs.push_back(static_cast<uint32_t>(__NR_keyctl));
#endif
#ifdef __NR_add_key
    denied_nrs.push_back(static_cast<uint32_t>(__NR_add_key));
#endif
#ifdef __NR_request_key
    denied_nrs.push_back(static_cast<uint32_t>(__NR_request_key));
#endif
    // P2-C1: Deny io_uring syscalls (prevents async kernel ring sandbox bypass).
    denied_nrs.push_back(static_cast<uint32_t>(__NR_io_uring_setup));
    denied_nrs.push_back(static_cast<uint32_t>(__NR_io_uring_enter));
    denied_nrs.push_back(static_cast<uint32_t>(__NR_io_uring_register));

    const uint32_t kRetEperm =
        SECCOMP_RET_ERRNO | (static_cast<uint32_t>(EPERM) & SECCOMP_RET_DATA);

    std::vector<struct sock_filter> filter;
    filter.reserve(12 + denied_nrs.size() * 2);

    // 1. Validate syscall architecture (blocks compat ABI bypass).
    filter.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                              static_cast<uint32_t>(offsetof(struct seccomp_data, arch))));
    filter.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kExpectedArch, 1, 0));
    filter.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS));

    // 2. Load syscall number.
    filter.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                              static_cast<uint32_t>(offsetof(struct seccomp_data, nr))));

#if defined(__x86_64__)
    // Codex H6: Reject x32 ABI syscalls (nr >= __X32_SYSCALL_BIT = 0x40000000) with EPERM.
    constexpr uint32_t kX32SyscallBit = 0x40000000U;
    filter.push_back(BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, kX32SyscallBit, 0, 1));
    filter.push_back(BPF_STMT(BPF_RET | BPF_K, kRetEperm));
#endif

    // 3. Return EPERM on each high-risk syscall.
    for (uint32_t nr : denied_nrs) {
        filter.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, nr, 0, 1));
        filter.push_back(BPF_STMT(BPF_RET | BPF_K, kRetEperm));
    }

    // 3b. P2-C1: Deny socket(AF_UNIX, ...) with EPERM (blocks Unix socket escape to
    //     Docker/D-Bus/Wayland/SSH-agent/abstract sockets while keeping socketpair() allowed).
    //     On little-endian x86_64/aarch64, low 32 bits of args[0] live at offset 16.
#ifdef __NR_socket
    filter.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K,
                              static_cast<uint32_t>(__NR_socket), 0, 3));
    filter.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                              static_cast<uint32_t>(offsetof(struct seccomp_data, args[0]))));
    filter.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K,
                              static_cast<uint32_t>(AF_UNIX), 0, 1));
    filter.push_back(BPF_STMT(BPF_RET | BPF_K, kRetEperm));
#endif

    // 4. Allow all other normal process syscalls.
    filter.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));

    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        const int saved = errno;
        if (out_errno) *out_errno = saved;
        err = std::string("prctl(PR_SET_NO_NEW_PRIVS) failed: ") + std::strerror(saved);
        return false;
    }

    struct sock_fprog prog{};
    prog.len    = static_cast<unsigned short>(filter.size());
    prog.filter = filter.data();

    long rc = ::syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog);
    if (rc < 0 && errno == ENOSYS) {
        rc = ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog);
    }
    if (rc < 0) {
        const int saved = errno;
        if (out_errno) *out_errno = saved;
        err = std::string("seccomp(SECCOMP_SET_MODE_FILTER) failed: ") + std::strerror(saved);
        return false;
    }
    return true;
#else
    if (out_errno) *out_errno = ENOSYS;
    err = "Seccomp-BPF is only supported on Linux x86_64/aarch64";
    return false;
#endif
}

bool apply_kernel_sandbox_in_current_process(const KernelSandboxConfig& cfg,
                                             std::string& err,
                                             int* out_landlock_abi,
                                             std::string* out_warning,
                                             bool* out_seccomp_applied) {
    err.clear();
    if (out_landlock_abi) *out_landlock_abi = -1;
    if (out_warning) out_warning->clear();
    if (out_seccomp_applied) *out_seccomp_applied = false;

    if (cfg.enable_landlock) {
        std::string probe_err;
        int probe_errno = 0;
        const int abi = LandlockSandbox::probe_abi_version(&probe_err, &probe_errno);
        if (abi < 1) {
            const bool unsupported_kernel =
                (probe_errno == ENOSYS || probe_errno == EOPNOTSUPP);
            if (cfg.allow_unsupported_kernel_fallback && unsupported_kernel) {
                if (out_warning) {
                    *out_warning = "[sandbox] Landlock unavailable on this kernel; running with Seccomp-BPF / fallback";
                }
            } else {
                err = probe_err.empty() ? "Landlock unavailable" : probe_err;
                return false;
            }
        } else {
            // Landlock IS supported on this kernel: ALWAYS fail closed if setup fails!
            if (!LandlockSandbox::apply_in_current_process(cfg.landlock, err, out_landlock_abi)) {
                return false;
            }
        }
    }

    if (cfg.enable_seccomp) {
        std::string sec_err;
        int sec_errno = 0;
        if (!SeccompSandbox::apply_in_current_process(sec_err, &sec_errno)) {
            const bool unsupported_kernel =
                (sec_errno == ENOSYS || sec_errno == EOPNOTSUPP);
            if (cfg.allow_unsupported_kernel_fallback && unsupported_kernel) {
                if (out_warning) {
                    if (!out_warning->empty()) *out_warning += "; ";
                    *out_warning += "[sandbox] Seccomp-BPF unavailable on this kernel; running without syscall filter";
                }
            } else {
                err = sec_err;
                return false;
            }
        } else {
            if (out_seccomp_applied) *out_seccomp_applied = true;
        }
    }
    return true;
}

#if defined(__linux__)
namespace {

// Codex H8: Close all inherited FDs > 2 (except keep_fd) right after fork()
// before applying Landlock/Seccomp so sandboxed children cannot read/write
// leaked parent file descriptors.
void close_inherited_fds_except(int keep_fd) noexcept {
#ifdef SYS_close_range
    bool range_ok = true;
    if (keep_fd > 3) {
        if (::syscall(SYS_close_range, 3U, static_cast<unsigned int>(keep_fd - 1), 0U) != 0) {
            range_ok = false;
        }
    }
    if (range_ok) {
        const unsigned int first_after = (keep_fd >= 3) ? static_cast<unsigned int>(keep_fd + 1) : 3U;
        if (::syscall(SYS_close_range, first_after, ~0U, 0U) == 0) {
            return;
        }
    }
#endif
    if (DIR* dir = ::opendir("/proc/self/fd")) {
        const int dfd = ::dirfd(dir);
        struct dirent* ent = nullptr;
        while ((ent = ::readdir(dir)) != nullptr) {
            const char* name = ent->d_name;
            if (name[0] < '0' || name[0] > '9') continue;
            int fd = 0;
            bool valid = true;
            for (const char* p = name; *p != '\0'; ++p) {
                if (*p < '0' || *p > '9') { valid = false; break; }
                fd = fd * 10 + (*p - '0');
            }
            if (valid && fd > STDERR_FILENO && fd != keep_fd && fd != dfd) {
                ::close(fd);
            }
        }
        ::closedir(dir);
        return;
    }

    long max_fd = ::sysconf(_SC_OPEN_MAX);
    if (max_fd < 0 || max_fd > 65536) max_fd = 65536;
    for (int fd = STDERR_FILENO + 1; fd < static_cast<int>(max_fd); ++fd) {
        if (fd != keep_fd) {
            ::close(fd);
        }
    }
}

SandboxedProbeResult run_sandboxed_child_impl(const KernelSandboxConfig& cfg,
                                              const std::function<void()>& child_body,
                                              int timeout_ms,
                                              bool redirect_stdin_devnull = false) {
    SandboxedProbeResult res;

    // P2-H2: Parse & validate git worktree metadata in the trusted parent BEFORE fork()
    // so git commands work inside linked worktrees while keeping <common_dir>/config and hooks RO.
    KernelSandboxConfig effective_cfg = cfg;
    if (effective_cfg.enable_landlock && !effective_cfg.landlock.workspace_dir.empty()) {
        augment_landlock_policy_for_worktree(effective_cfg.landlock);
    }

    int ctrl_pipe[2] = {-1, -1};
    int out_pipe[2]  = {-1, -1};
    if (::pipe(ctrl_pipe) != 0) {
        res.error = std::string("pipe(ctrl) failed: ") + std::strerror(errno);
        return res;
    }
    if (::pipe(out_pipe) != 0) {
        ::close(ctrl_pipe[0]);
        ::close(ctrl_pipe[1]);
        res.error = std::string("pipe(out) failed: ") + std::strerror(errno);
        return res;
    }
    ::fcntl(ctrl_pipe[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(ctrl_pipe[1], F_SETFD, FD_CLOEXEC);
    ::fcntl(out_pipe[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(out_pipe[1], F_SETFD, FD_CLOEXEC);

    std::fflush(nullptr);
    pid_t pid = ::fork();
    if (pid < 0) {
        res.error = std::string("fork failed: ") + std::strerror(errno);
        ::close(ctrl_pipe[0]); ::close(ctrl_pipe[1]);
        ::close(out_pipe[0]);  ::close(out_pipe[1]);
        return res;
    }

    if (pid == 0) {
        // P2-H5: Detach controlling terminal completely (blocks TIOCSTI keystroke injection).
        // setsid() also makes the child a process group leader (PGID == PID).
        if (::setsid() < 0) {
            (void)::setpgid(0, 0);
        }
        ::close(ctrl_pipe[0]);
        ::close(out_pipe[0]);

        int ctrl_fd = ctrl_pipe[1];
        if (ctrl_fd <= STDERR_FILENO) {
            int moved = ::fcntl(ctrl_fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            if (moved >= 0) {
                ::close(ctrl_fd);
                ctrl_fd = moved;
            }
        }

        if (redirect_stdin_devnull) {
            int dn = ::open("/dev/null", O_RDONLY);
            if (dn >= 0) {
                if (dn != STDIN_FILENO) {
                    ::dup2(dn, STDIN_FILENO);
                    ::close(dn);
                }
            }
        }

        if (out_pipe[1] != STDOUT_FILENO) ::dup2(out_pipe[1], STDOUT_FILENO);
        if (out_pipe[1] != STDERR_FILENO) ::dup2(out_pipe[1], STDERR_FILENO);
        if (out_pipe[1] > STDERR_FILENO)  ::close(out_pipe[1]);

        // Codex H8: Strip ALL inherited parent FDs > 2 (keeping only ctrl_fd for handshake)
        // before applying Landlock/Seccomp!
        close_inherited_fds_except(ctrl_fd);

        auto write_ctrl = [](int fd, const std::string& msg) {
            size_t off = 0;
            while (off < msg.size()) {
                ssize_t n = ::write(fd, msg.data() + off, msg.size() - off);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (n == 0) break;
                off += static_cast<size_t>(n);
            }
        };

        std::string sb_err;
        std::string sb_warn;
        int ll_abi = -1;
        bool sec_ok = false;
        if (!apply_kernel_sandbox_in_current_process(effective_cfg, sb_err, &ll_abi, &sb_warn, &sec_ok)) {
            write_ctrl(ctrl_fd, "ERR:" + sb_err + "\n");
            ::close(ctrl_fd);
            _exit(126);
        }

        if (!sb_warn.empty()) {
            write_ctrl(ctrl_fd, "WARN:" + std::to_string(ll_abi) + ":" + (sec_ok ? "1" : "0") + ":" + sb_warn + "\n");
        } else {
            write_ctrl(ctrl_fd, "OK:" + std::to_string(ll_abi) + ":" + (sec_ok ? "1" : "0") + "\n");
        }
        ::close(ctrl_fd);

        // P2-H8: Strip secret environment variables unless explicitly passed in env_overrides.
        strip_secret_env_vars(effective_cfg.env_overrides);

        // P2-H8 + P2-H2: Since $HOME/.gitconfig and $HOME/.config/git are intentionally
        // excluded from Landlock RO rules (no credential leakage), point git's global
        // config/excludes/attributes at /dev/null unless explicitly overridden so `git`
        // (status/log/diff/init) works cleanly without hitting EACCES on $HOME/.config/git/*.
        if (effective_cfg.enable_landlock && effective_cfg.landlock.allow_default_system_ro) {
            ::setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
            int cfg_cnt = 0;
            if (const char* cur = std::getenv("GIT_CONFIG_COUNT"); cur && *cur) {
                char* endp = nullptr;
                long parsed = std::strtol(cur, &endp, 10);
                if (endp && *endp == '\0' && parsed > 0 && parsed < 1000) {
                    cfg_cnt = static_cast<int>(parsed);
                }
            }
            const std::string k0 = "GIT_CONFIG_KEY_" + std::to_string(cfg_cnt);
            const std::string v0 = "GIT_CONFIG_VALUE_" + std::to_string(cfg_cnt);
            const std::string k1 = "GIT_CONFIG_KEY_" + std::to_string(cfg_cnt + 1);
            const std::string v1 = "GIT_CONFIG_VALUE_" + std::to_string(cfg_cnt + 1);
            ::setenv(k0.c_str(), "core.excludesFile", 1);
            ::setenv(v0.c_str(), "/dev/null", 1);
            ::setenv(k1.c_str(), "core.attributesFile", 1);
            ::setenv(v1.c_str(), "/dev/null", 1);
            const std::string new_cnt = std::to_string(cfg_cnt + 2);
            ::setenv("GIT_CONFIG_COUNT", new_cnt.c_str(), 1);
        }

        for (const auto& kv : effective_cfg.env_overrides) {
            if (!kv.first.empty()) {
                ::setenv(kv.first.c_str(), kv.second.c_str(), 1);
            }
        }

        child_body();
        _exit(0);
    }

    // Parent: collect ctrl_pipe and out_pipe until EOF or timeout.
    ::close(ctrl_pipe[1]);
    ::close(out_pipe[1]);
    ::fcntl(ctrl_pipe[0], F_SETFL, ::fcntl(ctrl_pipe[0], F_GETFL, 0) | O_NONBLOCK);
    ::fcntl(out_pipe[0], F_SETFL, ::fcntl(out_pipe[0], F_GETFL, 0) | O_NONBLOCK);

    std::string ctrl_buf;
    int cfd = ctrl_pipe[0];
    int ofd = out_pipe[0];
    char buf[4096];

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 10000);
    bool timed_out = false;

    while (cfd >= 0 || ofd >= 0) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            timed_out = true;
            break;
        }
        const int rem_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());

        struct pollfd pfds[2];
        nfds_t nfds = 0;
        int c_idx = -1, o_idx = -1;
        if (cfd >= 0) {
            c_idx = static_cast<int>(nfds);
            pfds[nfds++] = {cfd, POLLIN, 0};
        }
        if (ofd >= 0) {
            o_idx = static_cast<int>(nfds);
            pfds[nfds++] = {ofd, POLLIN, 0};
        }

        int prc = ::poll(pfds, nfds, std::min(rem_ms, 500));
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (prc == 0) continue;

        if (c_idx >= 0 && (pfds[c_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = ::read(cfd, buf, sizeof(buf));
            if (n > 0) {
                ctrl_buf.append(buf, static_cast<size_t>(n));
            } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                ::close(cfd);
                cfd = -1;
            }
        }
        if (o_idx >= 0 && (pfds[o_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = ::read(ofd, buf, sizeof(buf));
            if (n > 0) {
                if (res.stdout_output.size() < 2 * 1024 * 1024) {
                    res.stdout_output.append(buf, static_cast<size_t>(n));
                }
            } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                ::close(ofd);
                ofd = -1;
            }
        }
    }

    if (cfd >= 0) ::close(cfd);
    if (ofd >= 0) ::close(ofd);

    int status = 0;
    bool reaped = false;
    if (!timed_out) {
        // P2-H4: Even after stdout/stderr hit EOF (e.g. `exec >/dev/null 2>&1; sleep infinity`),
        // NEVER block unboundedly in waitpid(0) — poll WNOHANG against the SAME deadline!
        for (;;) {
            pid_t wrc = ::waitpid(pid, &status, WNOHANG);
            if (wrc == pid) {
                reaped = true;
                break;
            }
            if (wrc < 0) {
                if (errno == EINTR) continue;
                reaped = true;
                break;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                timed_out = true;
                break;
            }
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
            const int64_t sleep_ms = std::min<int64_t>(10, std::max<int64_t>(1, rem.count()));
            struct timespec ts{};
            ts.tv_sec  = 0;
            ts.tv_nsec = static_cast<long>(sleep_ms * 1000000L);
            ::nanosleep(&ts, nullptr);
        }
    }

    if (timed_out) {
        (void)::kill(-pid, SIGKILL);
        ::kill(pid, SIGKILL);
        if (!reaped) {
            while (::waitpid(pid, &status, 0) < 0) {
                if (errno != EINTR) break;
            }
        }
    }

    if (timed_out) {
        res.timed_out = true;
        res.exit_code = 124;
        res.error     = "timed out";
    } else if (WIFEXITED(status)) {
        res.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        res.term_signal = WTERMSIG(status);
        res.exit_code   = 128 + res.term_signal;
    }

    // Parse sandbox control handshake:
    //   OK:<landlock_abi>:<seccomp_0_or_1>
    //   WARN:<landlock_abi>:<seccomp_0_or_1>:<warning_text>
    //   ERR:<error_text>
    while (!ctrl_buf.empty() && (ctrl_buf.back() == '\n' || ctrl_buf.back() == '\r')) {
        ctrl_buf.pop_back();
    }
    auto parse_abi_sec = [&](const std::string& body, std::string* extra_tail) {
        const size_t c1 = body.find(':');
        const std::string abi_s = (c1 == std::string::npos) ? body : body.substr(0, c1);
        try {
            res.landlock_abi = std::stoi(abi_s);
        } catch (...) {
            res.landlock_abi = -1;
        }
        if (c1 != std::string::npos) {
            const size_t c2 = body.find(':', c1 + 1);
            const std::string sec_s = (c2 == std::string::npos)
                                          ? body.substr(c1 + 1)
                                          : body.substr(c1 + 1, c2 - (c1 + 1));
            res.seccomp_applied = (sec_s == "1");
            if (extra_tail && c2 != std::string::npos) {
                *extra_tail = body.substr(c2 + 1);
            }
        }
    };
    if (ctrl_buf.rfind("OK:", 0) == 0) {
        res.sandbox_applied = true;
        parse_abi_sec(ctrl_buf.substr(3), nullptr);
    } else if (ctrl_buf.rfind("WARN:", 0) == 0) {
        res.fallback_used = true;
        parse_abi_sec(ctrl_buf.substr(5), &res.warning);
        res.sandbox_applied = (res.landlock_abi >= 1 || res.seccomp_applied);
    } else if (ctrl_buf.rfind("ERR:", 0) == 0) {
        res.sandbox_applied = false;
        res.error           = ctrl_buf.substr(4);
    } else if (res.error.empty()) {
        res.sandbox_applied = false;
        res.error           = "No sandbox handshake received from child";
    }
    return res;
}

} // namespace
#endif

SandboxedProbeResult run_sandboxed_probe(const KernelSandboxConfig& cfg,
                                         const std::function<int()>& child_fn,
                                         int timeout_ms) {
#if defined(__linux__)
    return run_sandboxed_child_impl(
        cfg,
        [&]() {
            int rc = child_fn ? child_fn() : 0;
            std::fflush(nullptr);
            _exit(rc & 0xFF);
        },
        timeout_ms);
#else
    (void)cfg; (void)child_fn; (void)timeout_ms;
    SandboxedProbeResult res;
    res.error = "run_sandboxed_probe is only supported on Linux";
    return res;
#endif
}

SandboxedProbeResult run_sandboxed_exec(const KernelSandboxConfig& cfg,
                                        const std::vector<std::string>& argv,
                                        const std::string& cwd,
                                        int timeout_ms) {
#if defined(__linux__)
    if (argv.empty()) {
        SandboxedProbeResult res;
        res.error = "empty argv";
        return res;
    }
    return run_sandboxed_child_impl(
        cfg,
        [&]() {
            if (!cwd.empty()) {
                if (::chdir(cwd.c_str()) != 0) _exit(127);
            }
            std::vector<char*> cargv;
            cargv.reserve(argv.size() + 1);
            for (const auto& a : argv) {
                cargv.push_back(const_cast<char*>(a.c_str()));
            }
            cargv.push_back(nullptr);
            ::execvp(cargv[0], cargv.data());
            _exit(127);
        },
        timeout_ms,
        /*redirect_stdin_devnull=*/true);
#else
    (void)cfg; (void)argv; (void)cwd; (void)timeout_ms;
    SandboxedProbeResult res;
    res.error = "run_sandboxed_exec is only supported on Linux";
    return res;
#endif
}

} // namespace wh
