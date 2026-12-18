#include "harness/lsp_client.hpp"

#ifdef _WIN32
namespace wh {

std::string resolve_trusted_lsp_binary(const std::string& /*binary*/,
                                       const std::string& /*workspace_dir*/,
                                       bool /*allow_explicit_path*/) {
    return {};
}

LspClient::LspClient(LspServerConfig config, bool allow_explicit_path)
    : config_(std::move(config)), allow_explicit_path_(allow_explicit_path) {}

bool LspClient::is_running() const { return false; }
bool LspClient::is_initialized() const { return false; }
pid_t LspClient::child_pid() const { return -1; }

bool LspClient::start_and_initialize(const std::string& /*workspace_dir*/, int /*timeout_ms*/, std::string* err) {
    if (err) *err = "LSP stdio client is not enabled on Windows";
    return false;
}
bool LspClient::sync_file(const std::string& /*rel_path*/, std::string* err) {
    if (err) *err = "LSP stdio client is not enabled on Windows";
    return false;
}
bool LspClient::get_diagnostics(const std::string& /*rel_path*/, std::vector<LspDiagnostic>& /*out*/,
                                int /*timeout_ms*/, std::string* err) {
    if (err) *err = "LSP stdio client is not enabled on Windows";
    return false;
}
bool LspClient::goto_definition(const std::string& /*rel_path*/, int /*line_1based*/, int /*col_1based*/,
                                std::vector<LspLocation>& /*out*/, int /*timeout_ms*/, std::string* err) {
    if (err) *err = "LSP stdio client is not enabled on Windows";
    return false;
}
bool LspClient::document_symbols(const std::string& /*rel_path*/, std::vector<LspSymbol>& /*out*/,
                                 int /*timeout_ms*/, std::string* err) {
    if (err) *err = "LSP stdio client is not enabled on Windows";
    return false;
}
bool LspClient::workspace_symbols(const std::string& /*query*/, std::vector<LspSymbol>& /*out*/,
                                  int /*timeout_ms*/, std::string* err) {
    if (err) *err = "LSP stdio client is not enabled on Windows";
    return false;
}
void LspClient::stop() {}

LspManager::LspManager(std::string workspace_dir) : workspace_dir_(std::move(workspace_dir)) {}
void LspManager::register_server(LspServerConfig /*config*/) {}
void LspManager::set_workspace_dir(const std::string& ws) {
    std::lock_guard<std::mutex> lk(mu_);
    workspace_dir_ = ws;
}
std::string LspManager::workspace_dir() const {
    std::lock_guard<std::mutex> lk(mu_);
    return workspace_dir_;
}
bool LspManager::is_workspace_approved() const {
    std::lock_guard<std::mutex> lk(mu_);
    return workspace_approved_;
}
void LspManager::set_workspace_approved(bool approved) {
    std::lock_guard<std::mutex> lk(mu_);
    workspace_approved_ = approved;
}
bool LspManager::is_server_running_for_path(const std::string& /*rel_path*/, const std::string& /*hint*/) const {
    return false;
}
std::vector<LspServerStatus> LspManager::status() const { return {}; }
size_t LspManager::running_count() const { return 0; }
pid_t LspManager::server_pid(const std::string& /*language_id*/) const { return -1; }
std::string LspManager::language_for_path(const std::string& /*rel_path*/) const { return {}; }
bool LspManager::get_diagnostics(const std::string& /*rel_path*/, std::vector<LspDiagnostic>& /*out*/,
                                 int /*timeout_ms*/, std::string* err) {
    if (err) *err = "LSP is not enabled on Windows";
    return false;
}
bool LspManager::goto_definition(const std::string& /*rel_path*/, int /*line_1based*/, int /*col_1based*/,
                                 std::vector<LspLocation>& /*out*/, int /*timeout_ms*/, std::string* err) {
    if (err) *err = "LSP is not enabled on Windows";
    return false;
}
bool LspManager::document_symbols(const std::string& /*rel_path*/, std::vector<LspSymbol>& /*out*/,
                                  int /*timeout_ms*/, std::string* err) {
    if (err) *err = "LSP is not enabled on Windows";
    return false;
}
bool LspManager::workspace_symbols(const std::string& /*query*/, std::vector<LspSymbol>& /*out*/,
                                   const std::string& /*language_hint*/, int /*timeout_ms*/, std::string* err) {
    if (err) *err = "LSP is not enabled on Windows";
    return false;
}
void LspManager::stop_all() {}

} // namespace wh
#else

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

constexpr size_t kMaxLspFrameBytes    = 4ULL * 1024ULL * 1024ULL; // 4 MiB hard cap against OOM
constexpr size_t kMaxLspHeaderBytes   = 16384u;
constexpr size_t kMaxLspSyncFileBytes = 4ULL * 1024ULL * 1024ULL; // 4 MiB file sync cap
constexpr int    kMaxSymbolDepth      = 32;

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

std::string trim_ascii(std::string_view sv) {
    size_t a = 0;
    while (a < sv.size() && std::isspace(static_cast<unsigned char>(sv[a]))) ++a;
    size_t b = sv.size();
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1]))) --b;
    return std::string(sv.substr(a, b - a));
}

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

std::string canonicalize_dir(const std::string& dir) {
    std::string raw = dir.empty() ? "." : dir;
    std::error_code ec;
    fs::path abs_p = fs::absolute(fs::path(raw), ec);
    if (ec) return raw;
    fs::path canon = fs::weakly_canonical(abs_p, ec);
    if (ec) canon = abs_p;
    return canon.lexically_normal().generic_string();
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

std::string path_to_file_uri(const std::string& abs_path) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out = "file://";
    out.reserve(abs_path.size() + 16);
    for (unsigned char c : abs_path) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '/' || c == '-' || c == '_' || c == '.' || c == '~' || c == ':') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0Fu]);
            out.push_back(kHex[c & 0x0Fu]);
        }
    }
    return out;
}

int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string file_uri_to_path(const std::string& uri) {
    std::string raw = uri;
    if (raw.rfind("file://localhost/", 0) == 0) {
        raw = raw.substr(16); // keep leading '/'
    } else if (raw.rfind("file://", 0) == 0) {
        raw = raw.substr(7);
    }
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2 < raw.size()) {
            int hi = hex_nibble(raw[i + 1]);
            int lo = hex_nibble(raw[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(raw[i]);
    }
    return out;
}

bool read_regular_file_bounded(const fs::path& full_path,
                               std::string& out,
                               std::string& err_out) {
    out.clear();
    // P2-H10: O_NONBLOCK prevents blocking on FIFOs/devices; O_NOFOLLOW prevents TOCTOU symlink swaps.
    int fd = ::open(full_path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        err_out = "cannot open file '" + full_path.string() + "': " + std::strerror(errno);
        return false;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        err_out = "not a regular file: " + full_path.string();
        return false;
    }
    if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > kMaxLspSyncFileBytes) {
        ::close(fd);
        err_out = "file exceeds 4 MiB LSP sync limit: " + full_path.string();
        return false;
    }

    char buf[8192];
    size_t total = 0;
    for (;;) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            err_out = "read failed: " + std::string(std::strerror(errno));
            ::close(fd);
            return false;
        }
        if (n == 0) break;
        if (total + static_cast<size_t>(n) > kMaxLspSyncFileBytes) {
            ::close(fd);
            err_out = "file exceeds 4 MiB LSP sync limit: " + full_path.string();
            return false;
        }
        out.append(buf, static_cast<size_t>(n));
        total += static_cast<size_t>(n);
    }
    ::close(fd);
    return true;
}

