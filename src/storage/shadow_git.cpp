#include "storage/shadow_git.hpp"
#include "harness/platform.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/stat.h>
#ifndef _WIN32
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#else
#include <process.h>
#endif

namespace fs = std::filesystem;

namespace wh::storage {

namespace {

constexpr const char* kDefaultExcludes[] = {
    ".git/",
    ".mako/",
    ".harness/",
    "build/",
    "node_modules/",
    "target/",
    "*.gguf",
    "*.bin",
    "*.safetensors",
};

constexpr const char* kSkippedScanDirs[] = {
    ".git",
    ".mako",
    ".harness",
    "build",
    "node_modules",
    "target",
};

bool is_skipped_dir_name(const std::string& name) {
    for (const char* d : kSkippedScanDirs) {
        if (name == d) return true;
    }
    return false;
}

std::string trim_ws(const std::string& s) {
    const size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    const size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

bool is_valid_hex_hash(const std::string& s) {
    if (s.size() < 7 || s.size() > 64) return false;
    for (char c : s) {
        const bool hex = (c >= '0' && c <= '9') ||
                         (c >= 'a' && c <= 'f') ||
                         (c >= 'A' && c <= 'F');
        if (!hex) return false;
    }
    return true;
}

bool is_safe_workspace_relpath(const std::string& rel) {
    if (rel.empty() || rel[0] == '/') return false;
    if (rel == ".git" || rel.rfind(".git/", 0) == 0) return false;
    if (rel == ".mako" || rel.rfind(".mako/", 0) == 0) return false;
    fs::path p(rel);
    for (const auto& part : p) {
        if (part == "..") return false;
    }
    return true;
}

// Escape a relative path so gitignore/exclude treats it as a literal path from repo root.
std::string escape_exclude_path(const std::string& rel) {
    std::string out = "/";
    out.reserve(rel.size() + 4);
    for (char c : rel) {
        if (c == '*' || c == '?' || c == '[' || c == ']' || c == '\\') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    return out;
}

std::vector<std::string> split_nul(const std::string& data) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start < data.size()) {
        const size_t nul = data.find('\0', start);
        if (nul == std::string::npos) {
            if (start < data.size()) {
                out.push_back(data.substr(start));
            }
            break;
        }
        if (nul > start) {
            out.push_back(data.substr(start, nul - start));
        }
        start = nul + 1;
    }
    return out;
}

std::string extract_trailer(const std::string& body, const std::string& key_prefix) {
    std::istringstream iss(body);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(key_prefix, 0) == 0) {
            return trim_ws(line.substr(key_prefix.size()));
        }
    }
    return {};
}

