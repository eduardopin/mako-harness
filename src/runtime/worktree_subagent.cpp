#include "harness/worktree_subagent.hpp"
#include "harness/parallel_search.hpp"
#include "harness/platform.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <sstream>
#include <sys/stat.h>
#include <utility>
#ifndef _WIN32
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#else
#include <process.h>
#endif

namespace wh {

namespace {

namespace fs = std::filesystem;

// Serialize parent-repo git worktree add/remove/prune metadata mutations across concurrent subagents.
std::mutex& git_worktree_mutex() {
    static std::mutex mu;
    return mu;
}

std::string trim_copy(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string sanitize_task_id(const std::string& raw_id) {
    static std::atomic<uint64_t> seq{0};
    std::string out;
    out.reserve(raw_id.size());
    for (unsigned char c : raw_id) {
        if (std::isalnum(c) || c == '-' || c == '_') {
            out.push_back(static_cast<char>(c));
        } else if (c == '.' && !out.empty() && out.back() != '.') {
            out.push_back('.');
        } else {
            out.push_back('_');
        }
    }
    while (!out.empty() && (out.front() == '.' || out.front() == '-')) {
        out.erase(0, 1);
    }
    while (!out.empty() && out.back() == '.') {
        out.pop_back();
    }
    if (out.empty()) {
#ifdef _WIN32
        const auto pid_num = static_cast<long>(::_getpid());
#else
        const auto pid_num = static_cast<long>(::getpid());
#endif
        out = "task_" + std::to_string(pid_num) + "_" +
              std::to_string(seq.fetch_add(1, std::memory_order_relaxed) + 1);
    }
    return out;
}

struct GitExecResult {
    int         exit_code = -1;
    std::string output;
    std::string error;
    bool        timed_out = false;
};

int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Runs `git <args...>` via fork/execve with ALL inherited `GIT_*` environment variables scrubbed,
// trusted-PATH binary resolution, and O_CLOEXEC pipes so concurrent forks cannot leak FDs.
GitExecResult run_git_scrubbed(const std::vector<std::string>& git_args,
                               int timeout_ms = 30000,
                               size_t max_capture = 1024u * 1024u) {
    GitExecResult res;
#ifdef _WIN32
    const std::string git_bin = find_executable_in_path("git");
    if (git_bin.empty()) {
        res.error = "git executable not found in PATH";
        return res;
    }
    auto pres = run_process_isolated(
        git_bin,
        git_args,
        "",
        {{"GIT_TERMINAL_PROMPT", "0"}},
        {"GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR", "GIT_PREFIX"},
        "",
        nullptr,
        timeout_ms > 0 ? timeout_ms : 30000);
    res.exit_code = pres.spawn_failed ? -1 : pres.exit_code;
    res.timed_out = pres.timed_out;
    res.output = pres.stdout_data + pres.stderr_data;
    if (max_capture > 0 && res.output.size() > max_capture) res.output.resize(max_capture);
    if (pres.spawn_failed) res.error = pres.error;
    else if (pres.timed_out) res.error = "git command timed out";
    return res;
#else
    const std::string git_bin = resolve_trusted_system_binary("git");
    if (git_bin.empty()) {
        res.error = "trusted git executable not found";
        return res;
    }

    int out_pipe[2] = {-1, -1};
    if (::pipe2(out_pipe, O_CLOEXEC) != 0) {
        res.error = std::string("pipe2 failed: ") + std::strerror(errno);
        return res;
    }

    // Build argv and scrubbed envp BEFORE fork() (100% async-signal-safe in multithreaded code)
    std::vector<std::string> argv_storage;
    argv_storage.reserve(git_args.size() + 1);
    argv_storage.push_back(git_bin);
    for (const auto& a : git_args) argv_storage.push_back(a);

    std::vector<char*> cargv;
    cargv.reserve(argv_storage.size() + 1);
    for (auto& a : argv_storage) cargv.push_back(a.data());
    cargv.push_back(nullptr);

    std::vector<std::string> env_storage;
    if (environ != nullptr) {
        for (char** ep = environ; *ep != nullptr; ++ep) {
            const char* entry = *ep;
            if (std::strncmp(entry, "GIT_", 4) == 0) {
                continue; // Scrub all GIT_* env vars!
            }
            env_storage.emplace_back(entry);
        }
    }
    env_storage.emplace_back("GIT_TERMINAL_PROMPT=0");

    std::vector<char*> cenvp;
    cenvp.reserve(env_storage.size() + 1);
    for (auto& e : env_storage) cenvp.push_back(e.data());
    cenvp.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        res.error = std::string("fork failed: ") + std::strerror(errno);
        return res;
    }

    if (pid == 0) {
        ::close(out_pipe[0]);
        int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(out_pipe[1], STDERR_FILENO);
        ::close(out_pipe[1]);

        ::execve(git_bin.c_str(), cargv.data(), cenvp.data());
        _exit(127);
    }

    ::close(out_pipe[1]);
    int fd = out_pipe[0];
    (void)::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);