std::string lsp_symbol_kind_name(int kind) {
    switch (kind) {
        case 1:  return "File";
        case 2:  return "Module";
        case 3:  return "Namespace";
        case 4:  return "Package";
        case 5:  return "Class";
        case 6:  return "Method";
        case 7:  return "Property";
        case 8:  return "Field";
        case 9:  return "Constructor";
        case 10: return "Enum";
        case 11: return "Interface";
        case 12: return "Function";
        case 13: return "Variable";
        case 14: return "Constant";
        case 15: return "String";
        case 16: return "Number";
        case 17: return "Boolean";
        case 18: return "Array";
        case 19: return "Object";
        case 20: return "Key";
        case 21: return "Null";
        case 22: return "EnumMember";
        case 23: return "Struct";
        case 24: return "Event";
        case 25: return "Operator";
        case 26: return "TypeParameter";
        default: return "Symbol";
    }
}

void parse_range_start_1based(const Json& range, int& line_out, int& col_out) {
    line_out = 1;
    col_out  = 1;
    if (!range.is_object() || !range.has("start") || !range.get("start").is_object()) return;
    const Json& st = range.get("start");
    line_out = static_cast<int>(st.get("line").as_int(0)) + 1;
    col_out  = static_cast<int>(st.get("character").as_int(0)) + 1;
    if (line_out < 1) line_out = 1;
    if (col_out < 1)  col_out  = 1;
}

void parse_diagnostics_array(const Json& arr,
                             const std::string& rel_path,
                             std::vector<LspDiagnostic>& out) {
    out.clear();
    if (!arr.is_array()) return;
    for (const auto& item : arr.as_arr()) {
        if (!item.is_object()) continue;
        LspDiagnostic d;
        d.rel_path = rel_path;
        parse_range_start_1based(item.get("range"), d.line, d.col);
        d.severity = static_cast<int>(item.get("severity").as_int(1));
        if (d.severity < 1 || d.severity > 4) d.severity = 1;
        d.source  = item.get("source").as_str();
        d.message = item.get("message").as_str();
        out.push_back(std::move(d));
    }
}