bool has_symlink_in_rel_chain(const fs::path& root, const fs::path& rel) {
    if (rel.is_absolute()) return true;
    fs::path cur = root;
    for (const auto& part : rel) {
        if (part.empty() || part == ".") continue;
        if (part == "..") return true;
        cur /= part;
#ifdef _WIN32
        std::error_code ec;
        auto st = fs::symlink_status(cur, ec);
        if (!ec && fs::is_symlink(st)) return true;
#else
        struct stat st{};
        if (::lstat(cur.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
            return true;
        }
#endif
    }
    return false;
}

bool verify_shadow_paths_nosymlink(const fs::path& ws, std::string* out_err) {
    const fs::path checks[] = {
        fs::path(".mako"),
        fs::path(".mako") / "checkpoints.git",
        fs::path(".mako") / "checkpoints.git" / "HEAD",
        fs::path(".mako") / "checkpoints.git" / "index",
        fs::path(".mako") / "checkpoints.git" / "config",
        fs::path(".mako") / "checkpoints.git" / "info",
        fs::path(".mako") / "checkpoints.git" / "info" / "exclude",
        fs::path(".mako") / "checkpoints.git" / "objects",
        fs::path(".mako") / "checkpoints.git" / "objects" / "info",
        fs::path(".mako") / "checkpoints.git" / "refs",
        fs::path(".mako") / "checkpoints.git" / "logs",
    };
    for (const auto& rel : checks) {
        if (has_symlink_in_rel_chain(ws, rel)) {
            if (out_err) {
                *out_err = "refusing symlink in shadow git path: " + (ws / rel).string();
            }
            return false;
        }
    }

    // Codex H13: Recursively inspect <shadow_dir> up to depth 4 and reject any symlink.
    const fs::path shadow_dir = ws / ".mako" / "checkpoints.git";
#ifdef _WIN32
    std::error_code ec_sd;
    auto sd_st = fs::symlink_status(shadow_dir, ec_sd);
    if (!ec_sd && fs::exists(sd_st)) {
        if (fs::is_symlink(sd_st) || !fs::is_directory(sd_st)) {
            if (out_err) *out_err = "refusing symlink or non-directory shadow git dir: " + shadow_dir.string();
            return false;
        }
        std::error_code ec;
        auto it = fs::recursive_directory_iterator(shadow_dir, fs::directory_options::none, ec);
        const fs::recursive_directory_iterator end;
        while (!ec && it != end) {
            std::error_code eec;
            if (fs::is_symlink(fs::symlink_status(it->path(), eec)) && !eec) {
                if (out_err) *out_err = "refusing symlink inside shadow git tree: " + it->path().string();
                return false;
            }
            if (it.depth() >= 4) it.disable_recursion_pending();
            it.increment(ec);
        }
    }
    const fs::path forbidden[] = {
        shadow_dir / "commondir",
        shadow_dir / "config.worktree",
        shadow_dir / "objects" / "info" / "alternates",
    };
    for (const auto& f : forbidden) {
        std::error_code fec;
        if (fs::exists(fs::symlink_status(f, fec)) && !fec) {
            if (out_err) *out_err = "refusing untrusted shadow git indirection file: " + f.string();
            return false;
        }
    }
#else
    struct stat sd_st{};
    if (::lstat(shadow_dir.c_str(), &sd_st) == 0) {
        if (S_ISLNK(sd_st.st_mode) || !S_ISDIR(sd_st.st_mode)) {
            if (out_err) {
                *out_err = "refusing symlink or non-directory shadow git dir: " + shadow_dir.string();
            }
            return false;
        }
        std::error_code ec;
        auto it = fs::recursive_directory_iterator(
            shadow_dir, fs::directory_options::none, ec);
        const fs::recursive_directory_iterator end;
        while (!ec && it != end) {
            const fs::path entry_path = it->path();
            struct stat est{};
            if (::lstat(entry_path.c_str(), &est) == 0 && S_ISLNK(est.st_mode)) {
                if (out_err) {
                    *out_err = "refusing symlink inside shadow git tree: " + entry_path.string();
                }
                return false;
            }
            if (it.depth() >= 4) {
                it.disable_recursion_pending();
            }
            it.increment(ec);
        }
    }

    // H3: Reject git repository indirection files that could redirect config/hooks/objects outside shadow_dir.
    const fs::path forbidden[] = {
        shadow_dir / "commondir",
        shadow_dir / "config.worktree",
        shadow_dir / "objects" / "info" / "alternates",
    };
    for (const auto& f : forbidden) {
        struct stat st{};
        if (::lstat(f.c_str(), &st) == 0) {
            if (out_err) {
                *out_err = "refusing untrusted shadow git indirection file: " + f.string();
            }
            return false;
        }
    }
#endif
    return true;
}

bool write_clean_config(const fs::path& shadow_git_dir, std::string* out_err);

bool atomic_write_shadow_file(const fs::path& target, const std::string& data, std::string* out_err) {
    static std::atomic<uint64_t> tmp_seq{0};
#ifdef _WIN32
    std::error_code ec;
    auto st = fs::symlink_status(target, ec);
    if (!ec && fs::is_symlink(st)) {
        if (out_err) *out_err = "refusing to overwrite symlink: " + target.string();
        return false;
    }
    const fs::path parent = target.parent_path();
    const std::string tmp_name = "." + target.filename().string() + ".mako.tmp." +
                                 std::to_string(static_cast<uint64_t>(::_getpid())) + "." +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    const fs::path tmp_path = parent / tmp_name;
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            if (out_err) *out_err = "cannot create temp shadow file";
            return false;
        }
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            fs::remove(tmp_path, ec);
            if (out_err) *out_err = "failed writing shadow file: " + target.string();
            return false;
        }
    }
    ec.clear();
    fs::rename(tmp_path, target, ec);
    if (ec) {
        std::error_code rm_ec;
        fs::remove(target, rm_ec);
        ec.clear();
        fs::rename(tmp_path, target, ec);
        if (ec) {
            fs::remove(tmp_path, rm_ec);
            if (out_err) *out_err = "failed renaming shadow file: " + target.string();
            return false;
        }
    }
    return true;
#else
    struct stat st{};
    if (::lstat(target.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
        if (out_err) *out_err = "refusing to overwrite symlink: " + target.string();
        return false;
    }
    const fs::path parent = target.parent_path();
    const std::string tmp_name = "." + target.filename().string() + ".mako.tmp." +
                                 std::to_string(static_cast<uint64_t>(::getpid())) + "." +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    const fs::path tmp_path = parent / tmp_name;

    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (out_err) *out_err = "cannot create temp shadow file: " + std::string(std::strerror(errno));
        return false;
    }
    size_t written = 0;
    bool ok = true;
    while (written < data.size()) {
        const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        written += static_cast<size_t>(n);
    }
    if (ok && ::fsync(fd) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
    if (!ok) {
        ::unlink(tmp_path.c_str());
        if (out_err) *out_err = "failed writing shadow file: " + target.string();
        return false;
    }
    if (::rename(tmp_path.c_str(), target.c_str()) != 0) {
        ::unlink(tmp_path.c_str());
        if (out_err) *out_err = "failed renaming shadow file: " + target.string();
        return false;
    }
    return true;
#endif
}

