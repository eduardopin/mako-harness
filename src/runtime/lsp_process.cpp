#include "harness/lsp_client.hpp"

#ifndef _WIN32
#include "lsp_internal.hpp"
#include "harness/hooks.hpp"
#include "harness/parallel_search.hpp"
#include "harness/sandbox_otel.hpp"
#include "harness/sha256.hpp"
#include "harness/types.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>
#include <set>
#include <sstream>
#include <string_view>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <sys/wait.h>
#include <unistd.h>

extern "C" char** environ;

namespace wh {

namespace {

namespace fs = std::filesystem;

using namespace lsp_detail;

bool set_cloexec(int fd) {
    int flags = ::fcntl(fd, F_GETFD);
    if (flags < 0) return false;
    return ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

void clear_cloexec(int fd) {
    int flags = ::fcntl(fd, F_GETFD);
    if (flags >= 0 && (flags & FD_CLOEXEC)) {
        (void)::fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC);
    }
}

void set_nonblock(int fd) {
    int flags = ::fcntl(fd, F_GETFL);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

bool create_cloexec_pipe(int fds[2]) {
#if defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        fds[0] = fds[1] = -1;
        return false;
    }
    return true;
#else
    if (::pipe(fds) != 0) {
        fds[0] = fds[1] = -1;
        return false;
    }
    if (!set_cloexec(fds[0]) || !set_cloexec(fds[1])) {
        ::close(fds[0]);
        ::close(fds[1]);
        fds[0] = fds[1] = -1;
        return false;
    }
    return true;
#endif
}

bool is_path_inside_or_equal(const fs::path& candidate, const fs::path& root) {
    if (candidate.empty() || root.empty()) return false;
    const fs::path c_norm = candidate.lexically_normal();
    const fs::path r_norm = root.lexically_normal();
    const fs::path rel = c_norm.lexically_relative(r_norm);
    if (rel.empty() || rel.is_absolute()) return false;
    const std::string s = rel.generic_string();
    return s == "." || (s != ".." && s.rfind("../", 0) != 0);
}

bool is_trusted_dir_chain(const fs::path& canon_dir, uid_t my_uid, bool allow_sticky_root_tmp = false) {
    if (canon_dir.empty() || !canon_dir.is_absolute()) return false;
    fs::path cur = canon_dir;
    while (true) {
        struct stat st {};
        if (::lstat(cur.c_str(), &st) != 0) return false;
        if (!S_ISDIR(st.st_mode)) return false;
        if (st.st_uid != 0 && st.st_uid != my_uid) return false;
        const bool is_sticky_root_tmp =
            allow_sticky_root_tmp && st.st_uid == 0 && (st.st_mode & S_ISVTX) != 0;
        if (!is_sticky_root_tmp && (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) return false;
        fs::path parent = cur.parent_path();
        if (parent == cur) break;
        cur = std::move(parent);
    }
    return true;
}

struct ResolvedLspBinary {
    std::string exec_path; // Validated canonical realpath
    std::string argv0;     // Original symlink/display path for multicall proxies (e.g. rustup)
};

ResolvedLspBinary check_trusted_binary_in_dir(const std::string& dir_str,
                                              const std::string& name,
                                              uid_t my_uid,
                                              const fs::path& canon_ws) {
    if (dir_str.empty() || dir_str.front() != '/') return {};
    {
        fs::path dp(dir_str);
        for (const auto& part : dp) {
            if (part == "..") return {};
        }
    }

    struct stat dir_st {};
    if (::stat(dir_str.c_str(), &dir_st) != 0 || !S_ISDIR(dir_st.st_mode)) return {};
    if ((dir_st.st_mode & (S_IWGRP | S_IWOTH)) != 0) return {};
    if (dir_st.st_uid != 0 && dir_st.st_uid != my_uid) return {};

    char real_dir_buf[PATH_MAX];
    if (::realpath(dir_str.c_str(), real_dir_buf) == nullptr) return {};
    const fs::path real_dir(real_dir_buf);
    if (!is_trusted_dir_chain(real_dir, my_uid, /*allow_sticky_root_tmp=*/false)) return {};
    if (!canon_ws.empty() && is_path_inside_or_equal(real_dir, canon_ws)) return {};

    const fs::path cand = real_dir / name;
    if (!canon_ws.empty() && is_path_inside_or_equal(cand, canon_ws)) return {};

    struct stat cand_st {};
    if (::stat(cand.c_str(), &cand_st) != 0 || !S_ISREG(cand_st.st_mode)) return {};
    if ((cand_st.st_mode & (S_IWGRP | S_IWOTH)) != 0) return {};
    if (cand_st.st_uid != 0 && cand_st.st_uid != my_uid) return {};
    if (::access(cand.c_str(), X_OK) != 0) return {};

    char real_bin_buf[PATH_MAX];
    if (::realpath(cand.c_str(), real_bin_buf) == nullptr) return {};
    const fs::path real_bin(real_bin_buf);
    if (!canon_ws.empty() && is_path_inside_or_equal(real_bin, canon_ws)) return {};

    struct stat real_st {};
    if (::lstat(real_bin.c_str(), &real_st) != 0 || !S_ISREG(real_st.st_mode)) return {};
    if ((real_st.st_mode & (S_IWGRP | S_IWOTH)) != 0) return {};
    if (real_st.st_uid != 0 && real_st.st_uid != my_uid) return {};
    if (!is_trusted_dir_chain(real_bin.parent_path(), my_uid, /*allow_sticky_root_tmp=*/false)) return {};

    return ResolvedLspBinary{real_bin.string(), cand.string()};
}

std::vector<std::string> trusted_lsp_search_dirs(uid_t my_uid, const fs::path& canon_ws) {
    std::vector<std::string> candidates = {
        "/usr/local/bin",
        "/usr/bin",
        "/bin",
        "/opt/homebrew/bin",
    };

    if (const char* home_env = std::getenv("HOME"); home_env && home_env[0] == '/') {
        const fs::path home(home_env);
        candidates.push_back((home / ".cargo" / "bin").string());
        candidates.push_back((home / ".local" / "bin").string());
        candidates.push_back((home / "go" / "bin").string());

        const fs::path nvm_nodes = home / ".nvm" / "versions" / "node";
        struct stat nvm_st {};
        if (::lstat(nvm_nodes.c_str(), &nvm_st) == 0 && S_ISDIR(nvm_st.st_mode) &&
            (nvm_st.st_mode & (S_IWGRP | S_IWOTH)) == 0 &&
            (nvm_st.st_uid == 0 || nvm_st.st_uid == my_uid)) {
            std::error_code ec;
            std::vector<fs::path> ver_dirs;
            for (const auto& entry : fs::directory_iterator(nvm_nodes, ec)) {
                if (ec) break;
                if (entry.is_directory(ec)) {
                    ver_dirs.push_back(entry.path());
                }
            }
            std::sort(ver_dirs.begin(), ver_dirs.end(), std::greater<fs::path>());
            for (const auto& vd : ver_dirs) {
                candidates.push_back((vd / "bin").string());
            }
        }
    }

    std::vector<std::string> valid;
    std::set<std::string> seen_canon;
    for (const auto& d : candidates) {
        struct stat st {};
        if (::stat(d.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0) continue;
        if (st.st_uid != 0 && st.st_uid != my_uid) continue;
        char real_buf[PATH_MAX];
        if (::realpath(d.c_str(), real_buf) == nullptr) continue;
        const fs::path real_d(real_buf);
        if (!is_trusted_dir_chain(real_d, my_uid, /*allow_sticky_root_tmp=*/false)) continue;
        if (!canon_ws.empty() && is_path_inside_or_equal(real_d, canon_ws)) continue;
        const std::string rs = real_d.string();
        if (seen_canon.insert(rs).second) {
            valid.push_back(rs);
        }
    }
    return valid;
}

ResolvedLspBinary resolve_trusted_lsp_binary_detail(const std::string& binary,
                                                    const std::string& workspace_dir,
                                                    bool allow_explicit_path) {
    if (binary.empty() || binary.find('\0') != std::string::npos) return {};

    const uid_t my_uid = ::geteuid();
    const fs::path canon_ws = workspace_dir.empty() ? fs::path{} : fs::path(canonicalize_dir(workspace_dir));

    // Explicit absolute path (only permitted when explicitly configured via register_server/tests)
    if (binary.find('/') != std::string::npos) {
        if (!allow_explicit_path) return {};
        if (binary.front() != '/') return {};
        fs::path bin_p(binary);
        for (const auto& part : bin_p) {
            if (part == "..") return {};
        }

        // Validate parent directory of original path/symlink
        char real_parent_buf[PATH_MAX];
        const fs::path parent_p = bin_p.parent_path();
        if (parent_p.empty() || ::realpath(parent_p.c_str(), real_parent_buf) == nullptr) return {};
        const fs::path real_parent(real_parent_buf);
        if (!is_trusted_dir_chain(real_parent, my_uid, /*allow_sticky_root_tmp=*/true)) return {};

        const fs::path orig_norm = real_parent / bin_p.filename();
        if (!canon_ws.empty() && is_path_inside_or_equal(orig_norm, canon_ws)) return {};

        struct stat st {};
        if (::stat(binary.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return {};
        if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0) return {};
        if (st.st_uid != 0 && st.st_uid != my_uid) return {};
        if (::access(binary.c_str(), X_OK) != 0) return {};

        char real_buf[PATH_MAX];
        if (::realpath(binary.c_str(), real_buf) == nullptr) return {};
        const fs::path real_bin(real_buf);
        if (!canon_ws.empty() && is_path_inside_or_equal(real_bin, canon_ws)) return {};

        struct stat real_st {};
        if (::lstat(real_bin.c_str(), &real_st) != 0 || !S_ISREG(real_st.st_mode)) return {};
        if ((real_st.st_mode & (S_IWGRP | S_IWOTH)) != 0) return {};
        if (real_st.st_uid != 0 && real_st.st_uid != my_uid) return {};
        if (!is_trusted_dir_chain(real_bin.parent_path(), my_uid, /*allow_sticky_root_tmp=*/true)) return {};

        return ResolvedLspBinary{real_bin.string(), orig_norm.string()};
    }

    // Standard LSP server discovery: NEVER scan arbitrary PATH!
    // Search ONLY the fixed trusted allowlist directories (system + user-owned non-group/world-writable).
    static constexpr const char* kSystemDirs[] = {
        "/usr/bin",
        "/bin",
        "/usr/local/bin",
        "/opt/homebrew/bin",
    };
    for (const char* dir : kSystemDirs) {
        auto res = check_trusted_binary_in_dir(dir, binary, my_uid, canon_ws);
        if (!res.exec_path.empty()) return res;
    }

    const char* home_env = std::getenv("HOME");
    if (!home_env || home_env[0] != '/') return {};

    const fs::path home(home_env);
    const std::vector<fs::path> user_dirs = {
        home / ".cargo" / "bin",
        home / ".local" / "bin",
        home / "go" / "bin",
    };
    for (const auto& dir : user_dirs) {
        auto res = check_trusted_binary_in_dir(dir.string(), binary, my_uid, canon_ws);
        if (!res.exec_path.empty()) return res;
    }

    const fs::path nvm_nodes = home / ".nvm" / "versions" / "node";
    struct stat nvm_st {};
    if (::lstat(nvm_nodes.c_str(), &nvm_st) == 0 && S_ISDIR(nvm_st.st_mode) &&
        (nvm_st.st_mode & (S_IWGRP | S_IWOTH)) == 0 &&
        (nvm_st.st_uid == 0 || nvm_st.st_uid == my_uid)) {
        std::error_code ec;
        std::vector<fs::path> ver_dirs;
        for (const auto& entry : fs::directory_iterator(nvm_nodes, ec)) {
            if (ec) break;
            if (entry.is_directory(ec)) {
                ver_dirs.push_back(entry.path());
            }
        }
        std::sort(ver_dirs.begin(), ver_dirs.end(), std::greater<fs::path>());
        for (const auto& vd : ver_dirs) {
            auto res = check_trusted_binary_in_dir((vd / "bin").string(), binary, my_uid, canon_ws);
            if (!res.exec_path.empty()) return res;
        }
    }

    return {};
}

bool is_shebang_script(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char hdr[2] = {0, 0};
    ssize_t n = ::read(fd, hdr, sizeof(hdr));
    ::close(fd);
    return n == 2 && hdr[0] == '#' && hdr[1] == '!';
}

void close_all_fds_from_3(long max_open_fd) {
#if defined(__linux__) && defined(SYS_close_range)
    if (::syscall(SYS_close_range, 3U, ~0U, 0U) == 0) {
        return;
    }
#endif
    const int limit = static_cast<int>(std::clamp<long>(max_open_fd, 256, 65536));
    for (int fd = 3; fd < limit; ++fd) {
        (void)::close(fd);
    }
}

bool is_secret_env_key(std::string_view key) {
    std::string up;
    up.reserve(key.size());
    for (char c : key) {
        up.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    return up.find("API_KEY") != std::string::npos ||
           up.find("TOKEN") != std::string::npos ||
           up.find("SECRET") != std::string::npos ||
           up.find("PASSWORD") != std::string::npos ||
           up.find("PASSWD") != std::string::npos ||
           up.find("CREDENTIAL") != std::string::npos ||
           up.find("PRIVATE_KEY") != std::string::npos;
}

std::vector<std::string> build_scrubbed_lsp_env(const std::string& canon_workspace,
                                                const std::string& private_cache_dir) {
    // Allowlist of standard non-linker, non-secret environment variables needed by real LSP servers
    // (clangd, pyright, pylsp, typescript-language-server, rust-analyzer, gopls).
    // Strictly omits LD_PRELOAD, LD_LIBRARY_PATH, DYLD_*, BASH_ENV, ENV, IFS, CDPATH,
    // and ALL secret variables (*_API_KEY, *_TOKEN, *_SECRET, *_PASSWORD, etc.).
    static constexpr const char* kSafeKeys[] = {
        "USER",
        "LOGNAME",
        "LANG",
        "LC_ALL",
        "LC_CTYPE",
        "TERM",
        "CARGO_HOME",
        "RUSTUP_HOME",
        "GOPATH",
        "GOMODCACHE",
        "GOROOT",
        "VIRTUAL_ENV",
        "CONDA_PREFIX",
        "NODE_PATH",
        "NVM_DIR",
        "SSL_CERT_FILE",
        "SSL_CERT_DIR",
    };

    std::map<std::string, std::string> env_map;
    for (const char* k : kSafeKeys) {
        if (is_secret_env_key(k)) continue;
        if (const char* val = std::getenv(k); val != nullptr) {
            env_map[k] = val;
        }
    }

    // Preserve CARGO_HOME / RUSTUP_HOME pointing at real $HOME toolchains (strictly RO in Landlock)
    // before redirecting HOME to private_cache_dir.
    const char* real_home = std::getenv("HOME");
    if (real_home && real_home[0] == '/') {
        const fs::path h(real_home);
        if (env_map.find("CARGO_HOME") == env_map.end()) {
            const fs::path p = h / ".cargo";
            if (::access(p.c_str(), R_OK) == 0) env_map["CARGO_HOME"] = p.string();
        }
        if (env_map.find("RUSTUP_HOME") == env_map.end()) {
            const fs::path p = h / ".rustup";
            if (::access(p.c_str(), R_OK) == 0) env_map["RUSTUP_HOME"] = p.string();
        }
    }

    // Point mutable temp/cache/home variables at the sandboxed private 0700 cache directory.
    if (!private_cache_dir.empty()) {
        env_map["HOME"]           = private_cache_dir;
        env_map["TMPDIR"]         = private_cache_dir;
        env_map["TEMP"]           = private_cache_dir;
        env_map["TMP"]            = private_cache_dir;
        env_map["XDG_CACHE_HOME"] = private_cache_dir;
        env_map["XDG_CONFIG_HOME"] = private_cache_dir;
        env_map["XDG_DATA_HOME"]  = private_cache_dir;
        env_map["GOCACHE"]        = private_cache_dir;
    } else if (real_home && real_home[0] == '/') {
        env_map["HOME"] = real_home;
    }

    // Sanitize PATH strictly to trusted, non-workspace, absolute allowlist directories
    // so shebangs (#!/usr/bin/env node / python3) can NEVER resolve repo-controlled binaries.
    const fs::path canon_ws = canon_workspace.empty() ? fs::path{} : fs::path(canon_workspace);
    const auto safe_dirs = trusted_lsp_search_dirs(::geteuid(), canon_ws);
    if (!safe_dirs.empty()) {
        std::string safe_path;
        for (size_t i = 0; i < safe_dirs.size(); ++i) {
            if (i > 0) safe_path.push_back(':');
            safe_path += safe_dirs[i];
        }
        env_map["PATH"] = std::move(safe_path);
    } else {
        env_map["PATH"] = "/usr/local/bin:/usr/bin:/bin";
    }

    std::vector<std::string> out;
    out.reserve(env_map.size());
    for (const auto& [k, v] : env_map) {
        out.push_back(k + "=" + v);
    }
    return out;
}

} // namespace

// ============================================================================
// Trusted LSP binary resolution (anti-PATH-hijacking)
// ============================================================================

std::string resolve_trusted_lsp_binary(const std::string& binary,
                                       const std::string& workspace_dir,
                                       bool allow_explicit_path) {
    return resolve_trusted_lsp_binary_detail(binary, workspace_dir, allow_explicit_path).exec_path;
}

void LspClient::cleanup_private_cache_dir_unlocked() {
    if (!private_cache_dir_.empty()) {
        std::error_code ec;
        fs::remove_all(private_cache_dir_, ec);
        private_cache_dir_.clear();
    }
}

bool LspClient::spawn_unlocked(const std::string& workspace_dir, std::string* err_out) {
    stop_unlocked(/*polite_shutdown=*/false);
    if (err_out) err_out->clear();

    if (config_.binary.empty()) {
        if (err_out) *err_out = "empty LSP server binary";
        return false;
    }

    workspace_dir_ = workspace_dir.empty() ? "." : workspace_dir;
    const std::string new_canon_ws = canonicalize_dir(workspace_dir_);
    {
        std::lock_guard<std::mutex> wlk(ws_mu_);
        canon_workspace_ = new_canon_ws;
    }

    const auto resolved = resolve_trusted_lsp_binary_detail(
        config_.binary, canon_workspace_, allow_explicit_path_);
    if (resolved.exec_path.empty()) {
        if (err_out) *err_out = "LSP server binary not found or untrusted: " + config_.binary;
        return false;
    }
    resolved_binary_ = resolved.exec_path;
    resolved_argv0_  = resolved.argv0.empty() ? resolved.exec_path : resolved.argv0;

    // P2-C2: Create a private 0700 temp/cache directory cleaned up on stop() / ~LspClient().
    {
        static std::atomic<uint64_t> s_lsp_tmp_seq{0};
        std::error_code tmp_ec;
        fs::path tmp_base = fs::temp_directory_path(tmp_ec);
        if (!tmp_ec && !tmp_base.empty()) {
            fs::path tmp_canon = fs::weakly_canonical(tmp_base, tmp_ec);
            if (!tmp_ec && !tmp_canon.empty()) tmp_base = tmp_canon;
            const auto pid = static_cast<unsigned long>(::getpid());
            for (int attempt = 0; attempt < 32; ++attempt) {
                const uint64_t seq = s_lsp_tmp_seq.fetch_add(1, std::memory_order_relaxed) + 1;
                std::string cand = (tmp_base / ("mako_lsp_" + std::to_string(pid) + "_" +
                                                std::to_string(seq))).string();
                if (::mkdir(cand.c_str(), 0700) == 0) {
                    private_cache_dir_ = std::move(cand);
                    break;
                }
                if (errno != EEXIST) break;
            }
        }
    }

    int p_in[2]  = {-1, -1};
    int p_out[2] = {-1, -1};
    if (!create_cloexec_pipe(p_in)) {
        cleanup_private_cache_dir_unlocked();
        if (err_out) *err_out = std::string("pipe failed: ") + std::strerror(errno);
        return false;
    }
    if (!create_cloexec_pipe(p_out)) {
        ::close(p_in[0]);
        ::close(p_in[1]);
        cleanup_private_cache_dir_unlocked();
        if (err_out) *err_out = std::string("pipe failed: ") + std::strerror(errno);
        return false;
    }

    // P2-H6: Execute validated canonical binary while preserving original symlink/name in argv[0]
    // so multicall proxies like rustup dispatch rust-analyzer instead of printing rustup --help.
    // For shebang scripts (#!), Linux binfmt_script uses execv's path arg as script argv[0],
    // so pass the already-validated original symlink path for scripts and canonical realpath for ELFs.
    const std::string exec_path_copy =
        is_shebang_script(resolved_binary_) ? resolved_argv0_ : resolved_binary_;

    // Prepare argv, scrubbed envp, sandbox config, and cwd BEFORE fork() for strict async-signal safety.
    std::vector<std::string> arg_storage;
    arg_storage.reserve(config_.args.size() + 1);
    arg_storage.push_back(resolved_argv0_);
    for (const auto& a : config_.args) arg_storage.push_back(a);

    std::vector<char*> cargv;
    cargv.reserve(arg_storage.size() + 1);
    for (auto& s : arg_storage) cargv.push_back(s.data());
    cargv.push_back(nullptr);

    std::vector<std::string> env_storage =
        build_scrubbed_lsp_env(canon_workspace_, private_cache_dir_);
    std::vector<char*> envp;
    envp.reserve(env_storage.size() + 1);
    for (auto& e : env_storage) envp.push_back(e.data());
    envp.push_back(nullptr);

    // P2-C2: Build KernelSandboxConfig BEFORE fork() — Landlock (workspace strictly READ-ONLY,
    // private_cache_dir RW, system roots RO) + Seccomp-BPF!
    KernelSandboxConfig kcfg;
    kcfg.enable_landlock                   = true;
    kcfg.enable_seccomp                    = true;
    kcfg.allow_unsupported_kernel_fallback = true;
    kcfg.landlock.workspace_dir            = ""; // Empty: NEVER grant RW access to workspace!
    kcfg.landlock.allow_default_system_ro  = true;
    if (!canon_workspace_.empty()) {
        kcfg.landlock.ro_paths.push_back(canon_workspace_);
    }
    if (!private_cache_dir_.empty()) {
        kcfg.landlock.rw_paths.push_back(private_cache_dir_);
    }
    if (const char* home_env = std::getenv("HOME"); home_env && home_env[0] == '/') {
        const std::string go_dir = (fs::path(home_env) / "go").string();
        if (::access(go_dir.c_str(), R_OK) == 0) {
            kcfg.landlock.ro_paths.push_back(go_dir);
        }
    }
    // Grant strictly RO+EXEC on the resolved binary (needed when allow_explicit_path_ targets /tmp/...)
    if (!resolved_binary_.empty() && ::access(resolved_binary_.c_str(), R_OK) == 0) {
        kcfg.landlock.ro_paths.push_back(resolved_binary_);
    }
    // When custom/test servers pass an explicit script path argument (e.g. python3 /tmp/.../mock.py),
    // grant strictly READ-ONLY access to that regular file so Landlock permits reading the script
    // while keeping the rest of /tmp and workspace strictly non-writable.
    if (allow_explicit_path_) {
        for (const auto& a : config_.args) {
            if (a.empty() || a.front() != '/') continue;
            struct stat ast {};
            if (::stat(a.c_str(), &ast) == 0 && S_ISREG(ast.st_mode)) {
                char abuf[PATH_MAX];
                if (::realpath(a.c_str(), abuf) != nullptr) {
                    kcfg.landlock.ro_paths.push_back(std::string(abuf));
                }
            }
        }
    }

    const std::string cwd_copy = canon_workspace_;
    const long max_open_fd = ::sysconf(_SC_OPEN_MAX);

    pid_t pid = ::fork();
    if (pid < 0) {
        if (err_out) *err_out = std::string("fork failed: ") + std::strerror(errno);
        ::close(p_in[0]);
        ::close(p_in[1]);
        ::close(p_out[0]);
        ::close(p_out[1]);
        cleanup_private_cache_dir_unlocked();
        return false;
    }

    if (pid == 0) {
        // P2-C2: Start a new session & process group so stop() cleanly reaps the entire tree.
        if (::setsid() < 0) {
            (void)::setpgid(0, 0);
        }

        if (!cwd_copy.empty()) {
            if (::chdir(cwd_copy.c_str()) != 0) {
                // Keep inherited cwd if workspace directory cannot be entered.
            }
        }

        if (::dup2(p_in[0], STDIN_FILENO) < 0) ::_exit(127);
        if (::dup2(p_out[1], STDOUT_FILENO) < 0) ::_exit(127);
        clear_cloexec(STDIN_FILENO);
        clear_cloexec(STDOUT_FILENO);

        int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            (void)::dup2(devnull, STDERR_FILENO);
            clear_cloexec(STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }

        // P2-C2 / Codex FD-close: close ALL inherited FDs >= 3 (including pipe ends & stray FDs).
        close_all_fds_from_3(max_open_fd);

        // P2-C2: Apply Landlock (workspace strictly RO, private_cache_dir RW) + Seccomp-BPF
        // BEFORE replacing environ so LandlockSandbox sees original $HOME for RO toolchains.
        {
            std::string sb_err;
            if (!wh::apply_kernel_sandbox_in_current_process(kcfg, sb_err)) {
                ::_exit(126);
            }
        }

        environ = envp.data();
        ::execv(exec_path_copy.c_str(), cargv.data());
        ::_exit(127);
    }

    (void)::setpgid(pid, pid);
    ::close(p_in[0]);
    ::close(p_out[1]);
    set_nonblock(p_in[1]);
    set_nonblock(p_out[0]);

    stop_requested_.store(false, std::memory_order_release);
    child_pid_.store(pid, std::memory_order_release);
    to_child_           = p_in[1];
    from_child_         = p_out[0];
    next_id_            = 1;
    initialized_        = false;
    supports_pull_diag_ = false;
    read_buf_.clear();
    write_buf_.clear();
    write_offset_ = 0;
    open_docs_.clear();
    diagnostics_by_path_.clear();
    return true;
}

void LspClient::stop_unlocked(bool polite_shutdown) {
    // 0. Polite LSP shutdown + exit attempt (short bounded timeout so wedged servers never stall stop()).
    if (polite_shutdown && initialized_ && to_child_ >= 0 && from_child_ >= 0 &&
        child_pid_.load(std::memory_order_acquire) > 0) {
        const bool saved_stop = stop_requested_.exchange(false, std::memory_order_acq_rel);
        Json dummy_res;
        std::string dummy_err;
        (void)rpc_call_unlocked("shutdown", Json(nullptr), dummy_res, dummy_err,
                                /*timeout_ms=*/120, /*teardown_on_timeout=*/false);
        if (to_child_ >= 0 && from_child_ >= 0) {
            (void)send_notification_unlocked("exit", Json(nullptr),
                                             detail::hook_steady_ms() + 30, dummy_err);
        }
        stop_requested_.store(saved_stop, std::memory_order_release);
    }

    // 1. Close pipes so well-behaved servers exit on EOF.
    if (to_child_ >= 0) {
        ::close(to_child_);
        to_child_ = -1;
    }
    if (from_child_ >= 0) {
        ::close(from_child_);
        from_child_ = -1;
    }

    // 2. Reap direct child AND terminate entire process group (-p) -> ZERO zombies/orphans!
    const pid_t p = child_pid_.load(std::memory_order_acquire);
    if (p > 0) {
        int status = 0;
        bool reaped = false;
        auto check_reaped = [&]() -> bool {
            if (reaped) return true;
            pid_t r = ::waitpid(p, &status, WNOHANG);
            if (r == p || (r < 0 && errno == ECHILD)) {
                reaped = true;
            }
            return reaped;
        };
        auto pgrp_alive = [&]() -> bool {
            if (::kill(-p, 0) == 0) return true;
            return errno == EPERM;
        };

        // Brief EOF grace (up to 30ms)
        for (int i = 0; i < 6; ++i) {
            if (check_reaped() && !pgrp_alive()) break;
            ::usleep(5000);
        }

        // SIGTERM to entire process group
        if (!check_reaped() || pgrp_alive()) {
            (void)::kill(-p, SIGTERM);
            if (!reaped) (void)::kill(p, SIGTERM);
            for (int i = 0; i < 12; ++i) { // up to 120ms
                if (check_reaped() && !pgrp_alive()) break;
                ::usleep(10000);
            }
        }

        // SIGKILL to entire process group if anything survived
        if (!check_reaped() || pgrp_alive()) {
            (void)::kill(-p, SIGKILL);
            if (!reaped) (void)::kill(p, SIGKILL);
            if (!reaped) {
                while (::waitpid(p, &status, 0) < 0 && errno == EINTR) {}
                reaped = true;
            }
            for (int i = 0; i < 20 && pgrp_alive(); ++i) {
                ::usleep(5000);
            }
        }

        child_pid_.store(-1, std::memory_order_release);
    }

    initialized_        = false;
    supports_pull_diag_ = false;
    read_buf_.clear();
    write_buf_.clear();
    write_offset_ = 0;
    open_docs_.clear();
    diagnostics_by_path_.clear();
    {
        std::lock_guard<std::mutex> wlk(ws_mu_);
        canon_workspace_.clear();
    }
    cleanup_private_cache_dir_unlocked();
}

void LspClient::stop() {
    stop_requested_.store(true, std::memory_order_release);

    bool contested = false;
    std::unique_lock<std::mutex> lk(rpc_mu_, std::try_to_lock);
    if (!lk.owns_lock()) {
        contested = true;
        // Another thread holds rpc_mu_ inside an active RPC. Signal -pgid immediately
        // so any wedged child unblocks and the RPC unwinds without deadlock.
        const pid_t p = child_pid_.load(std::memory_order_acquire);
        if (p > 0) {
            (void)::kill(-p, SIGTERM);
            (void)::kill(p, SIGTERM);
        }
        for (int i = 0; i < 20 && !lk.owns_lock(); ++i) {
            ::usleep(5000);
            if (lk.try_lock()) break;
        }
        if (!lk.owns_lock()) {
            const pid_t p2 = child_pid_.load(std::memory_order_acquire);
            if (p2 > 0) {
                (void)::kill(-p2, SIGKILL);
                (void)::kill(p2, SIGKILL);
            }
            lk.lock();
        }
    }
    stop_unlocked(/*polite_shutdown=*/!contested);
}

} // namespace wh
#endif // !_WIN32