void parse_doc_symbol_recursive(const Json& node,
                                const std::string& fallback_rel_path,
                                const std::function<std::string(const std::string&)>& uri_to_rel,
                                int depth,
                                std::vector<LspSymbol>& out) {
    if (!node.is_object() || depth > kMaxSymbolDepth) return;
    const std::string name = node.get("name").as_str();
    if (!name.empty()) {
        LspSymbol sym;
        sym.name = name;
        sym.kind = lsp_symbol_kind_name(static_cast<int>(node.get("kind").as_int(0)));
        if (node.has("location") && node.get("location").is_object()) {
            const Json& loc = node.get("location");
            const std::string uri = loc.get("uri").as_str();
            sym.rel_path = uri.empty() ? fallback_rel_path : uri_to_rel(uri);
            parse_range_start_1based(loc.get("range"), sym.line, sym.col);
        } else {
            sym.rel_path = fallback_rel_path;
            if (node.has("selectionRange") && node.get("selectionRange").is_object()) {
                parse_range_start_1based(node.get("selectionRange"), sym.line, sym.col);
            } else {
                parse_range_start_1based(node.get("range"), sym.line, sym.col);
            }
        }
        out.push_back(std::move(sym));
    }
    if (node.has("children") && node.get("children").is_array()) {
        for (const auto& child : node.get("children").as_arr()) {
            parse_doc_symbol_recursive(child, fallback_rel_path, uri_to_rel, depth + 1, out);
        }
    }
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

// ============================================================================
// LspClient
// ============================================================================

LspClient::LspClient(LspServerConfig config, bool allow_explicit_path)
    : config_(std::move(config)),
      allow_explicit_path_(allow_explicit_path) {}

bool LspClient::is_running() const {
    if (stop_requested_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lk(rpc_mu_);
    return child_pid_.load(std::memory_order_acquire) > 0 && to_child_ >= 0 && from_child_ >= 0;
}

bool LspClient::is_initialized() const {
    if (stop_requested_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lk(rpc_mu_);
    return initialized_ && child_pid_.load(std::memory_order_acquire) > 0;
}

pid_t LspClient::child_pid() const {
    return child_pid_.load(std::memory_order_acquire);
}

std::string LspClient::frame_message(const std::string& json_body) {
    return "Content-Length: " + std::to_string(json_body.size()) + "\r\n\r\n" + json_body;
}

void LspClient::queue_message_unlocked(const std::string& json_body) {
    if (write_offset_ >= write_buf_.size()) {
        write_buf_.clear();
        write_offset_ = 0;
    } else if (write_offset_ > 65536u) {
        write_buf_.erase(0, write_offset_);
        write_offset_ = 0;
    }
    write_buf_ += frame_message(json_body);
}

void LspClient::queue_server_reply_unlocked(const Json& req_id) {
    Json reply = Json::object();
    reply["jsonrpc"] = "2.0";
    reply["id"]      = req_id;
    reply["result"]  = Json(nullptr);
    queue_message_unlocked(reply.dump());
}

std::string LspClient::uri_to_canon_path_unlocked(const std::string& uri) const {
    const std::string decoded = file_uri_to_path(uri);
    if (decoded.empty()) return {};
    std::error_code ec;
    fs::path p(decoded);
    fs::path canon = fs::weakly_canonical(p, ec);
    if (ec) canon = p;
    return canon.lexically_normal().generic_string();
}

std::string LspClient::uri_to_rel_path_unlocked(const std::string& uri) const {
    const std::string canon = uri_to_canon_path_unlocked(uri);
    if (canon.empty()) return uri;
    if (canon_workspace_.empty()) return canon;
    std::error_code ec;
    fs::path rel = fs::path(canon).lexically_relative(fs::path(canon_workspace_));
    if (!rel.empty() && !rel.is_absolute()) {
        const std::string rel_s = rel.generic_string();
        if (rel_s != ".." && rel_s.rfind("../", 0) != 0) {
            return rel_s;
        }
    }
    return canon;
}

bool LspClient::extract_next_frame_unlocked(std::string& frame_out,
                                            bool& fatal_err,
                                            std::string& err_out) {
    static constexpr std::string_view kClPrefix = "content-length:";
    fatal_err = false;
    frame_out.clear();

    while (!read_buf_.empty()) {
        // Trim leading CR/LF blank lines if any
        size_t lead = 0;
        while (lead < read_buf_.size() && (read_buf_[lead] == '\r' || read_buf_[lead] == '\n')) {
            ++lead;
        }
        if (lead > 0) read_buf_.erase(0, lead);
        if (read_buf_.empty()) return false;

        size_t hdr_end = read_buf_.find("\r\n\r\n");
        size_t sep_len = 4;
        size_t lf_end  = read_buf_.find("\n\n");
        if (lf_end != std::string::npos && (hdr_end == std::string::npos || lf_end < hdr_end)) {
            hdr_end = lf_end;
            sep_len = 2;
        }
        if (hdr_end == std::string::npos) {
            if (read_buf_.size() > kMaxLspHeaderBytes) {
                fatal_err = true;
                err_out   = "LSP header block exceeded maximum size";
                read_buf_.clear();
            }
            return false;
        }

        const std::string hdr_block = read_buf_.substr(0, hdr_end);
        std::istringstream hss(hdr_block);
        std::string hline;
        std::string len_str;
        while (std::getline(hss, hline)) {
            if (!hline.empty() && hline.back() == '\r') hline.pop_back();
            if (hline.size() >= kClPrefix.size() &&
                to_lower_ascii(std::string_view(hline).substr(0, kClPrefix.size())) == kClPrefix) {
                len_str = trim_ascii(std::string_view(hline).substr(kClPrefix.size()));
                break;
            }
        }

        if (len_str.empty()) {
            fatal_err = true;
            err_out   = "LSP frame missing Content-Length header";
            read_buf_.clear();
            return false;
        }

        size_t content_len = 0;
        for (char c : len_str) {
            if (!std::isdigit(static_cast<unsigned char>(c))) {
                fatal_err = true;
                err_out   = "LSP frame has non-numeric Content-Length";
                read_buf_.clear();
                return false;
            }
            if (content_len > kMaxLspFrameBytes) {
                fatal_err = true;
                err_out   = "LSP frame Content-Length exceeded 4 MiB cap";
                read_buf_.clear();
                return false;
            }
            content_len = content_len * 10 + static_cast<size_t>(c - '0');
        }
        if (content_len > kMaxLspFrameBytes) {
            fatal_err = true;
            err_out   = "LSP frame Content-Length exceeded 4 MiB cap";
            read_buf_.clear();
            return false;
        }

        const size_t total_needed = hdr_end + sep_len + content_len;
        if (read_buf_.size() < total_needed) {
            return false; // Wait for remaining body bytes
        }

        frame_out = read_buf_.substr(hdr_end + sep_len, content_len);
        read_buf_.erase(0, total_needed);
        return true;
    }
    return false;
}

bool LspClient::handle_incoming_json_unlocked(const Json& msg,
                                              int expected_id,
                                              Json* out_resp) {
    if (!msg.is_object()) return false;

    const bool has_id     = msg.has("id") && !msg.get("id").is_null();
    const bool has_method = msg.has("method") && msg.get("method").is_string();

    // 1. Server-to-client request (has both id and method, e.g. workspace/configuration,
    //    window/workDoneProgress/create, client/registerCapability). Reply with result:null
    //    immediately so real servers (clangd, rust-analyzer, pyright) never stall!
    if (has_id && has_method) {
        queue_server_reply_unlocked(msg.get("id"));
        return false;
    }

    // 2. Server-to-client notification (has method, no id).
    if (!has_id && has_method) {
        const std::string method = msg.get("method").as_str();
        if (method == "textDocument/publishDiagnostics" &&
            msg.has("params") && msg.get("params").is_object()) {
            const Json& params = msg.get("params");
            const std::string uri = params.get("uri").as_str();
            const std::string key = uri_to_canon_path_unlocked(uri);
            if (!key.empty()) {
                auto doc_it = open_docs_.find(key);
                bool accept = true;
                if (doc_it != open_docs_.end() &&
                    params.has("version") && params.get("version").is_number()) {
                    const int pub_ver = static_cast<int>(params.get("version").as_int(0));
                    if (pub_ver < doc_it->second.version) {
                        accept = false; // Ignore stale diagnostics from older document version
                    }
                }
                if (accept) {
                    const std::string rel = (doc_it != open_docs_.end())
                                                ? doc_it->second.rel_path
                                                : uri_to_rel_path_unlocked(uri);
                    std::vector<LspDiagnostic> parsed_diags;
                    parse_diagnostics_array(params.get("diagnostics"), rel, parsed_diags);
                    diagnostics_by_path_[key] = std::move(parsed_diags);
                    if (doc_it != open_docs_.end()) {
                        doc_it->second.diag_fresh = true;
                    }
                }
            }
        }
        return false;
    }

    // 3. Response to one of our requests (has id, no method).
    if (has_id && !has_method && expected_id >= 0 && out_resp != nullptr) {
        if (msg.get("id").is_number() &&
            static_cast<int>(msg.get("id").as_int(-1)) == expected_id) {
            *out_resp = msg;
            return true;
        }
    }
    return false;
}

bool LspClient::pump_io_unlocked(int expected_id,
                                 const std::string& wait_diag_key,
                                 int64_t deadline_ms,
                                 Json* out_resp,
                                 std::string& err_out,
                                 bool teardown_on_timeout) {
    if (to_child_ < 0 || from_child_ < 0 || child_pid_.load(std::memory_order_acquire) <= 0) {
        err_out = "LSP process is not running";
        return false;
    }

    auto fail_and_teardown = [&](std::string reason) -> bool {
        err_out = std::move(reason);
        stop_unlocked(/*polite_shutdown=*/false);
        return false;
    };

    auto diag_ready = [&]() -> bool {
        if (wait_diag_key.empty()) return false;
        auto it = open_docs_.find(wait_diag_key);
        return it != open_docs_.end() && it->second.diag_fresh;
    };

    auto flush_nonblocking_write = [&]() -> bool {
        while (write_offset_ < write_buf_.size()) {
            ssize_t n = detail::write_pipe_nosigpipe(
                to_child_,
                write_buf_.data() + write_offset_,
                write_buf_.size() - write_offset_);
            if (n > 0) {
                write_offset_ += static_cast<size_t>(n);
            } else if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                err_out = std::string("LSP write failed: ") + std::strerror(errno);
                return false;
            } else {
                err_out = "LSP stdin closed";
                return false;
            }
        }
        if (write_offset_ >= write_buf_.size()) {
            write_buf_.clear();
            write_offset_ = 0;
        }
        return true;
    };

    bool matched_resp = false;
    auto drain_frames = [&](bool& fatal, std::string& ferr) {
        std::string frame;
        while (extract_next_frame_unlocked(frame, fatal, ferr)) {
            Json parsed;
            if (Json::try_parse(frame, parsed) && parsed.is_object()) {
                if (handle_incoming_json_unlocked(parsed, expected_id, out_resp)) {
                    matched_resp = true;
                }
            }
        }
    };

    char tmp[4096];

    for (;;) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            return fail_and_teardown("LSP client stopped");
        }
        if (StreamCancelScope::is_cancelled()) {
            return fail_and_teardown("LSP RPC cancelled");
        }

        // Process any already-buffered frames first.
        {
            bool fatal = false;
            std::string ferr;
            drain_frames(fatal, ferr);
            if (fatal) {
                return fail_and_teardown(std::move(ferr));
            }
        }

        // Opportunistically flush any queued writes (including replies to server requests).
        if (write_offset_ < write_buf_.size()) {
            if (!flush_nonblocking_write()) {
                return fail_and_teardown(err_out);
            }
        }

        // Check completion criteria once outgoing writes are flushed.
        if (write_offset_ >= write_buf_.size()) {
            if (expected_id >= 0) {
                if (matched_resp) return true;
            } else if (!wait_diag_key.empty()) {
                if (diag_ready()) return true;
            } else {
                return true;
            }
        }

        const int64_t rem = deadline_ms - detail::hook_steady_ms();
        if (rem <= 0) {
            std::string reason = (write_offset_ < write_buf_.size())
                                     ? "LSP write timed out"
                                     : (!wait_diag_key.empty() ? "LSP diagnostics timed out"
                                                               : "LSP response timed out");
            if (teardown_on_timeout) {
                return fail_and_teardown(std::move(reason));
            }
            err_out = std::move(reason);
            return false;
        }

        struct pollfd pfds[2] {};
        nfds_t nfds = 0;
        int in_idx  = -1;
        int out_idx = -1;

        // Always monitor stdout (POLLIN) even while writing to prevent pipe deadlock.
        if (from_child_ >= 0) {
            in_idx = static_cast<int>(nfds);
            pfds[nfds].fd     = from_child_;
            pfds[nfds].events = POLLIN;
            ++nfds;
        }
        if (write_offset_ < write_buf_.size() && to_child_ >= 0) {
            out_idx = static_cast<int>(nfds);
            pfds[nfds].fd     = to_child_;
            pfds[nfds].events = POLLOUT;
            ++nfds;
        }

        const int wait_ms = static_cast<int>(std::min<int64_t>(rem, 25));
        int prc = ::poll(pfds, nfds, wait_ms);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return fail_and_teardown(std::string("LSP poll failed: ") + std::strerror(errno));
        }
        if (prc == 0) continue;

        if (out_idx >= 0) {
            const short rev = pfds[out_idx].revents;
            if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
                return fail_and_teardown("LSP write failed: broken pipe");
            }
            if (rev & POLLOUT) {
                if (!flush_nonblocking_write()) {
                    return fail_and_teardown(err_out);
                }
            }
        }

        if (in_idx >= 0) {
            const short rev = pfds[in_idx].revents;
            if (rev & POLLNVAL) {
                return fail_and_teardown("LSP stdout descriptor closed");
            }
            if (rev & (POLLIN | POLLHUP | POLLERR)) {
                for (;;) {
                    ssize_t n = ::read(from_child_, tmp, sizeof(tmp));
                    if (n > 0) {
                        if (read_buf_.size() + static_cast<size_t>(n) >
                            kMaxLspFrameBytes + kMaxLspHeaderBytes) {
                            read_buf_.clear();
                            return fail_and_teardown("LSP response exceeded 4 MiB buffer limit");
                        }
                        read_buf_.append(tmp, static_cast<size_t>(n));
                    } else if (n == 0) {
                        bool fatal = false;
                        std::string ferr;
                        drain_frames(fatal, ferr);
                        if (!fatal && expected_id >= 0 && matched_resp) {
                            stop_unlocked(/*polite_shutdown=*/false);
                            return true;
                        }
                        if (!fatal && !wait_diag_key.empty() && diag_ready()) {
                            stop_unlocked(/*polite_shutdown=*/false);
                            return true;
                        }
                        return fail_and_teardown("LSP server closed stdout unexpectedly");
                    } else {
                        if (errno == EINTR) continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        return fail_and_teardown(std::string("LSP read failed: ") + std::strerror(errno));
                    }
                }
            }
        }
    }
}