bool write_clean_config(const fs::path& shadow_git_dir, std::string* out_err) {
    static constexpr const char* kCleanConfig =
        "[core]\n"
        "\trepositoryformatversion = 0\n"
        "\tfilemode = true\n"
        "\tbare = false\n"
        "\tautocrlf = false\n"
        "\tquotepath = false\n"
        "\thooksPath = /dev/null\n"
        "\tfsmonitor = false\n"
        "[gc]\n"
        "\tauto = 0\n"
        "[commit]\n"
        "\tgpgsign = false\n"
        "[tag]\n"
        "\tgpgsign = false\n"
        "[user]\n"
        "\tname = MAKO Shadow Checkpoint\n"
        "\temail = mako-shadow@local\n";
    return atomic_write_shadow_file(shadow_git_dir / "config", kCleanConfig, out_err);
}

void prune_empty_parents(const fs::path& file_path, const fs::path& workspace_root) {
    std::error_code ec;
    fs::path cur = file_path.parent_path();
    const fs::path canon_root = fs::weakly_canonical(workspace_root, ec);
    while (!cur.empty()) {
#ifdef _WIN32
        auto st = fs::symlink_status(cur, ec);
        if (ec || fs::is_symlink(st) || !fs::is_directory(st)) break;
#else
        struct stat st{};
        if (::lstat(cur.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) break;
#endif
        const fs::path canon_cur = fs::weakly_canonical(cur, ec);
        if (ec || canon_cur == canon_root) break;
        if (!fs::is_empty(cur, ec) || ec) break;
        fs::remove(cur, ec);
        if (ec) break;
        cur = cur.parent_path();
    }
}

} // namespace

CheckpointTracker::CheckpointTracker(std::string workspace_dir, size_t max_file_bytes)
    : workspace_dir_(std::move(workspace_dir)),
      max_file_bytes_(max_file_bytes) {
    std::error_code ec;
    const fs::path canon = fs::weakly_canonical(workspace_dir_, ec);
    if (!ec && !canon.empty()) {
        workspace_dir_ = canon.string();
    }
    shadow_git_dir_ = (fs::path(workspace_dir_) / ".mako" / "checkpoints.git").string();
}