    const int64_t deadline = steady_ms() + (timeout_ms > 0 ? timeout_ms : 30000);
    const size_t cap_bytes = (max_capture > 0) ? max_capture : (1024u * 1024u);
    char buf[4096];

    while (fd >= 0) {
        int64_t rem = deadline - steady_ms();
        if (rem <= 0) {
            res.timed_out = true;
            break;
        }
        struct pollfd pfd{};
        pfd.fd     = fd;
        pfd.events = POLLIN;
        int prc = ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 1000)));
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (prc == 0) continue;

        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            if (res.output.size() < cap_bytes) {
                const size_t take = std::min<size_t>(static_cast<size_t>(n), cap_bytes - res.output.size());
                res.output.append(buf, take);
            }
            continue;
        }
        if (n == 0) {
            ::close(fd);
            fd = -1;
            break;
        }
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
        ::close(fd);
        fd = -1;
        break;
    }

    if (fd >= 0) ::close(fd);

    if (res.timed_out) {
        (void)::kill(pid, SIGTERM);
        int st = 0;
        bool reaped = false;
        for (int i = 0; i < 20; ++i) {
            if (::waitpid(pid, &st, WNOHANG) == pid) {
                reaped = true;
                break;
            }
            ::usleep(10000);
        }
        if (!reaped) {
            (void)::kill(pid, SIGKILL);
            while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        }
        res.exit_code = 124;
        res.error     = "git command timed out";
        return res;
    }

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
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

bool is_internal_runtime_path(const std::string& path_part, const std::string& harness_dir) {
    const std::string h_prefix = harness_dir.empty() ? ".harness" : harness_dir;
    return path_part == ".mako" || path_part.rfind(".mako/", 0) == 0 ||
           path_part == ".harness" || path_part.rfind(".harness/", 0) == 0 ||
           path_part == h_prefix || path_part.rfind(h_prefix + "/", 0) == 0;
}

std::string filter_runtime_status_lines(const std::string& raw_status, const std::string& harness_dir) {
    std::istringstream iss(raw_status);
    std::string line;
    std::string filtered;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() < 4) continue;
        const std::string path_part = line.substr(3);
        if (is_internal_runtime_path(path_part, harness_dir)) {
            continue;
        }
        if (!filtered.empty()) filtered.push_back('\n');
        filtered += line;
    }
    return filtered;
}

// Parses `git status --porcelain -z -uall` output and returns non-internal untracked paths.
std::vector<std::string> extract_untracked_user_files(const std::string& raw_z_status,
                                                      const std::string& harness_dir) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < raw_z_status.size()) {
        const size_t nul = raw_z_status.find('\0', pos);
        const std::string entry = (nul == std::string::npos)
                                      ? raw_z_status.substr(pos)
                                      : raw_z_status.substr(pos, nul - pos);
        pos = (nul == std::string::npos) ? raw_z_status.size() : (nul + 1);
        if (entry.size() < 4) continue;

        const char x = entry[0];
        const char y = entry[1];
        const std::string path_part = entry.substr(3);
        if (x == '?' && y == '?') {
            if (!is_internal_runtime_path(path_part, harness_dir)) {
                out.push_back(path_part);
            }
        } else if (x == 'R' || x == 'C' || y == 'R' || y == 'C') {
            // Skip secondary NUL-terminated source path emitted for renames/copies
            const size_t nul2 = raw_z_status.find('\0', pos);
            pos = (nul2 == std::string::npos) ? raw_z_status.size() : (nul2 + 1);
        }
    }
    return out;
}