bool LspClient::rpc_call_unlocked(const std::string& method,
                                  const Json& params,
                                  Json& out_result,
                                  std::string& err_out,
                                  int timeout_ms,
                                  bool teardown_on_timeout) {
    const int id = next_id_++;
    Json req = Json::object();
    req["jsonrpc"] = "2.0";
    req["id"]      = id;
    req["method"]  = method;
    req["params"]  = params;

    queue_message_unlocked(req.dump());

    const int effective_timeout = timeout_ms > 0 ? timeout_ms : 3000;
    const int64_t deadline_ms   = detail::hook_steady_ms() + effective_timeout;

    Json resp;
    if (!pump_io_unlocked(id, "", deadline_ms, &resp, err_out, teardown_on_timeout)) {
        return false;
    }

    if (resp.has("error") && !resp.get("error").is_null()) {
        const Json& e = resp.get("error");
        err_out = e.is_object() ? e.get("message").as_str("LSP JSON-RPC error") : e.dump();
        return false;
    }
    out_result = resp.get("result");
    return true;
}

bool LspClient::send_notification_unlocked(const std::string& method,
                                           const Json& params,
                                           int64_t deadline_ms,
                                           std::string& err_out) {
    Json notif = Json::object();
    notif["jsonrpc"] = "2.0";
    notif["method"]  = method;
    notif["params"]  = params;

    queue_message_unlocked(notif.dump());
    return pump_io_unlocked(-1, "", deadline_ms, nullptr, err_out, /*teardown_on_timeout=*/true);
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

bool LspClient::start_and_initialize(const std::string& workspace_dir,
                                     int timeout_ms,
                                     std::string* err) {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    std::string local_err;
    if (!spawn_unlocked(workspace_dir, &local_err)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    const int eff_timeout       = timeout_ms > 0 ? timeout_ms : 20000;
    const int64_t deadline_ms   = detail::hook_steady_ms() + eff_timeout;
    const std::string root_uri  = path_to_file_uri(canon_workspace_);
    std::string ws_name         = fs::path(canon_workspace_).filename().string();
    if (ws_name.empty()) ws_name = "workspace";

    Json params = Json::object();
    params["processId"] = static_cast<int64_t>(::getpid());
    params["rootPath"]  = canon_workspace_;
    params["rootUri"]   = root_uri;

    Json ws_folders = Json::array();
    Json folder = Json::object();
    folder["uri"]  = root_uri;
    folder["name"] = ws_name;
    ws_folders.push(std::move(folder));
    params["workspaceFolders"] = std::move(ws_folders);

    Json client_info = Json::object();
    client_info["name"]    = "mako";
    client_info["version"] = "4.4.0";
    params["clientInfo"] = std::move(client_info);

    // P2-C2: Safe initializationOptions to prevent untrusted repo code execution
    // (e.g. Cargo build.rs / proc-macros in rust-analyzer).
    const std::string lang_lc = to_lower_ascii(config_.language_id);
    const std::string bin_lc  = to_lower_ascii(config_.binary);
    if (lang_lc == "rust" || bin_lc.find("rust-analyzer") != std::string::npos) {
        Json init_opts = Json::object();
        Json cargo = Json::object();
        Json build_scripts = Json::object();
        build_scripts["enable"] = false;
        cargo["buildScripts"]   = std::move(build_scripts);
        init_opts["cargo"]      = std::move(cargo);
        Json proc_macro = Json::object();
        proc_macro["enable"]    = false;
        init_opts["procMacro"]  = std::move(proc_macro);
        params["initializationOptions"] = std::move(init_opts);
    } else if (lang_lc == "typescript" || lang_lc == "javascript" ||
               bin_lc.find("typescript-language-server") != std::string::npos) {
        Json init_opts = Json::object();
        Json tsserver = Json::object();
        tsserver["useSyntaxServer"] = "auto";
        init_opts["tsserver"]       = std::move(tsserver);
        params["initializationOptions"] = std::move(init_opts);
    }

    Json td_caps = Json::object();
    {
        Json sync = Json::object();
        sync["didSave"]             = true;
        sync["dynamicRegistration"] = false;
        td_caps["synchronization"]  = std::move(sync);
    }
    {
        Json pd = Json::object();
        pd["relatedInformation"]      = false;
        td_caps["publishDiagnostics"] = std::move(pd);
    }
    {
        Json diag = Json::object();
        diag["dynamicRegistration"] = false;
        td_caps["diagnostic"]       = std::move(diag);
    }
    {
        Json def = Json::object();
        def["linkSupport"]          = true;
        def["dynamicRegistration"]  = false;
        td_caps["definition"]       = std::move(def);
    }
    {
        Json dsym = Json::object();
        dsym["hierarchicalDocumentSymbolSupport"] = true;
        dsym["dynamicRegistration"]               = false;
        td_caps["documentSymbol"]                 = std::move(dsym);
    }

    Json ws_caps = Json::object();
    {
        Json wsym = Json::object();
        wsym["dynamicRegistration"] = false;
        ws_caps["symbol"]           = std::move(wsym);
        ws_caps["workspaceFolders"] = true;
        ws_caps["configuration"]    = true;
    }

    Json caps = Json::object();
    caps["textDocument"]   = std::move(td_caps);
    caps["workspace"]      = std::move(ws_caps);
    params["capabilities"] = std::move(caps);

    Json result;
    if (!rpc_call_unlocked("initialize", params, result, local_err, eff_timeout)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    if (result.is_object() && result.has("capabilities") && result.get("capabilities").is_object()) {
        const Json& scaps = result.get("capabilities");
        if (scaps.has("diagnosticProvider") && !scaps.get("diagnosticProvider").is_null()) {
            const Json& dp = scaps.get("diagnosticProvider");
            supports_pull_diag_ = dp.is_object() || dp.as_bool(false);
        }
    }

    const int64_t notif_deadline = std::max<int64_t>(deadline_ms, detail::hook_steady_ms() + 250);
    if (!send_notification_unlocked("initialized", Json::object(), notif_deadline, local_err)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    initialized_ = true;
    {
        std::lock_guard<std::mutex> wlk(ws_mu_);
        // canon_workspace_ is already populated; ensure visibility for lock-free file prep.
    }
    return true;
}

std::string LspClient::current_canon_workspace() const {
    std::lock_guard<std::mutex> wlk(ws_mu_);
    return canon_workspace_;
}

bool LspClient::prepare_sync_file_no_lock(const std::string& canon_ws,
                                          const std::string& rel_path,
                                          PreparedSyncFile& out,
                                          std::string& err_out) const {
    out = PreparedSyncFile{};
    if (canon_ws.empty() || child_pid_.load(std::memory_order_acquire) <= 0 ||
        stop_requested_.load(std::memory_order_acquire)) {
        err_out = "LSP client is not initialized";
        return false;
    }
    if (rel_path.empty()) {
        err_out = "file path must not be empty";
        return false;
    }
    if (!SafetyPolicy::is_path_within_workspace(canon_ws, rel_path)) {
        err_out = "path escapes workspace: " + rel_path;
        return false;
    }

    std::error_code ec;
    fs::path p(rel_path);
    fs::path full = p.is_absolute() ? p : (fs::path(canon_ws) / p);
    fs::path canon = fs::weakly_canonical(full, ec);
    if (ec) {
        err_out = "cannot resolve file path: " + rel_path;
        return false;
    }
    canon = canon.lexically_normal();

    // Double-check canonical path remains inside canonical workspace (guards symlinks).
    if (!SafetyPolicy::is_path_within_workspace(canon_ws, canon.string())) {
        err_out = "path escapes workspace: " + rel_path;
        return false;
    }

    // P2-H10: Perform bounded non-blocking file read BEFORE acquiring rpc_mu_!
    if (!read_regular_file_bounded(canon, out.content, err_out)) {
        return false;
    }

    out.key            = canon.generic_string();
    out.uri            = path_to_file_uri(out.key);
    out.content_sha256 = Sha256::hash_hex(out.content);
    fs::path rel_norm  = canon.lexically_relative(fs::path(canon_ws));
    out.clean_rel      = (!rel_norm.empty() && !rel_norm.is_absolute())
                             ? rel_norm.generic_string()
                             : rel_path;
    return true;
}

bool LspClient::sync_prepared_file_unlocked(const PreparedSyncFile& pf,
                                            std::string& canon_key_out,
                                            std::string& err_out,
                                            int timeout_ms) {
    canon_key_out.clear();
    if (!initialized_ || child_pid_.load(std::memory_order_acquire) <= 0) {
        err_out = "LSP client is not initialized";
        return false;
    }

    const int64_t deadline_ms = detail::hook_steady_ms() + (timeout_ms > 0 ? timeout_ms : 3000);
    auto it = open_docs_.find(pf.key);
    if (it == open_docs_.end()) {
        OpenDocState st;
        st.uri            = pf.uri;
        st.rel_path       = pf.clean_rel;
        st.content_sha256 = pf.content_sha256;
        st.version        = 1;
        st.diag_fresh     = false;
        open_docs_[pf.key] = std::move(st);
        diagnostics_by_path_.erase(pf.key);

        Json td = Json::object();
        td["uri"]        = pf.uri;
        td["languageId"] = config_.language_id.empty() ? "plaintext" : config_.language_id;
        td["version"]    = 1;
        td["text"]       = pf.content;

        Json params = Json::object();
        params["textDocument"] = std::move(td);
        if (!send_notification_unlocked("textDocument/didOpen", params, deadline_ms, err_out)) {
            return false;
        }
    } else if (it->second.content_sha256 != pf.content_sha256) {
        it->second.content_sha256 = pf.content_sha256;
        it->second.version       += 1;
        it->second.diag_fresh     = false;
        diagnostics_by_path_.erase(pf.key);

        Json td = Json::object();
        td["uri"]     = pf.uri;
        td["version"] = it->second.version;

        Json changes = Json::array();
        Json ch = Json::object();
        ch["text"] = pf.content;
        changes.push(std::move(ch));

        Json params = Json::object();
        params["textDocument"]   = std::move(td);
        params["contentChanges"] = std::move(changes);
        if (!send_notification_unlocked("textDocument/didChange", params, deadline_ms, err_out)) {
            return false;
        }
    }

    canon_key_out = pf.key;
    return true;
}

bool LspClient::sync_file(const std::string& rel_path, std::string* err) {
    if (err) err->clear();
    const std::string ws = current_canon_workspace();
    PreparedSyncFile pf;
    std::string local_err;
    if (!prepare_sync_file_no_lock(ws, rel_path, pf, local_err)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    std::lock_guard<std::mutex> lk(rpc_mu_);
    std::string key;
    if (!sync_prepared_file_unlocked(pf, key, local_err)) {
        if (err) *err = std::move(local_err);
        return false;
    }
    return true;
}

bool LspClient::get_diagnostics(const std::string& rel_path,
                                std::vector<LspDiagnostic>& out,
                                int timeout_ms,
                                std::string* err) {
    out.clear();
    if (err) err->clear();

    // P2-H10: Read and hash workspace file BEFORE acquiring rpc_mu_ so FIFO/slow FS never blocks stop().
    const std::string ws = current_canon_workspace();
    PreparedSyncFile pf;
    std::string local_err;
    if (!prepare_sync_file_no_lock(ws, rel_path, pf, local_err)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    std::lock_guard<std::mutex> lk(rpc_mu_);
    const int eff_timeout     = timeout_ms > 0 ? timeout_ms : 3000;
    const int64_t deadline_ms = detail::hook_steady_ms() + eff_timeout;

    std::string key;
    if (!sync_prepared_file_unlocked(pf, key, local_err, eff_timeout)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    auto doc_it = open_docs_.find(key);
    if (doc_it == open_docs_.end()) {
        if (err) *err = "internal error: synced document missing";
        return false;
    }

    // If not yet received fresh publishDiagnostics since didOpen/didChange:
    if (!doc_it->second.diag_fresh) {
        if (supports_pull_diag_) {
            // Brief window (up to 50ms) for push publishDiagnostics before issuing LSP 3.17 pull request.
            const int64_t brief_dl = std::min<int64_t>(deadline_ms, detail::hook_steady_ms() + 50);
            std::string brief_err;
            (void)pump_io_unlocked(-1, key, brief_dl, nullptr, brief_err, /*teardown_on_timeout=*/false);

            doc_it = open_docs_.find(key);
            if (doc_it != open_docs_.end() && !doc_it->second.diag_fresh) {
                const int rem_ms = static_cast<int>(std::max<int64_t>(1, deadline_ms - detail::hook_steady_ms()));
                Json params = Json::object();
                Json td = Json::object();
                td["uri"] = doc_it->second.uri;
                params["textDocument"] = std::move(td);

                Json pull_res;
                std::string pull_err;
                if (rpc_call_unlocked("textDocument/diagnostic", params, pull_res, pull_err,
                                      rem_ms, /*teardown_on_timeout=*/false)) {
                    if (pull_res.is_object() && pull_res.has("items") && pull_res.get("items").is_array()) {
                        std::vector<LspDiagnostic> parsed;
                        parse_diagnostics_array(pull_res.get("items"), doc_it->second.rel_path, parsed);
                        diagnostics_by_path_[key] = std::move(parsed);
                        doc_it->second.diag_fresh = true;
                    }
                } else if (!initialized_) {
                    if (err) *err = std::move(pull_err);
                    return false;
                }
            }
        }

        doc_it = open_docs_.find(key);
        if (doc_it != open_docs_.end() && !doc_it->second.diag_fresh) {
            // P2-H7: Do NOT kill the server if publishDiagnostics times out while still indexing!
            if (!pump_io_unlocked(-1, key, deadline_ms, nullptr, local_err, /*teardown_on_timeout=*/false)) {
                const bool still_alive =
                    (child_pid_.load(std::memory_order_acquire) > 0 &&
                     to_child_ >= 0 && from_child_ >= 0 &&
                     !stop_requested_.load(std::memory_order_acquire));
                if (still_alive && local_err == "LSP diagnostics timed out") {
                    if (err) {
                        *err = "[lsp] Server still indexing (0 diagnostics published yet); retry shortly or pass higher timeout_ms";
                    }
                    return true;
                }
                if (err) *err = std::move(local_err);
                return false;
            }
        }
    } else {
        // Already fresh: absorb any queued notifications without blocking.
        std::string ignore_err;
        (void)pump_io_unlocked(-1, "", detail::hook_steady_ms(), nullptr, ignore_err, /*teardown_on_timeout=*/false);
    }

    auto dit = diagnostics_by_path_.find(key);
    if (dit != diagnostics_by_path_.end()) {
        out = dit->second;
    }
    return true;
}

bool LspClient::goto_definition(const std::string& rel_path,
                                int line_1based,
                                int col_1based,
                                std::vector<LspLocation>& out,
                                int timeout_ms,
                                std::string* err) {
    out.clear();
    if (err) err->clear();

    if (line_1based < 1 || col_1based < 1) {
        if (err) *err = "line and col must be >= 1 (1-based)";
        return false;
    }

    // P2-H10: Read workspace file BEFORE acquiring rpc_mu_.
    const std::string ws = current_canon_workspace();
    PreparedSyncFile pf;
    std::string local_err;
    if (!prepare_sync_file_no_lock(ws, rel_path, pf, local_err)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    std::lock_guard<std::mutex> lk(rpc_mu_);
    const int eff_timeout = timeout_ms > 0 ? timeout_ms : 3000;
    std::string key;
    if (!sync_prepared_file_unlocked(pf, key, local_err, eff_timeout)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    auto doc_it = open_docs_.find(key);
    if (doc_it == open_docs_.end()) {
        if (err) *err = "internal error: synced document missing";
        return false;
    }

    Json td = Json::object();
    td["uri"] = doc_it->second.uri;

    Json pos = Json::object();
    pos["line"]      = line_1based - 1; // LSP 0-based
    pos["character"] = col_1based - 1;  // LSP 0-based

    Json params = Json::object();
    params["textDocument"] = std::move(td);
    params["position"]     = std::move(pos);

    Json result;
    if (!rpc_call_unlocked("textDocument/definition", params, result, local_err, eff_timeout)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    auto parse_one = [&](const Json& obj) {
        if (!obj.is_object()) return;
        LspLocation loc;
        if (obj.has("targetUri") && obj.get("targetUri").is_string()) {
            // LSP LocationLink
            loc.rel_path = uri_to_rel_path_unlocked(obj.get("targetUri").as_str());
            if (obj.has("targetSelectionRange") && obj.get("targetSelectionRange").is_object()) {
                parse_range_start_1based(obj.get("targetSelectionRange"), loc.line, loc.col);
            } else {
                parse_range_start_1based(obj.get("targetRange"), loc.line, loc.col);
            }
            out.push_back(std::move(loc));
        } else if (obj.has("uri") && obj.get("uri").is_string()) {
            // LSP Location
            loc.rel_path = uri_to_rel_path_unlocked(obj.get("uri").as_str());
            parse_range_start_1based(obj.get("range"), loc.line, loc.col);
            out.push_back(std::move(loc));
        }
    };

    if (result.is_object()) {
        parse_one(result);
    } else if (result.is_array()) {
        for (const auto& item : result.as_arr()) {
            parse_one(item);
        }
    }
    return true;
}

bool LspClient::document_symbols(const std::string& rel_path,
                                 std::vector<LspSymbol>& out,
                                 int timeout_ms,
                                 std::string* err) {
    out.clear();
    if (err) err->clear();

    // P2-H10: Read workspace file BEFORE acquiring rpc_mu_.
    const std::string ws = current_canon_workspace();
    PreparedSyncFile pf;
    std::string local_err;
    if (!prepare_sync_file_no_lock(ws, rel_path, pf, local_err)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    std::lock_guard<std::mutex> lk(rpc_mu_);
    const int eff_timeout = timeout_ms > 0 ? timeout_ms : 3000;
    std::string key;
    if (!sync_prepared_file_unlocked(pf, key, local_err, eff_timeout)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    auto doc_it = open_docs_.find(key);
    if (doc_it == open_docs_.end()) {
        if (err) *err = "internal error: synced document missing";
        return false;
    }

    Json td = Json::object();
    td["uri"] = doc_it->second.uri;
    Json params = Json::object();
    params["textDocument"] = std::move(td);

    Json result;
    if (!rpc_call_unlocked("textDocument/documentSymbol", params, result, local_err, eff_timeout)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    auto uri_to_rel = [&](const std::string& u) { return uri_to_rel_path_unlocked(u); };
    if (result.is_array()) {
        for (const auto& item : result.as_arr()) {
            parse_doc_symbol_recursive(item, doc_it->second.rel_path, uri_to_rel, 0, out);
        }
    }
    return true;
}

bool LspClient::workspace_symbols(const std::string& query,
                                  std::vector<LspSymbol>& out,
                                  int timeout_ms,
                                  std::string* err) {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    out.clear();

    if (!initialized_ || child_pid_.load(std::memory_order_acquire) <= 0) {
        if (err) *err = "LSP client is not initialized";
        return false;
    }

    const int eff_timeout = timeout_ms > 0 ? timeout_ms : 3000;
    Json params = Json::object();
    params["query"] = query;

    Json result;
    std::string local_err;
    if (!rpc_call_unlocked("workspace/symbol", params, result, local_err, eff_timeout)) {
        if (err) *err = std::move(local_err);
        return false;
    }

    auto uri_to_rel = [&](const std::string& u) { return uri_to_rel_path_unlocked(u); };
    if (result.is_array()) {
        for (const auto& item : result.as_arr()) {
            parse_doc_symbol_recursive(item, "", uri_to_rel, 0, out);
        }
    }
    return true;
}

// ============================================================================
// LspManager
// ============================================================================

LspManager::LspManager(std::string workspace_dir)
    : workspace_dir_(canonicalize_dir(workspace_dir)) {
    std::lock_guard<std::mutex> lk(mu_);
    init_default_servers_unlocked();
}

void LspManager::init_default_servers_unlocked() {
    auto add_default = [&](LspServerConfig cfg) {
        ServerEntry entry;
        entry.resolved_path       = resolve_trusted_lsp_binary(cfg.binary, workspace_dir_, /*allow_explicit_path=*/false);
        entry.allow_explicit_path = false;
        for (const auto& ext : cfg.extensions) {
            ext_to_lang_[to_lower_ascii(ext)] = cfg.language_id;
        }
        std::string lid = cfg.language_id;
        entry.config    = std::move(cfg);
        servers_[lid]   = std::move(entry);
    };

    // C / C++ -> clangd
    add_default(LspServerConfig{
        "cpp",
        "clangd",
        {},
        {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx"},
    });

    // Python -> pyright-langserver --stdio, fallback to pylsp
    {
        const std::string pyright = resolve_trusted_lsp_binary("pyright-langserver", workspace_dir_, false);
        const std::string pylsp   = pyright.empty() ? resolve_trusted_lsp_binary("pylsp", workspace_dir_, false) : std::string{};
        if (pyright.empty() && !pylsp.empty()) {
            add_default(LspServerConfig{"python", "pylsp", {}, {".py"}});
        } else {
            add_default(LspServerConfig{"python", "pyright-langserver", {"--stdio"}, {".py"}});
        }
    }

    // TypeScript / JavaScript -> typescript-language-server --stdio
    add_default(LspServerConfig{
        "typescript",
        "typescript-language-server",
        {"--stdio"},
        {".ts", ".tsx", ".js", ".jsx", ".mjs"},
    });

    // Rust -> rust-analyzer
    add_default(LspServerConfig{
        "rust",
        "rust-analyzer",
        {},
        {".rs"},
    });

    // Go -> gopls
    add_default(LspServerConfig{
        "go",
        "gopls",
        {},
        {".go"},
    });
}

void LspManager::register_server(LspServerConfig config) {
    if (config.language_id.empty() || config.binary.empty()) return;

    std::shared_ptr<LspClient> old_client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto cit = clients_.find(config.language_id);
        if (cit != clients_.end()) {
            old_client = std::move(cit->second);
            clients_.erase(cit);
        }

        // Remove stale extension mappings previously pointing to this language_id
        for (auto it = ext_to_lang_.begin(); it != ext_to_lang_.end(); ) {
            if (it->second == config.language_id) it = ext_to_lang_.erase(it);
            else ++it;
        }
        for (const auto& ext : config.extensions) {
            if (!ext.empty()) {
                std::string norm = to_lower_ascii(ext);
                if (norm.front() != '.') norm.insert(norm.begin(), '.');
                ext_to_lang_[norm] = config.language_id;
            }
        }

        ServerEntry entry;
        entry.allow_explicit_path = true;
        entry.resolved_path       = resolve_trusted_lsp_binary(config.binary, workspace_dir_, /*allow_explicit_path=*/true);
        std::string lid           = config.language_id;
        entry.config              = std::move(config);
        servers_[lid]             = std::move(entry);
    }
    if (old_client) old_client->stop();
}

void LspManager::set_workspace_dir(const std::string& ws) {
    const std::string new_ws = canonicalize_dir(ws);
    std::vector<std::shared_ptr<LspClient>> to_stop;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (new_ws == workspace_dir_) return;
        workspace_dir_      = new_ws;
        workspace_approved_ = false;
        for (auto& [lid, entry] : servers_) {
            (void)lid;
            entry.resolved_path = resolve_trusted_lsp_binary(
                entry.config.binary, workspace_dir_, entry.allow_explicit_path);
        }
        for (auto& [lid, cl] : clients_) {
            (void)lid;
            if (cl) to_stop.push_back(std::move(cl));
        }
        clients_.clear();
    }
    for (auto& cl : to_stop) cl->stop();
}

std::string LspManager::workspace_dir() const {
    std::lock_guard<std::mutex> lk(mu_);
    return workspace_dir_;
}

bool LspManager::is_workspace_approved() const {
    std::lock_guard<std::mutex> lk(mu_);
    return workspace_approved_;
}

void LspManager::set_workspace_approved(bool approved) {
    std::lock_guard<std::mutex> lk(mu_);
    workspace_approved_ = approved;
}

bool LspManager::is_server_running_for_path(const std::string& rel_path,
                                            const std::string& language_hint) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::string lid;
    if (!rel_path.empty()) {
        lid = language_for_path_unlocked(rel_path);
    } else if (!language_hint.empty()) {
        lid = to_lower_ascii(language_hint);
        if (servers_.find(lid) == servers_.end()) {
            auto ext_it = ext_to_lang_.find(lid.front() == '.' ? lid : ("." + lid));
            if (ext_it != ext_to_lang_.end()) lid = ext_it->second;
        }
    }
    if (!lid.empty()) {
        auto cit = clients_.find(lid);
        return cit != clients_.end() && cit->second &&
               cit->second->is_running() && cit->second->is_initialized();
    }
    for (const auto& [k, cl] : clients_) {
        (void)k;
        if (cl && cl->is_running() && cl->is_initialized()) return true;
    }
    return false;
}

std::vector<LspServerStatus> LspManager::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<LspServerStatus> out;
    out.reserve(servers_.size());
    for (const auto& [lid, entry] : servers_) {
        LspServerStatus st;
        st.language_id   = lid;
        st.binary        = entry.config.binary;
        st.resolved_path = entry.resolved_path;
        st.installed     = !entry.resolved_path.empty();
        auto cit         = clients_.find(lid);
        if (cit != clients_.end() && cit->second && cit->second->is_running()) {
            st.running = true;
            st.pid     = cit->second->child_pid();
        }
        out.push_back(std::move(st));
    }
    return out;
}

size_t LspManager::running_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    size_t count = 0;
    for (const auto& [lid, cl] : clients_) {
        (void)lid;
        if (cl && cl->is_running()) ++count;
    }
    return count;
}

pid_t LspManager::server_pid(const std::string& language_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = clients_.find(language_id);
    if (it != clients_.end() && it->second && it->second->is_running()) {
        return it->second->child_pid();
    }
    return -1;
}

std::string LspManager::language_for_path_unlocked(const std::string& rel_path) const {
    fs::path p(rel_path);
    const std::string ext = to_lower_ascii(p.extension().string());
    if (ext.empty()) return {};
    auto it = ext_to_lang_.find(ext);
    return (it != ext_to_lang_.end()) ? it->second : std::string{};
}

std::string LspManager::language_for_path(const std::string& rel_path) const {
    std::lock_guard<std::mutex> lk(mu_);
    return language_for_path_unlocked(rel_path);
}

std::string LspManager::detect_workspace_language_unlocked() const {
    std::error_code ec;
    fs::path root(workspace_dir_);
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) return {};

    std::map<std::string, size_t> counts;
    size_t scanned = 0;
    auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
    for (; it != fs::recursive_directory_iterator() && scanned < 256; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        const std::string fname = it->path().filename().string();
        if (it->is_directory(ec)) {
            if (fname == ".git" || fname == ".mako" || fname == "node_modules" ||
                fname == "build" || fname == "target" || fname == ".venv" || it.depth() >= 2) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        ++scanned;
        const std::string lid = language_for_path_unlocked(it->path().string());
        if (!lid.empty()) {
            auto sit = servers_.find(lid);
            if (sit != servers_.end() && !sit->second.resolved_path.empty()) {
                counts[lid] += 1;
            }
        }
    }

    std::string best;
    size_t best_count = 0;
    for (const auto& [lid, cnt] : counts) {
        if (cnt > best_count) {
            best       = lid;
            best_count = cnt;
        }
    }
    return best;
}

std::shared_ptr<LspClient> LspManager::get_or_start_client(const std::string& language_id,
                                                           int timeout_ms,
                                                           std::string* err) {
    ServerEntry entry;
    std::string ws;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto sit = servers_.find(language_id);
        if (sit == servers_.end()) {
            if (err) *err = "no LSP server configured for language: " + language_id;
            return nullptr;
        }
        if (sit->second.resolved_path.empty()) {
            if (err) {
                *err = "LSP server '" + sit->second.config.binary +
                       "' for '" + language_id + "' is not installed on this host";
            }
            return nullptr;
        }
        auto cit = clients_.find(language_id);
        if (cit != clients_.end() && cit->second &&
            cit->second->is_running() && cit->second->is_initialized()) {
            return cit->second;
        }
        entry = sit->second;
        ws    = workspace_dir_;
    }

    auto client = std::make_shared<LspClient>(entry.config, entry.allow_explicit_path);
    std::string init_err;
    const int init_timeout = (timeout_ms > 0) ? std::max(timeout_ms, 20000) : 20000;
    if (!client->start_and_initialize(ws, init_timeout, &init_err)) {
        client->stop();
        if (err) *err = std::move(init_err);
        return nullptr;
    }

    std::shared_ptr<LspClient> stale;
    std::shared_ptr<LspClient> active;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (workspace_dir_ != ws || servers_.find(language_id) == servers_.end()) {
            stale = std::move(client);
        } else {
            auto cit = clients_.find(language_id);
            if (cit != clients_.end() && cit->second &&
                cit->second->is_running() && cit->second->is_initialized()) {
                active = cit->second;
                stale  = std::move(client);
            } else {
                if (cit != clients_.end()) stale = std::move(cit->second);
                clients_[language_id] = client;
                active                = std::move(client);
            }
        }
    }
    if (stale) stale->stop();
    if (!active && err) {
        *err = "LSP workspace changed during initialization";
    }
    return active;
}

bool LspManager::get_diagnostics(const std::string& rel_path,
                                 std::vector<LspDiagnostic>& out,
                                 int timeout_ms,
                                 std::string* err) {
    out.clear();
    const std::string ws = workspace_dir();
    if (!SafetyPolicy::is_path_within_workspace(ws, rel_path)) {
        if (err) *err = "path escapes workspace: " + rel_path;
        return false;
    }
    const std::string lang = language_for_path(rel_path);
    if (lang.empty()) {
        if (err) *err = "no LSP server registered for file extension: " + rel_path;
        return false;
    }
    auto client = get_or_start_client(lang, timeout_ms, err);
    if (!client) return false;
    return client->get_diagnostics(rel_path, out, timeout_ms, err);
}

bool LspManager::goto_definition(const std::string& rel_path,
                                 int line_1based,
                                 int col_1based,
                                 std::vector<LspLocation>& out,
                                 int timeout_ms,
                                 std::string* err) {
    out.clear();
    const std::string ws = workspace_dir();
    if (!SafetyPolicy::is_path_within_workspace(ws, rel_path)) {
        if (err) *err = "path escapes workspace: " + rel_path;
        return false;
    }
    const std::string lang = language_for_path(rel_path);
    if (lang.empty()) {
        if (err) *err = "no LSP server registered for file extension: " + rel_path;
        return false;
    }
    auto client = get_or_start_client(lang, timeout_ms, err);
    if (!client) return false;
    return client->goto_definition(rel_path, line_1based, col_1based, out, timeout_ms, err);
}

bool LspManager::document_symbols(const std::string& rel_path,
                                  std::vector<LspSymbol>& out,
                                  int timeout_ms,
                                  std::string* err) {
    out.clear();
    const std::string ws = workspace_dir();
    if (!SafetyPolicy::is_path_within_workspace(ws, rel_path)) {
        if (err) *err = "path escapes workspace: " + rel_path;
        return false;
    }
    const std::string lang = language_for_path(rel_path);
    if (lang.empty()) {
        if (err) *err = "no LSP server registered for file extension: " + rel_path;
        return false;
    }
    auto client = get_or_start_client(lang, timeout_ms, err);
    if (!client) return false;
    return client->document_symbols(rel_path, out, timeout_ms, err);
}

bool LspManager::workspace_symbols(const std::string& query,
                                   std::vector<LspSymbol>& out,
                                   const std::string& language_hint,
                                   int timeout_ms,
                                   std::string* err) {
    out.clear();
    if (!language_hint.empty()) {
        std::string lid = to_lower_ascii(language_hint);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (servers_.find(lid) == servers_.end()) {
                auto ext_it = ext_to_lang_.find(lid.front() == '.' ? lid : ("." + lid));
                if (ext_it != ext_to_lang_.end()) lid = ext_it->second;
            }
        }
        auto client = get_or_start_client(lid, timeout_ms, err);
        if (!client) return false;
        return client->workspace_symbols(query, out, timeout_ms, err);
    }

    // 1. If any LSP clients are already running, query all of them.
    std::vector<std::shared_ptr<LspClient>> running;
    std::string fallback_lang;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& [lid, cl] : clients_) {
            (void)lid;
            if (cl && cl->is_running() && cl->is_initialized()) {
                running.push_back(cl);
            }
        }
        if (running.empty()) {
            fallback_lang = detect_workspace_language_unlocked();
        }
    }

    if (!running.empty()) {
        bool any_ok = false;
        std::string last_err;
        for (auto& cl : running) {
            std::vector<LspSymbol> sub;
            std::string sub_err;
            if (cl->workspace_symbols(query, sub, timeout_ms, &sub_err)) {
                any_ok = true;
                for (auto& s : sub) out.push_back(std::move(s));
            } else {
                last_err = std::move(sub_err);
            }
        }
        if (!any_ok && err) *err = last_err.empty() ? "workspace/symbol failed" : last_err;
        return any_ok;
    }

    // 2. Otherwise lazily start the primary detected workspace language server.
    if (fallback_lang.empty()) {
        if (err) *err = "no running or matching installed LSP server found for workspace";
        return false;
    }
    auto client = get_or_start_client(fallback_lang, timeout_ms, err);
    if (!client) return false;
    return client->workspace_symbols(query, out, timeout_ms, err);
}

void LspManager::stop_all() {
    std::vector<std::shared_ptr<LspClient>> to_stop;
    {
        std::lock_guard<std::mutex> lk(mu_);
        to_stop.reserve(clients_.size());
        for (auto& [lid, cl] : clients_) {
            (void)lid;
            if (cl) to_stop.push_back(std::move(cl));
        }
        clients_.clear();
    }
    for (auto& cl : to_stop) cl->stop();
}

} // namespace wh
#endif // !_WIN32