CheckpointTracker::GitRunResult CheckpointTracker::run_git(
    const std::vector<std::string>& args,
    bool                            with_work_tree) const {
    GitRunResult res;
#ifdef _WIN32
    std::vector<std::string> git_args = {
        "-c", "core.fsmonitor=false",
        "-c", "core.hooksPath=NUL",
        "-c", "core.autocrlf=false",
        "-c", "protocol.file.allow=never",
    };
    for (const auto& a : args) git_args.push_back(a);

    std::vector<std::string> env_unset = {
        "GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY",
        "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_COMMON_DIR", "GIT_CONFIG",
        "GIT_CONFIG_PARAMETERS", "GIT_CONFIG_COUNT", "GIT_CONFIG_GLOBAL",
        "GIT_CONFIG_SYSTEM", "GIT_CONFIG_NOSYSTEM", "GIT_PREFIX",
        "GIT_SUPER_PREFIX", "GIT_NAMESPACE", "GIT_SHALLOW_FILE",
        "GIT_GRAFT_FILE", "GIT_EXEC_PATH", "GIT_TEMPLATE_DIR",
    };
    std::map<std::string, std::string> env_overrides = {
        {"GIT_CONFIG_GLOBAL", "NUL"},
        {"GIT_CONFIG_NOSYSTEM", "1"},
        {"GIT_TERMINAL_PROMPT", "0"},
        {"LC_ALL", "C"},
    };
    if (with_work_tree) {
        const std::string shadow_index_file = (fs::path(shadow_git_dir_) / "index").string();
        env_overrides["GIT_DIR"] = shadow_git_dir_;
        env_overrides["GIT_COMMON_DIR"] = shadow_git_dir_;
        env_overrides["GIT_WORK_TREE"] = workspace_dir_;
        env_overrides["GIT_INDEX_FILE"] = shadow_index_file;
    }
    const std::string git_exe = wh::find_executable_in_path("git");
    auto pres = wh::run_process_isolated(
        git_exe.empty() ? "git" : git_exe,
        git_args,
        with_work_tree ? workspace_dir_ : "",
        env_overrides,
        env_unset,
        "",
        nullptr,
        30000);
    res.exit_code = pres.spawn_failed ? -1 : pres.exit_code;
    res.stdout_str = std::move(pres.stdout_data);
    res.stderr_str = pres.spawn_failed ? pres.error : std::move(pres.stderr_data);
    return res;
#else
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe(out_pipe) != 0) {
        res.stderr_str = std::string("pipe(stdout) failed: ") + std::strerror(errno);
        return res;
    }
    if (::pipe(err_pipe) != 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        res.stderr_str = std::string("pipe(stderr) failed: ") + std::strerror(errno);
        return res;
    }

    // Prepare argv and env scrub list BEFORE fork() to avoid heap allocations in child.
    // Codex H4: Hardened -c overrides on EVERY git invocation prevent fsmonitor/hooks/autocrlf/file-protocol abuse.
    std::vector<std::string> owned_args;
    owned_args.reserve(args.size() + 10);
    owned_args.push_back("git");
    owned_args.push_back("-c");
    owned_args.push_back("core.fsmonitor=false");
    owned_args.push_back("-c");
    owned_args.push_back("core.hooksPath=/dev/null");
    owned_args.push_back("-c");
    owned_args.push_back("core.autocrlf=false");
    owned_args.push_back("-c");
    owned_args.push_back("protocol.file.allow=never");
    for (const auto& a : args) owned_args.push_back(a);

    std::vector<char*> argv;
    argv.reserve(owned_args.size() + 1);
    for (auto& a : owned_args) argv.push_back(a.data());
    argv.push_back(nullptr);

    // H4 + Codex H4: Collect ALL inherited GIT_* env vars in parent so child scrubs every single one safely.
    std::vector<std::string> git_env_names = {
        "GIT_DIR",
        "GIT_WORK_TREE",
        "GIT_INDEX_FILE",
        "GIT_OBJECT_DIRECTORY",
        "GIT_ALTERNATE_OBJECT_DIRECTORIES",
        "GIT_COMMON_DIR",
        "GIT_CONFIG",
        "GIT_CONFIG_PARAMETERS",
        "GIT_CONFIG_COUNT",
        "GIT_CONFIG_GLOBAL",
        "GIT_CONFIG_SYSTEM",
        "GIT_CONFIG_NOSYSTEM",
        "GIT_PREFIX",
        "GIT_SUPER_PREFIX",
        "GIT_NAMESPACE",
        "GIT_SHALLOW_FILE",
        "GIT_GRAFT_FILE",
        "GIT_EXEC_PATH",
        "GIT_TEMPLATE_DIR",
    };
    if (environ) {
        for (char** ep = environ; *ep != nullptr; ++ep) {
            const char* entry = *ep;
            if (std::strncmp(entry, "GIT_", 4) == 0) {
                const char* eq = std::strchr(entry, '=');
                if (eq && eq > entry) {
                    git_env_names.emplace_back(entry, static_cast<size_t>(eq - entry));
                }
            }
        }
    }
    std::sort(git_env_names.begin(), git_env_names.end());
    git_env_names.erase(std::unique(git_env_names.begin(), git_env_names.end()), git_env_names.end());

    std::vector<const char*> unset_ptrs;
    unset_ptrs.reserve(git_env_names.size());
    for (const auto& n : git_env_names) unset_ptrs.push_back(n.c_str());

    const std::string shadow_index_file = (fs::path(shadow_git_dir_) / "index").string();
    const char* c_git_dir    = shadow_git_dir_.c_str();
    const char* c_work_dir   = workspace_dir_.c_str();
    const char* c_index_file = shadow_index_file.c_str();

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        res.stderr_str = std::string("fork() failed: ") + std::strerror(errno);
        return res;
    }

    if (pid == 0) {
        // Child process: redirect stdout/stderr, scrub ALL inherited GIT_* env vars, set isolated shadow git env, execvp("git")
        ::close(out_pipe[0]);
        ::close(err_pipe[0]);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(out_pipe[1]);
        ::close(err_pipe[1]);

        int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::close(devnull);
        }

        for (const char* var : unset_ptrs) {
            ::unsetenv(var);
        }

        ::setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
        ::setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
        ::setenv("GIT_TERMINAL_PROMPT", "0", 1);
        ::setenv("LC_ALL", "C", 1);

        if (with_work_tree) {
            ::setenv("GIT_DIR", c_git_dir, 1);
            ::setenv("GIT_COMMON_DIR", c_git_dir, 1);
            ::setenv("GIT_WORK_TREE", c_work_dir, 1);
            ::setenv("GIT_INDEX_FILE", c_index_file, 1);
            if (::chdir(c_work_dir) != 0) {
                ::_exit(126);
            }
        }

        ::execvp("git", argv.data());
        ::_exit(127);
    }

    // Parent process: drain both stdout and stderr concurrently via poll()
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);

    struct pollfd pfds[2];
    pfds[0].fd     = out_pipe[0];
    pfds[0].events = POLLIN;
    pfds[1].fd     = err_pipe[0];
    pfds[1].events = POLLIN;

    int open_fds = 2;
    char buf[4096];

    while (open_fds > 0) {
        const int prc = ::poll(pfds, 2, -1);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < 2; ++i) {
            if (pfds[i].fd < 0) continue;
            if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                const ssize_t n = ::read(pfds[i].fd, buf, sizeof(buf));
                if (n > 0) {
                    if (i == 0) {
                        res.stdout_str.append(buf, static_cast<size_t>(n));
                    } else {
                        res.stderr_str.append(buf, static_cast<size_t>(n));
                    }
                } else if (n == 0 || (n < 0 && errno != EINTR)) {
                    ::close(pfds[i].fd);
                    pfds[i].fd = -1;
                    --open_fds;
                }
            }
        }
    }
    if (pfds[0].fd >= 0) ::close(pfds[0].fd);
    if (pfds[1].fd >= 0) ::close(pfds[1].fd);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) break;
    }
    if (WIFEXITED(status)) {
        res.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        res.exit_code = 128 + WTERMSIG(status);
    } else {
        res.exit_code = -1;
    }

    return res;