#ifndef _WIN32
// Ensures `dir` exists as a real non-symlink directory with 0700 permissions (if newly created)
// and returns an O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC fd, or -1 on error.
int open_or_create_secure_subdir(int parent_fd, const char* name) {
    if (parent_fd < 0 || !name || !*name) return -1;
    struct stat st{};
    if (::fstatat(parent_fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno != ENOENT) return -1;
        if (::mkdirat(parent_fd, name, 0700) != 0 && errno != EEXIST) {
            return -1;
        }
    } else if (!S_ISDIR(st.st_mode)) {
        // Reject symlinks or regular files occupying the directory name
        return -1;
    }
    int fd = ::openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    return fd;
}
#endif

// Atomically writes `patch_bytes` to `<repo_dir>/.mako/artifacts/subagent_<safe_id>.patch`
// with 0600 permissions and strict O_NOFOLLOW symlink protection.
bool save_subagent_patch_atomic(const std::string& repo_dir,
                                const std::string& safe_id,
                                const std::string& patch_bytes,
                                std::string& out_patch_path) {
    out_patch_path.clear();
    if (repo_dir.empty() || safe_id.empty() || patch_bytes.empty()) return false;
#ifdef _WIN32
    static std::atomic<uint64_t> tmp_seq{0};
    std::error_code ec;
    const fs::path art_dir = fs::path(repo_dir) / ".mako" / "artifacts";
    fs::create_directories(art_dir, ec);
    if (ec) return false;
    const std::string final_name = "subagent_" + safe_id + ".patch";
    const std::string tmp_name = ".tmp_subagent_" + safe_id + "_" + std::to_string(::_getpid()) + "_" +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed) + 1);
    const fs::path tmp_path = art_dir / tmp_name;
    const fs::path final_path = art_dir / final_name;
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs.write(patch_bytes.data(), static_cast<std::streamsize>(patch_bytes.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            fs::remove(tmp_path, ec);
            return false;
        }
    }
    ec.clear();
    fs::rename(tmp_path, final_path, ec);
    if (ec) {
        std::error_code rm_ec;
        fs::remove(final_path, rm_ec);
        ec.clear();
        fs::rename(tmp_path, final_path, ec);
        if (ec) {
            fs::remove(tmp_path, rm_ec);
            return false;
        }
    }
    out_patch_path = final_path.string();
    return true;
#else
    int repo_fd = ::open(repo_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (repo_fd < 0) return false;

    int mako_fd = open_or_create_secure_subdir(repo_fd, ".mako");
    ::close(repo_fd);
    if (mako_fd < 0) return false;

    int art_fd = open_or_create_secure_subdir(mako_fd, "artifacts");
    ::close(mako_fd);
    if (art_fd < 0) return false;

    static std::atomic<uint64_t> tmp_seq{0};
    const std::string final_name = "subagent_" + safe_id + ".patch";
    const std::string tmp_name =
        ".tmp_subagent_" + safe_id + "_" + std::to_string(::getpid()) + "_" +
        std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed) + 1);

    // Reject if final_name already exists as a symlink or directory
    struct stat existing_st{};
    if (::fstatat(art_fd, final_name.c_str(), &existing_st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(existing_st.st_mode)) {
            ::close(art_fd);
            return false;
        }
    }

    int fd = ::openat(art_fd, tmp_name.c_str(),
                      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        ::close(art_fd);
        return false;
    }
    (void)::fchmod(fd, 0600);

    size_t written = 0;
    bool write_ok = true;
    while (written < patch_bytes.size()) {
        ssize_t n = ::write(fd, patch_bytes.data() + written, patch_bytes.size() - written);
        if (n > 0) {
            written += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        write_ok = false;
        break;
    }
    if (write_ok) {
        (void)::fsync(fd);
    }
    if (::close(fd) != 0) {
        write_ok = false;
    }

    if (!write_ok) {
        (void)::unlinkat(art_fd, tmp_name.c_str(), 0);
        ::close(art_fd);
        return false;
    }

    if (::renameat(art_fd, tmp_name.c_str(), art_fd, final_name.c_str()) != 0) {
        (void)::unlinkat(art_fd, tmp_name.c_str(), 0);
        ::close(art_fd);
        return false;
    }

    ::close(art_fd);
    out_patch_path = (fs::path(repo_dir) / ".mako" / "artifacts" / final_name).string();
    return true;
#endif
}