#endif
}

bool CheckpointTracker::init(std::string* out_err) {
    const fs::path ws(workspace_dir_);
    if (!verify_shadow_paths_nosymlink(ws, out_err)) {
        return false;
    }

    const fs::path mako_dir = ws / ".mako";
#ifdef _WIN32
    {
        std::error_code mec;
        auto st = fs::symlink_status(mako_dir, mec);
        if (!mec && fs::exists(st)) {
            if (fs::is_symlink(st) || !fs::is_directory(st)) {
                if (out_err) *out_err = "refusing non-directory or symlink .mako path";
                return false;
            }
        } else {
            mec.clear();
            fs::create_directory(mako_dir, mec);
            if (mec) {
                if (out_err) *out_err = "failed to create .mako dir: " + mec.message();
                return false;
            }
        }
    }
#else
    struct stat st{};
    if (::lstat(mako_dir.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
            if (out_err) *out_err = "refusing non-directory or symlink .mako path";
            return false;
        }
    } else {
        if (::mkdir(mako_dir.c_str(), 0700) != 0 && errno != EEXIST) {
            if (out_err) *out_err = "failed to create .mako dir: " + std::string(std::strerror(errno));
            return false;
        }
    }
#endif

    std::error_code ec;
    if (!fs::exists(fs::path(shadow_git_dir_) / "HEAD", ec)) {
        auto r = run_git({"init", "--bare", "--quiet", shadow_git_dir_}, /*with_work_tree=*/false);
        if (r.exit_code != 0) {
            if (out_err) *out_err = "git init --bare failed: " + r.stderr_str;
            return false;
        }
    }

    if (!verify_shadow_paths_nosymlink(ws, out_err)) {
        return false;
    }

    // Codex H4 + H3: Write a clean controlled config inside checkpoints.git (never trusting an attacker-planted
    // filter.*.clean / core.fsmonitor / hooksPath in an existing .mako/checkpoints.git/config!).
    if (!write_clean_config(fs::path(shadow_git_dir_), out_err)) {
        return false;
    }

    return refresh_excludes(out_err);
}

bool CheckpointTracker::refresh_excludes(std::string* out_err) {
    const fs::path ws(workspace_dir_);
    if (!verify_shadow_paths_nosymlink(ws, out_err)) {
        return false;
    }

    std::error_code ec;
    const fs::path info_dir = fs::path(shadow_git_dir_) / "info";
#ifdef _WIN32
    {
        std::error_code iec;
        auto st = fs::symlink_status(info_dir, iec);
        if (!iec && fs::exists(st)) {
            if (fs::is_symlink(st) || !fs::is_directory(st)) {
                if (out_err) *out_err = "refusing symlink or non-dir shadow info path";
                return false;
            }
        } else {
            iec.clear();
            fs::create_directories(info_dir, iec);
            if (iec) {
                if (out_err) *out_err = "failed to create shadow info dir: " + iec.message();
                return false;
            }
        }
    }
#else
    struct stat st{};
    if (::lstat(info_dir.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
            if (out_err) *out_err = "refusing symlink or non-dir shadow info path";
            return false;
        }
    } else {
        if (::mkdir(info_dir.c_str(), 0700) != 0 && errno != EEXIST) {
            if (out_err) *out_err = "failed to create shadow info dir: " + std::string(std::strerror(errno));
            return false;
        }
    }
#endif

    std::ostringstream ofs;
    ofs << "# MAKO Shadow Git Default Excludes (auto-generated)\n";
    for (const char* pat : kDefaultExcludes) {
        ofs << pat << "\n";
    }

    // Merge user .makoignore rules if present
    const fs::path makoignore_path = fs::path(workspace_dir_) / ".makoignore";
    if (!has_symlink_in_rel_chain(ws, ".makoignore") && fs::is_regular_file(makoignore_path, ec)) {
        std::ifstream ifs(makoignore_path);
        if (ifs.is_open()) {
            ofs << "\n# Workspace .makoignore\n";
            std::string line;
            while (std::getline(ifs, line)) {
                ofs << line << "\n";
            }
        }
    }

    // Exclude any regular files exceeding max_file_bytes_ (e.g. > 10 MiB)
    std::vector<std::string> oversized;
    const fs::path ws_root(workspace_dir_);
    auto it = fs::recursive_directory_iterator(
        ws_root, fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    while (!ec && it != end) {
        const fs::directory_entry& entry = *it;
        std::error_code entry_ec;
        if (entry.is_symlink(entry_ec)) {
            it.increment(ec);
            continue;
        }
        if (entry.is_directory(entry_ec) && !entry_ec) {
            const std::string name = entry.path().filename().string();
            if (is_skipped_dir_name(name)) {
                it.disable_recursion_pending();
            }
        } else if (entry.is_regular_file(entry_ec) && !entry_ec) {
            const uintmax_t sz = entry.file_size(entry_ec);
            if (!entry_ec && sz > max_file_bytes_) {
                const fs::path rel = fs::relative(entry.path(), ws_root, entry_ec);
                if (!entry_ec && !rel.empty()) {
                    oversized.push_back(rel.generic_string());
                }
            }
        }
        it.increment(ec);
    }

    if (!oversized.empty()) {
        std::sort(oversized.begin(), oversized.end());
        ofs << "\n# Oversized files (> " << max_file_bytes_ << " bytes)\n";
        for (const auto& rel : oversized) {
            ofs << escape_exclude_path(rel) << "\n";
        }
    }

    const fs::path exclude_path = info_dir / "exclude";
    return atomic_write_shadow_file(exclude_path, ofs.str(), out_err);
}

std::optional<std::string> CheckpointTracker::resolve_commit_hash(
    const std::string& ref,
    std::string*       out_err) const {
    if (ref.empty() || ref[0] == '-') {
        if (out_err) *out_err = "invalid checkpoint ref";
        return std::nullopt;
    }
    auto r = run_git({"rev-parse", "--verify", "--quiet", ref + "^{commit}"});
    if (r.exit_code != 0) {
        if (out_err) *out_err = "checkpoint commit not found: " + ref;
        return std::nullopt;
    }
    std::string hash = trim_ws(r.stdout_str);
    if (!is_valid_hex_hash(hash)) {
        if (out_err) *out_err = "unexpected commit hash format";
        return std::nullopt;
    }
    return hash;
}

std::vector<std::string> CheckpointTracker::list_tree_files(const std::string& commit_hash) const {
    auto r = run_git({"ls-tree", "-r", "-z", "--name-only", commit_hash});
    if (r.exit_code != 0) return {};
    return split_nul(r.stdout_str);
}

std::vector<std::string> CheckpointTracker::list_cached_files() const {
    auto r = run_git({"ls-files", "-z", "--cached"});
    if (r.exit_code != 0) return {};
    return split_nul(r.stdout_str);
}

SnapshotResult CheckpointTracker::snapshot(const std::string& label, const std::string& turn_id) {
    SnapshotResult res;
    res.label   = label;
    res.turn_id = turn_id;

    std::string err;
    if (!verify_shadow_paths_nosymlink(fs::path(workspace_dir_), &err)) {
        res.error = err;
        return res;
    }
    if (!fs::exists(fs::path(shadow_git_dir_) / "HEAD")) {
        if (!init(&err)) {
            res.error = err;
            return res;
        }
    } else {
        if (!write_clean_config(fs::path(shadow_git_dir_), &err)) {
            res.error = err;
            return res;
        }
        if (!refresh_excludes(&err)) {
            res.error = err;
            return res;
        }
    }

    // Stage worktree respecting info/exclude (.git/, .mako/, .makoignore, >10 MiB)
    auto add_r = run_git({"add", "-A", "--", "."});
    if (add_r.exit_code != 0) {
        res.error = "git add failed: " + add_r.stderr_str;
        return res;
    }

    // Check if shadow HEAD already exists
    const auto head_opt = resolve_commit_hash("HEAD");
    size_t changed_count = 0;

    if (head_opt.has_value()) {
        auto diff_q = run_git({"diff", "--cached", "--quiet"});
        if (diff_q.exit_code == 0) {
            // No staged changes -> skip empty no-op commit cleanly
            res.ok          = true;
            res.created     = false;
            res.commit_hash = *head_opt;
            res.file_count  = 0;
            return res;
        }
        auto names_r = run_git({"diff", "--cached", "-z", "--name-only"});
        if (names_r.exit_code == 0) {
            changed_count = split_nul(names_r.stdout_str).size();
        }
    } else {
        const auto staged = list_cached_files();
        if (staged.empty()) {
            // Empty workspace, nothing to commit
            res.ok         = true;
            res.created    = false;
            res.file_count = 0;
            return res;
        }
        changed_count = staged.size();
    }

    const std::string safe_label = label.empty() ? "checkpoint" : label;
    std::string msg = "mako-checkpoint: " + safe_label + "\n\n"
                    + "Mako-Turn-Id: " + turn_id + "\n"
                    + "Mako-Label: " + safe_label + "\n";

    auto commit_r = run_git({"commit", "--no-verify", "--quiet", "-m", msg});
    if (commit_r.exit_code != 0) {
        res.error = "git commit failed: " + commit_r.stderr_str;
        return res;
    }

    const auto new_head = resolve_commit_hash("HEAD", &err);
    if (!new_head.has_value()) {
        res.error = "failed to resolve new HEAD: " + err;
        return res;
    }

    res.ok          = true;
    res.created     = true;
    res.commit_hash = *new_head;
    res.file_count  = changed_count;
    return res;
}

std::optional<std::string> CheckpointTracker::diff_since(const std::string& checkpoint_hash,
                                                         std::string*       out_err) const {
    if (!verify_shadow_paths_nosymlink(fs::path(workspace_dir_), out_err)) {
        return std::nullopt;
    }
    const auto resolved = resolve_commit_hash(checkpoint_hash, out_err);
    if (!resolved.has_value()) {
        return std::nullopt;
    }

    auto r = run_git({"diff", "--no-ext-diff", "--no-textconv", *resolved});
    if (r.exit_code != 0) {
        if (out_err) *out_err = "git diff failed: " + r.stderr_str;
        return std::nullopt;
    }
    return r.stdout_str;
}

std::optional<std::string> CheckpointTracker::get_checkpoint_turn_id(
    const std::string& checkpoint_hash) const {
    if (!verify_shadow_paths_nosymlink(fs::path(workspace_dir_), nullptr)) {
        return std::nullopt;
    }
    const auto resolved = resolve_commit_hash(checkpoint_hash);
    if (!resolved.has_value()) return std::nullopt;

    auto r = run_git({"log", "-1", "--format=%B", *resolved});
    if (r.exit_code != 0) return std::nullopt;
    return extract_trailer(r.stdout_str, "Mako-Turn-Id:");
}

RestoreResult CheckpointTracker::restore(const std::string& checkpoint_hash,
                                         RestoreMode        mode,
                                         MakoStore*         store,
                                         std::string*       out_err) {
    RestoreResult res;
    res.mode = mode;

    std::string err;
    if (!verify_shadow_paths_nosymlink(fs::path(workspace_dir_), &err)) {
        res.error = err;
        if (out_err) *out_err = err;
        return res;
    }
    if (!write_clean_config(fs::path(shadow_git_dir_), &err)) {
        res.error = err;
        if (out_err) *out_err = err;
        return res;
    }
    const auto resolved = resolve_commit_hash(checkpoint_hash, &err);
    if (!resolved.has_value()) {
        res.error = err;
        if (out_err) *out_err = err;
        return res;
    }
    res.checkpoint_hash = *resolved;

    if (auto tid = get_checkpoint_turn_id(*resolved); tid.has_value()) {
        res.linked_turn_id = *tid;
    }

    // Atomicity pre-check for Both/ConversationOnly BEFORE mutating ANY workspace file!
    const bool do_conv  = (mode == RestoreMode::ConversationOnly || mode == RestoreMode::Both);
    const bool do_files = (mode == RestoreMode::FilesOnly || mode == RestoreMode::Both);

    if (do_conv && store != nullptr) {
        if (!store->is_open()) {
            res.error = "MakoStore is not open for conversation restore";
            if (out_err) *out_err = res.error;
            return res;
        }
        if (!res.linked_turn_id.empty() && !store->get_turn(res.linked_turn_id).has_value()) {
            res.error = "linked turn_id not found in MakoStore: " + res.linked_turn_id;
            if (out_err) *out_err = res.error;
            return res;
        }
    }

    if (do_files) {
        const auto target_vec = list_tree_files(*resolved);
        const std::set<std::string> target_set(target_vec.begin(), target_vec.end());

        std::set<std::string> tracked_set;
        for (const auto& f : list_cached_files()) {
            tracked_set.insert(f);
        }
        if (auto head_hash = resolve_commit_hash("HEAD"); head_hash.has_value()) {
            for (const auto& f : list_tree_files(*head_hash)) {
                tracked_set.insert(f);
            }
        }

        // Remove tracked files added after the target checkpoint, checking lstat on EVERY parent component!
        const fs::path ws_root(workspace_dir_);
        for (const auto& rel : tracked_set) {
            if (target_set.count(rel) > 0) continue;
            if (!is_safe_workspace_relpath(rel)) continue;
            const fs::path rel_p(rel);
            if (rel_p.has_parent_path() && has_symlink_in_rel_chain(ws_root, rel_p.parent_path())) {
                continue;
            }

            const fs::path full = ws_root / rel_p;
#ifdef _WIN32
            std::error_code sec;
            if (fs::exists(fs::symlink_status(full, sec)) && !sec) {
                std::error_code ec;
                if (fs::remove(full, ec) && !ec) {
                    ++res.files_removed;
                    prune_empty_parents(full, ws_root);
                }
            }
#else
            struct stat st{};
            if (::lstat(full.c_str(), &st) == 0) {
                std::error_code ec;
                if (fs::remove(full, ec) && !ec) {
                    ++res.files_removed;
                    prune_empty_parents(full, ws_root);
                }
            }
#endif
        }

        // Reset shadow index to checkpoint tree
        auto rt = run_git({"read-tree", *resolved});
        if (rt.exit_code != 0) {
            res.error = "git read-tree failed: " + rt.stderr_str;
            if (out_err) *out_err = res.error;
            return res;
        }

        // Restore all files from target checkpoint into workspace
        if (!target_vec.empty()) {
            auto co = run_git({"checkout", *resolved, "--", "."});
            if (co.exit_code != 0) {
                res.error = "git checkout failed: " + co.stderr_str;
                if (out_err) *out_err = res.error;
                return res;
            }
            res.files_restored = target_vec.size();
        }
    }

    if (do_conv && store != nullptr && !res.linked_turn_id.empty()) {
        std::string fork_err;
        auto forked = store->fork_from(
            res.linked_turn_id,
            "system",
            "[checkpoint restore " + res.checkpoint_hash.substr(0, 12) + "]",
            "",
            "",
            &fork_err);
        if (!forked.has_value()) {
            res.error = "MakoStore::fork_from failed: " + fork_err;
            if (out_err) *out_err = res.error;
            return res;
        }
        res.forked_turn_id = forked->id;
    }

    res.ok = true;
    return res;
}

std::vector<CheckpointInfo> CheckpointTracker::list_checkpoints(int limit) const {
    std::vector<CheckpointInfo> out;
    if (!verify_shadow_paths_nosymlink(fs::path(workspace_dir_), nullptr)) return out;
    if (limit <= 0) limit = 50;
    if (!resolve_commit_hash("HEAD").has_value()) return out;

    // Format: hash \x1f timestamp \x1f body \x1e
    auto r = run_git({"log", "-n", std::to_string(limit), "--format=%H%x1f%ct%x1f%B%x1e"});
    if (r.exit_code != 0) return out;

    size_t pos = 0;
    while (pos < r.stdout_str.size()) {
        const size_t rec_end = r.stdout_str.find('\x1e', pos);
        const std::string rec = (rec_end == std::string::npos)
            ? r.stdout_str.substr(pos)
            : r.stdout_str.substr(pos, rec_end - pos);
        pos = (rec_end == std::string::npos) ? r.stdout_str.size() : rec_end + 1;

        const size_t f1 = rec.find('\x1f');
        if (f1 == std::string::npos) continue;
        const size_t f2 = rec.find('\x1f', f1 + 1);
        if (f2 == std::string::npos) continue;

        CheckpointInfo info;
        info.commit_hash   = trim_ws(rec.substr(0, f1));
        info.timestamp_sec = std::strtoll(rec.substr(f1 + 1, f2 - f1 - 1).c_str(), nullptr, 10);
        const std::string body = rec.substr(f2 + 1);
        info.turn_id       = extract_trailer(body, "Mako-Turn-Id:");
        info.label         = extract_trailer(body, "Mako-Label:");
        if (!info.commit_hash.empty()) {
            out.push_back(std::move(info));
        }
    }
    return out;
}

} // namespace wh::storage