void cleanup_worktree_locked(const std::string& repo_dir,
                             const fs::path& wt_path,
                             const fs::path& worktrees_root,
                             const fs::path& mako_root) {
    (void)run_git_scrubbed({"-C", repo_dir, "worktree", "remove", "--force", wt_path.string()}, 30000);
    (void)run_git_scrubbed({"-C", repo_dir, "worktree", "prune"}, 15000);

    std::error_code ec;
    if (fs::exists(wt_path, ec)) {
        fs::remove_all(wt_path, ec);
    }
    // Remove empty .mako/worktrees and .mako directories if we left them completely empty
    if (fs::exists(worktrees_root, ec) && fs::is_empty(worktrees_root, ec)) {
        fs::remove(worktrees_root, ec);
    }
    if (fs::exists(mako_root, ec) && fs::is_empty(mako_root, ec)) {
        fs::remove(mako_root, ec);
    }
}

} // namespace

SubagentResult WorktreeSubagentRunner::run(const SubagentTask& task,
                                           const HarnessConfig& base_cfg,
                                           std::shared_ptr<LlmProvider> provider,
                                           const AgentTurnCallbacks& cb) {
    const auto t0 = std::chrono::steady_clock::now();
    SubagentResult result;
    const std::string safe_id = sanitize_task_id(task.id);
    result.id = task.id.empty() ? safe_id : task.id;

    auto finish = [&]() -> SubagentResult {
        const auto t1 = std::chrono::steady_clock::now();
        result.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        return result;
    };

    AgentTurnCallbacks child_cb = cb;
    if (!child_cb.on_approval_request && task.on_approval_request) {
        child_cb.on_approval_request = task.on_approval_request;
    }
    if (!child_cb.cancel_flag && task.cancel_flag) {
        child_cb.cancel_flag = task.cancel_flag;
    }

    if (child_cb.cancel_flag && child_cb.cancel_flag->load(std::memory_order_acquire)) {
        result.error = "Cancelled";
        return finish();
    }

    const std::string base_ref = task.base_ref.empty() ? std::string("HEAD") : task.base_ref;
    if (base_ref.front() == '-') {
        result.error = "invalid base_ref: " + base_ref;
        return finish();
    }

    std::error_code ec;
    const fs::path ws_raw = base_cfg.workspace_dir.empty() ? fs::current_path(ec) : fs::path(base_cfg.workspace_dir);
    if (ec || !fs::exists(ws_raw, ec) || !fs::is_directory(ws_raw, ec)) {
        result.error = "workspace_dir does not exist: " + base_cfg.workspace_dir;
        return finish();
    }
    const fs::path ws_canon = fs::weakly_canonical(ws_raw, ec);
    const std::string repo_dir = ec ? ws_raw.string() : ws_canon.string();

    // 1. Validate workspace is a git repository and base_ref resolves to a commit
    {
        auto chk = run_git_scrubbed({"-C", repo_dir, "rev-parse", "--is-inside-work-tree"}, 10000);
        if (!chk.error.empty() || chk.exit_code != 0 || trim_copy(chk.output) != "true") {
            result.error = "workspace is not a git repository: " + repo_dir;
            return finish();
        }
        auto ref_chk = run_git_scrubbed({"-C", repo_dir, "rev-parse", "--verify", base_ref + "^{commit}"}, 10000);
        if (!ref_chk.error.empty() || ref_chk.exit_code != 0) {
            result.error = "invalid base_ref '" + base_ref + "': " + trim_copy(ref_chk.output);
            return finish();
        }
    }

    // 2. Create isolated detached git worktree at <workspace>/.mako/worktrees/sub_<id>
    const fs::path mako_root      = fs::path(repo_dir) / ".mako";
    const fs::path worktrees_root = mako_root / "worktrees";
    const fs::path wt_path        = worktrees_root / ("sub_" + safe_id);
    result.worktree_path          = wt_path.string();

    bool worktree_created = false;
    {
        std::lock_guard<std::mutex> lock(git_worktree_mutex());
        if (fs::exists(wt_path, ec)) {
            result.error = "worktree path already exists: " + wt_path.string();
            return finish();
        }
        fs::create_directories(worktrees_root, ec);
        if (ec) {
            result.error = "failed to create worktrees dir: " + ec.message();
            return finish();
        }

        auto add_res = run_git_scrubbed(
            {"-C", repo_dir, "worktree", "add", "--detach", wt_path.string(), base_ref}, 30000);
        if (!add_res.error.empty() || add_res.exit_code != 0) {
            result.error = !add_res.error.empty()
                               ? add_res.error
                               : ("git worktree add failed: " + trim_copy(add_res.output));
            if (fs::exists(worktrees_root, ec) && fs::is_empty(worktrees_root, ec)) {
                fs::remove(worktrees_root, ec);
            }
            if (fs::exists(mako_root, ec) && fs::is_empty(mako_root, ec)) {
                fs::remove(mako_root, ec);
            }
            return finish();
        }
        worktree_created = true;
    }

    // 3. Instantiate isolated child AgentEngine pointed at the worktree dir & run turn.
    // P1-H1: NEVER silently promote AskWrites -> AutoWorktree or Manual -> Auto!
    HarnessConfig child_cfg = base_cfg;
    child_cfg.workspace_dir   = wt_path.string();
    child_cfg.max_tool_rounds = task.max_tool_rounds > 0 ? task.max_tool_rounds : 12;

    const bool has_approval_cb = static_cast<bool>(child_cb.on_approval_request);
    if (!has_approval_cb &&
        child_cfg.execution_mode == AgentExecutionMode::Manual &&
        child_cfg.safety_mode == SafetyMode::AutoWorktree) {
        child_cfg.safety_mode = SafetyMode::AskWrites;
    }

    // Never weaken caller's security_mode; tighten Standard by default unless explicitly opted in.
    if (!task.allow_unrestricted_shell && child_cfg.security_mode == SecurityMode::Standard) {
        if (has_approval_cb && child_cfg.execution_mode == AgentExecutionMode::Manual) {
            // SafeMode routes every mutation and shell command through on_approval_request (no session skip).
            child_cfg.security_mode = SecurityMode::SafeMode;
        } else {
            // Restricted blocks all shell/exec tools unconditionally (even in Auto mode) while
            // still allowing worktree-confined file edits when SafetyMode/AgentExecutionMode allow.
            child_cfg.security_mode = SecurityMode::Restricted;
        }
    }

    {
        AgentEngine child_engine(child_cfg, std::move(provider));
        auto turn_res = child_engine.run_turn(
            task.prompt, child_cb, child_cfg.max_tool_rounds, /*preview_edits=*/false);

        result.ok               = turn_res.ok;
        result.assistant_output = !turn_res.assistant_text.empty()
                                      ? turn_res.assistant_text
                                      : turn_res.full_assistant_text;
        result.error            = turn_res.error;
        result.tool_calls       = static_cast<int>(turn_res.tool_calls_executed);
    }

    // 4. Capture `git -C <wt> diff --stat` and `git -C <wt> status --short`
    {
        auto diff_res   = run_git_scrubbed({"-C", wt_path.string(), "diff", "--stat"}, 15000);
        auto status_res = run_git_scrubbed({"-C", wt_path.string(), "status", "--short"}, 15000);

        const std::string diff_stat = (diff_res.exit_code == 0) ? trim_copy(diff_res.output) : std::string{};
        const std::string status_short =
            (status_res.exit_code == 0)
                ? filter_runtime_status_lines(status_res.output, child_cfg.harness_dir)
                : std::string{};

        if (!diff_stat.empty() && !status_short.empty()) {
            result.git_diff_stat = diff_stat + "\n" + status_short;
        } else if (!diff_stat.empty()) {
            result.git_diff_stat = diff_stat;
        } else {
            result.git_diff_stat = status_short;
        }
    }

    // 5. P1-H2: BEFORE removing temporary worktree, capture full binary-safe unified diff
    //    (including untracked new user files) and save atomically to .mako/artifacts/subagent_<id>.patch (0600).
    if (worktree_created && !task.keep_worktree) {
        auto z_status = run_git_scrubbed({"-C", wt_path.string(), "status", "--porcelain", "-z", "-uall"}, 15000);
        if (z_status.exit_code == 0 && !z_status.output.empty()) {
            auto untracked = extract_untracked_user_files(z_status.output, child_cfg.harness_dir);
            if (!untracked.empty()) {
                // Stage untracked user files inside the temporary worktree (about to be removed)
                // in chunks so `git diff --binary <base_ref>` includes all newly created files.
                constexpr size_t kChunkSize = 64u;
                for (size_t i = 0; i < untracked.size(); i += kChunkSize) {
                    std::vector<std::string> add_args = {"-C", wt_path.string(), "add", "--"};
                    const size_t end = std::min(untracked.size(), i + kChunkSize);
                    for (size_t j = i; j < end; ++j) {
                        add_args.push_back(untracked[j]);
                    }
                    (void)run_git_scrubbed(add_args, 15000);
                }
            }
        }

        const std::string h_prefix = child_cfg.harness_dir.empty() ? ".harness" : child_cfg.harness_dir;
        std::vector<std::string> patch_args = {
            "-C", wt_path.string(), "diff", "--binary", base_ref, "--", ".",
            ":(exclude).mako", ":(exclude).harness"
        };
        if (!h_prefix.empty() && h_prefix != ".harness" && h_prefix != ".mako" &&
            h_prefix.front() != '/' && h_prefix.find("..") == std::string::npos) {
            patch_args.push_back(":(exclude)" + h_prefix);
        }

        auto patch_res = run_git_scrubbed(patch_args, 30000, 8u * 1024u * 1024u);
        if (patch_res.exit_code == 0 && !patch_res.output.empty()) {
            std::lock_guard<std::mutex> lock(git_worktree_mutex());
            std::string saved_path;
            if (save_subagent_patch_atomic(repo_dir, safe_id, patch_res.output, saved_path)) {
                result.patch_path = std::move(saved_path);
            }
        }

        // 6. Clean up detached worktree cleanly
        std::lock_guard<std::mutex> lock(git_worktree_mutex());
        cleanup_worktree_locked(repo_dir, wt_path, worktrees_root, mako_root);
    }

    return finish();
}

std::vector<SubagentResult> WorktreeSubagentRunner::run_parallel(
    const std::vector<SubagentTask>& tasks,
    const HarnessConfig& base_cfg,
    const ProviderFactory& provider_factory,
    size_t max_concurrency) {
    std::vector<SubagentResult> results(tasks.size());
    if (tasks.empty()) return results;

    const size_t clamped = std::clamp<size_t>(max_concurrency, 1u, kMaxParallelSubagents);
    const size_t workers = std::min<size_t>(clamped, tasks.size());

    std::atomic<size_t> next_idx{0};
    std::vector<std::future<void>> futures;
    futures.reserve(workers);

    for (size_t w = 0; w < workers; ++w) {
        futures.push_back(std::async(std::launch::async, [&]() {
            while (true) {
                const size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= tasks.size()) break;
                std::shared_ptr<LlmProvider> prov =
                    provider_factory ? provider_factory(tasks[idx]) : nullptr;
                results[idx] = run(tasks[idx], base_cfg, std::move(prov));
            }
        }));
    }

    for (auto& fut : futures) {
        fut.get();
    }
    return results;
}

std::vector<SubagentResult> WorktreeSubagentRunner::run_parallel(
    const std::vector<SubagentTask>& tasks,
    const HarnessConfig& base_cfg,
    std::shared_ptr<LlmProvider> shared_provider,
    size_t max_concurrency) {
    return run_parallel(
        tasks, base_cfg,
        [shared_provider = std::move(shared_provider)](const SubagentTask&) {
            return shared_provider;
        },
        max_concurrency);
}

} // namespace wh
