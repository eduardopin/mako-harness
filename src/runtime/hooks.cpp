#include "harness/hooks.hpp"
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
#include <set>
#include <sys/stat.h>
#include <sys/types.h>
#ifndef _WIN32
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <process.h>
#endif

namespace wh {

namespace {

std::string trim_hook_str(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool constant_time_eq(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

std::string generate_defer_ask_id() {
    static std::atomic<uint64_t> s_counter{1};
    uint64_t n = s_counter.fetch_add(1, std::memory_order_relaxed);
    uint64_t t = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
#ifdef _WIN32
    const auto pid_val = static_cast<long>(::_getpid());
#else
    const auto pid_val = static_cast<long>(::getpid());
#endif
    std::string seed = std::to_string(pid_val) + ":" + std::to_string(t) + ":" + std::to_string(n);
    return "ask_" + Sha256::hash_hex(seed, 16);
}

// Shell-like tokenizer (handles single quotes, double quotes, backslash escapes).
std::vector<std::string> tokenize_command_line(const std::string& cmd) {
    std::vector<std::string> tokens;
    std::string cur;
    bool in_single = false;
    bool in_double = false;
    bool has_tok   = false;

    for (size_t i = 0; i < cmd.size(); ++i) {
        char c = cmd[i];
        if (in_single) {
            if (c == '\'') {
                in_single = false;
            } else {
                cur.push_back(c);
            }
            continue;
        }
        if (in_double) {
            if (c == '"') {
                in_double = false;
            } else if (c == '\\' && i + 1 < cmd.size()) {
                cur.push_back(cmd[++i]);
            } else {
                cur.push_back(c);
            }
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (has_tok) {
                tokens.push_back(std::move(cur));
                cur.clear();
                has_tok = false;
            }
            continue;
        }
        if (c == '\'') {
            in_single = true;
            has_tok = true;
            continue;
        }
        if (c == '"') {
            in_double = true;
            has_tok = true;
            continue;
        }
        if (c == '\\' && i + 1 < cmd.size()) {
            cur.push_back(cmd[++i]);
            has_tok = true;
            continue;
        }
        // Stop splitting on shell command separators by pushing current token and separator.
        if (c == ';' || c == '|' || c == '&') {
            if (has_tok) {
                tokens.push_back(std::move(cur));
                cur.clear();
                has_tok = false;
            }
            continue;
        }
        cur.push_back(c);
        has_tok = true;
    }
    if (has_tok) {
        tokens.push_back(std::move(cur));
    }
    return tokens;
}

bool is_env_assignment_token(const std::string& tok) {
    size_t eq = tok.find('=');
    if (eq == std::string::npos || eq == 0) return false;
    for (size_t i = 0; i < eq; ++i) {
        unsigned char c = static_cast<unsigned char>(tok[i]);
        if (!(std::isalnum(c) || c == '_')) return false;
    }
    return true;
}

bool is_interpreter_basename(const std::string& tok) {
    namespace fs = std::filesystem;
    std::string base = fs::path(tok).filename().string();
    return base == "env" || base == "sh" || base == "bash" || base == "dash" ||
           base == "zsh" || base == "ksh" || base == "python" || base == "python3" ||
           base == "node" || base == "nodejs" || base == "perl" || base == "ruby" ||
           base == "awk" || base == "gawk";
}

bool is_system_binary_path(const std::string& p) {
    return p.rfind("/bin/", 0) == 0 ||
           p.rfind("/usr/bin/", 0) == 0 ||
           p.rfind("/sbin/", 0) == 0 ||
           p.rfind("/usr/sbin/", 0) == 0 ||
           p.rfind("/usr/local/bin/", 0) == 0;
}

bool has_shell_metacharacters(const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == ';' || c == '|' || c == '&' || c == '`' ||
            c == '<' || c == '>' || c == '\n' || c == '\r' || c == '\0') {
            return true;
        }
        if (c == '$' && i + 1 < s.size() && (s[i + 1] == '(' || s[i + 1] == '{')) {
            return true;
        }
    }
    return false;
}

bool is_direct_interpreter_binary(const std::string& path) {
    if (!is_system_binary_path(path)) return false;
    namespace fs = std::filesystem;
    const std::string base = fs::path(path).filename().string();
    return base == "sh" || base == "bash" || base == "dash" ||
           base == "python" || base == "python3" || base == "node" ||
           base == "perl" || base == "ruby";
}

bool has_symlink_in_workspace_rel_chain(const std::filesystem::path& ws_canon,
                                        const std::filesystem::path& target_abs) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path rel = target_abs.lexically_relative(ws_canon);
    if (rel.empty()) return true;
    fs::path cur = ws_canon;
    for (const auto& part : rel) {
        if (part.empty() || part == ".") continue;
        if (part == "..") return true;
        cur /= part;
#ifdef _WIN32
        std::error_code sec;
        auto st = fs::symlink_status(cur, sec);
        if (sec || !fs::exists(st)) return true;
        if (fs::is_symlink(st)) return true;
#else
        struct stat st{};
        if (::lstat(cur.c_str(), &st) != 0) return true;
        if (S_ISLNK(st.st_mode)) return true;
#endif
    }
    return false;
}

struct ResolvedRepoHookTarget {
    std::string              script_canon_path;
    bool                     uses_interpreter = false;
    std::vector<std::string> extra_args;
};

bool resolve_direct_repo_hook_target(const HookDefinition& def,
                                     ResolvedRepoHookTarget& out,
                                     std::string& out_reason) {
    namespace fs = std::filesystem;
    out = ResolvedRepoHookTarget{};
    out_reason.clear();

    if (def.workspace_dir.empty()) {
        out_reason = "Repo-local hook requires a valid workspace_dir";
        return false;
    }

    std::string raw_target;
    if (def.args.empty()) {
        if (has_shell_metacharacters(def.command)) {
            out_reason = "Repo-local hook rejected: shell metacharacters/chaining not allowed (" + def.command + ")";
            return false;
        }
        const auto tokens = tokenize_command_line(def.command);
        if (tokens.size() != 1) {
            out_reason = "Repo-local hook rejected: shell indirection/wrappers not allowed; require direct executable path (" +
                         def.command + ")";
            return false;
        }
        raw_target = tokens[0];
        if (raw_target.empty() || raw_target[0] == '-' || is_env_assignment_token(raw_target)) {
            out_reason = "Repo-local hook rejected: invalid executable path (" + def.command + ")";
            return false;
        }
    } else {
        if (has_shell_metacharacters(def.command)) {
            out_reason = "Repo-local hook rejected: shell metacharacters in command";
            return false;
        }
        for (const auto& a : def.args) {
            if (has_shell_metacharacters(a) || a == "-c" || a == "-lc" ||
                a == "-ec" || a == "-ce" || a == "-e") {
                out_reason = "Repo-local hook rejected: shell indirection/flag not allowed (" + a + ")";
                return false;
            }
        }
        if (is_direct_interpreter_binary(def.command)) {
            if (def.args.empty() || def.args[0].empty() || def.args[0][0] == '-') {
                out_reason = "Repo-local hook rejected: interpreter must invoke a direct workspace script path";
                return false;
            }
            out.uses_interpreter = true;
            raw_target = def.args[0];
            for (size_t i = 1; i < def.args.size(); ++i) {
                out.extra_args.push_back(def.args[i]);
            }
        } else {
            raw_target = def.command;
            out.extra_args = def.args;
        }
    }

    if (!SafetyPolicy::is_path_within_workspace(def.workspace_dir, raw_target)) {
        out_reason = "Repo-local hook rejected: path must be a regular file inside workspace (" + raw_target + ")";
        return false;
    }

    std::error_code ec;
    fs::path ws_abs = fs::absolute(fs::path(def.workspace_dir), ec);
    if (ec) {
        out_reason = "Repo-local hook rejected: cannot resolve workspace path";
        return false;
    }
    fs::path ws_canon = fs::weakly_canonical(ws_abs, ec);
    if (ec) {
        out_reason = "Repo-local hook rejected: cannot canonicalize workspace path";
        return false;
    }
    ws_canon = ws_canon.lexically_normal();

    fs::path raw_p(raw_target);
    fs::path abs_target = (raw_p.is_absolute() ? raw_p : (ws_canon / raw_p)).lexically_normal();

    if (has_symlink_in_workspace_rel_chain(ws_canon, abs_target)) {
        out_reason = "Repo-local hook rejected: symlink or non-existent path not allowed (" + raw_target + ")";
        return false;
    }

#ifdef _WIN32
    {
        std::error_code sec;
        auto st = fs::symlink_status(abs_target, sec);
        if (sec || fs::is_symlink(st) || !fs::is_regular_file(st)) {
            out_reason = "Repo-local hook rejected: target must be a regular non-symlink file (" + raw_target + ")";
            return false;
        }
    }
#else
    struct stat st{};
    if (::lstat(abs_target.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
        out_reason = "Repo-local hook rejected: target must be a regular non-symlink file (" + raw_target + ")";
        return false;
    }
#endif

    fs::path canon_target = fs::weakly_canonical(abs_target, ec);
    out.script_canon_path = ec ? abs_target.string() : canon_target.string();
    return true;
}

bool read_regular_file_nofollow(const std::string& path,
                                std::string& out_bytes,
                                std::string& out_err) {
    out_bytes.clear();
    out_err.clear();
#ifdef _WIN32
    namespace fs = std::filesystem;
    std::error_code ec;
    auto st = fs::symlink_status(fs::path(path), ec);
    if (ec || fs::is_symlink(st) || !fs::is_regular_file(st)) {
        out_err = "Hook script is not a regular file";
        return false;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        out_err = "Failed to open hook script";
        return false;
    }
    out_bytes.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    return true;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        out_err = "Failed to open hook script (O_NOFOLLOW): " + std::string(std::strerror(errno));
        return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        out_err = "Hook script is not a regular file";
        return false;
    }
    constexpr off_t kMaxHookBytes = 8 * 1024 * 1024;
    if (st.st_size < 0 || st.st_size > kMaxHookBytes) {
        ::close(fd);
        out_err = "Hook script exceeds maximum allowed size (8 MiB)";
        return false;
    }
    out_bytes.reserve(static_cast<size_t>(st.st_size));
    char buf[16384];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            if (out_bytes.size() + static_cast<size_t>(n) > static_cast<size_t>(kMaxHookBytes)) {
                ::close(fd);
                out_err = "Hook script grew beyond maximum allowed size";
                return false;
            }
            out_bytes.append(buf, static_cast<size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            out_err = "Failed reading hook script: " + std::string(std::strerror(errno));
            ::close(fd);
            return false;
        }
    }
    ::close(fd);
    return true;
#endif
}

std::string compute_hook_sha256_from_bytes(const HookDefinition& def,
                                           const std::string& canon_script_path,
                                           const std::string& script_bytes) {
    Sha256 h;
    h.update("mako-hook-v1\n");
    h.update("event:");
    h.update(def.event);
    h.update("\n");
    h.update("command:");
    h.update(def.command);
    h.update("\n");
    for (size_t i = 0; i < def.args.size(); ++i) {
        h.update("arg[");
        h.update(std::to_string(i));
        h.update("]:");
        h.update(def.args[i]);
        h.update("\n");
    }
    h.update("script:");
    h.update(canon_script_path);
    h.update("\n");
    h.update("script_len:");
    h.update(std::to_string(script_bytes.size()));
    h.update("\n");
    if (!script_bytes.empty()) {
        h.update(script_bytes.data(), script_bytes.size());
    }
    h.update("\n");
    return to_lower_ascii(Sha256::hex(h.finalize()));
}

class PrivateHookSnapshot {
    std::string dir_path_;
    std::string file_path_;

public:
    PrivateHookSnapshot() = default;
    ~PrivateHookSnapshot() { cleanup(); }
    PrivateHookSnapshot(const PrivateHookSnapshot&) = delete;
    PrivateHookSnapshot& operator=(const PrivateHookSnapshot&) = delete;

    bool create(const std::string& bytes, std::string& out_err) {
        cleanup();
#ifdef _WIN32
        namespace fs = std::filesystem;
        static std::atomic<uint64_t> seq{0};
        std::error_code ec;
        fs::path base = fs::temp_directory_path(ec);
        if (ec || base.empty()) base = ".";
        fs::path d = base / ("mako_hook_" + std::to_string(::_getpid()) + "_" +
                             std::to_string(seq.fetch_add(1, std::memory_order_relaxed) + 1));
        fs::create_directories(d, ec);
        if (ec) {
            out_err = "Failed to create private hook dir: " + ec.message();
            return false;
        }
        dir_path_ = d.string();
        file_path_ = (d / "hook").string();
        std::ofstream ofs(file_path_, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            out_err = "Failed to create verified hook snapshot";
            cleanup();
            return false;
        }
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        ofs.flush();
        if (!ofs.good()) {
            out_err = "Failed writing verified hook snapshot";
            cleanup();
            return false;
        }
        return true;
#else
        std::string tmpl = "/tmp/mako_hook_XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        char* created = ::mkdtemp(buf.data());
        if (!created) {
            out_err = "Failed to create private hook dir: " + std::string(std::strerror(errno));
            return false;
        }
        dir_path_ = created;
        (void)::chmod(dir_path_.c_str(), 0700);
        file_path_ = dir_path_ + "/hook";

        const int fd = ::open(file_path_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0700);
        if (fd < 0) {
            out_err = "Failed to create verified hook snapshot: " + std::string(std::strerror(errno));
            cleanup();
            return false;
        }
        size_t written = 0;
        while (written < bytes.size()) {
            const ssize_t n = ::write(fd, bytes.data() + written, bytes.size() - written);
            if (n < 0) {
                if (errno == EINTR) continue;
                out_err = "Failed writing verified hook snapshot: " + std::string(std::strerror(errno));
                ::close(fd);
                cleanup();
                return false;
            }
            written += static_cast<size_t>(n);
        }
        if (::close(fd) != 0) {
            out_err = "Failed closing verified hook snapshot: " + std::string(std::strerror(errno));
            cleanup();
            return false;
        }
        if (::chmod(file_path_.c_str(), 0500) != 0) {
            out_err = "Failed setting 0500 on verified hook snapshot: " + std::string(std::strerror(errno));
            cleanup();
            return false;
        }
        return true;
#endif
    }

    const std::string& path() const { return file_path_; }

    void cleanup() {
        if (!file_path_.empty()) {
            ::unlink(file_path_.c_str());
            file_path_.clear();
        }
        if (!dir_path_.empty()) {
            ::rmdir(dir_path_.c_str());
            dir_path_.clear();
        }
    }
};

std::vector<std::string> resolve_local_script_paths(const HookDefinition& def) {
    namespace fs = std::filesystem;
    std::vector<std::string> tokens = tokenize_command_line(def.command);
    for (const auto& a : def.args) {
        tokens.push_back(a);
    }

    std::set<std::string> found;
    std::error_code ec;

    auto try_add_candidate = [&](const std::string& tok) {
        if (tok.empty() || tok[0] == '-' || is_env_assignment_token(tok)) return;
        if (is_interpreter_basename(tok) && tok.find('/') == std::string::npos) return;

        if (!def.workspace_dir.empty()) {
            fs::path p(tok);
            fs::path resolved = p.is_absolute() ? p : (fs::path(def.workspace_dir) / p);
            if (fs::is_regular_file(resolved, ec) && !ec &&
                SafetyPolicy::is_path_within_workspace(def.workspace_dir, resolved.string())) {
                fs::path canon = fs::weakly_canonical(resolved, ec);
                if (!ec) {
                    found.insert(canon.string());
                } else {
                    found.insert(resolved.lexically_normal().string());
                }
            }
        } else if (tok.find('/') != std::string::npos) {
            fs::path p(tok);
            if (fs::is_regular_file(p, ec) && !ec) {
                fs::path canon = fs::weakly_canonical(p, ec);
                std::string s = ec ? p.lexically_normal().string() : canon.string();
                if (!is_system_binary_path(s)) {
                    found.insert(s);
                }
            }
        }
    };

    for (const auto& tok : tokens) {
        try_add_candidate(tok);
    }

    return std::vector<std::string>(found.begin(), found.end());
}

bool parse_hook_json_response(const std::string& trimmed, Json& out) {
    if (trimmed.empty()) return false;
    if (Json::try_parse(trimmed, out) && out.is_object()) {
        return true;
    }
    // Fallback: inspect last non-empty line in case the hook emitted diagnostic output before JSON.
    size_t end = trimmed.size();
    while (end > 0) {
        size_t nl = trimmed.rfind('\n', end - 1);
        std::string line = (nl == std::string::npos)
                               ? trimmed.substr(0, end)
                               : trimmed.substr(nl + 1, end - nl - 1);
        line = trim_hook_str(line);
        if (!line.empty()) {
            if (Json::try_parse(line, out) && out.is_object()) {
                return true;
            }
            break;
        }
        if (nl == std::string::npos) break;
        end = nl;
    }
    return false;
}

HookOutcome parse_hook_exec_result(const detail::ExecResult& exec_res) {
    if (!exec_res.spawn_error.empty()) {
        return {HookAction::Block, "Hook spawn error: " + exec_res.spawn_error, 127};
    }
    if (exec_res.timed_out) {
        return {HookAction::Block, "Hook timed out", 124};
    }

    std::string trimmed = trim_hook_str(exec_res.output);
    std::string reason = trimmed;
    std::string decision_str;
    std::string ask_id;

    Json parsed;
    if (parse_hook_json_response(trimmed, parsed)) {
        if (parsed.get("reason").is_string() && !parsed.get("reason").as_str().empty()) {
            reason = parsed.get("reason").as_str();
        }
        if (parsed.get("decision").is_string()) {
            decision_str = to_lower_ascii(trim_hook_str(parsed.get("decision").as_str()));
        }
        if (parsed.get("ask_id").is_string()) {
            ask_id = trim_hook_str(parsed.get("ask_id").as_str());
        }
    }

    if (decision_str == "defer") {
        HookOutcome out;
        out.action    = HookDecision::Defer;
        out.reason    = reason.empty() ? "Deferred by hook for out-of-band approval" : reason;
        out.exit_code = exec_res.exit_code;
        out.ask_id    = ask_id.empty() ? generate_defer_ask_id() : ask_id;
        return out;
    }
    if (decision_str == "block" || decision_str == "deny") {
        HookOutcome out;
        out.action    = HookDecision::Block;
        out.reason    = reason.empty() ? "Blocked by hook" : reason;
        out.exit_code = (exec_res.exit_code != 0) ? exec_res.exit_code : 2;
        return out;
    }
    if (decision_str == "ask") {
        HookOutcome out;
        out.action    = HookDecision::Ask;
        out.reason    = reason.empty() ? "Approval required by hook" : reason;
        out.exit_code = exec_res.exit_code;
        out.ask_id    = ask_id;
        return out;
    }

    if (exec_res.exit_code == 0) {
        return {HookAction::Allow, reason, 0};
    }
    if (exec_res.exit_code == 2) {
        return {HookAction::Block, reason.empty() ? "Blocked by hook (exit 2)" : reason, 2};
    }
    return {HookAction::Block,
            reason.empty() ? ("Hook exited with code " + std::to_string(exec_res.exit_code)) : reason,
            exec_res.exit_code};
}

} // namespace

namespace detail {

int64_t hook_steady_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// Thread-safe write to a pipe without risking process termination from SIGPIPE.
ssize_t write_pipe_nosigpipe(int fd, const void* buf, size_t len) {
#ifdef _WIN32
    (void)fd; (void)buf; (void)len;
    return -1;
#else
    sigset_t mask, old_mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGPIPE);
    bool masked = (::pthread_sigmask(SIG_BLOCK, &mask, &old_mask) == 0);
    bool was_blocked = masked && (sigismember(&old_mask, SIGPIPE) == 1);

    ssize_t n = ::write(fd, buf, len);
    int saved_errno = errno;

    if (masked && !was_blocked) {
        struct timespec zero_ts{0, 0};
        ::sigtimedwait(&mask, nullptr, &zero_ts);
        ::pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
    }
    errno = saved_errno;
    return n;
#endif
}

ExecResult run_process_with_stdin(const std::vector<std::string>& argv_vec,
                                  const std::string& stdin_data,
                                  int timeout_ms,
                                  const std::string& cwd) {
    ExecResult res;
    if (argv_vec.empty()) {
        res.spawn_error = "empty argv";
        return res;
    }
#ifdef _WIN32
    std::vector<std::string> args;
    if (argv_vec.size() > 1) {
        args.assign(argv_vec.begin() + 1, argv_vec.end());
    }
    auto pres = wh::run_process_isolated(
        argv_vec[0], args, cwd, {}, {}, stdin_data, nullptr,
        timeout_ms > 0 ? timeout_ms : 10000);
    if (pres.spawn_failed) {
        res.spawn_error = pres.error;
        return res;
    }
    res.exit_code = pres.exit_code;
    res.timed_out = pres.timed_out;
    res.output = pres.stdout_data + pres.stderr_data;
    return res;
#else
    int in_pipe[2]  = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (::pipe(in_pipe) != 0) {
        res.spawn_error = std::string("pipe(stdin) failed: ") + std::strerror(errno);
        return res;
    }
    if (::pipe(out_pipe) != 0) {
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        res.spawn_error = std::string("pipe(stdout) failed: ") + std::strerror(errno);
        return res;
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        res.spawn_error = std::string("fork failed: ") + std::strerror(errno);
        ::close(in_pipe[0]); ::close(in_pipe[1]);
        ::close(out_pipe[0]); ::close(out_pipe[1]);
        return res;
    }

    if (pid == 0) {
        if (!cwd.empty()) {
            if (::chdir(cwd.c_str()) != 0) _exit(127);
        }
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(out_pipe[1], STDERR_FILENO);
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);

        std::vector<char*> cargv;
        cargv.reserve(argv_vec.size() + 1);
        for (const auto& a : argv_vec) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);

        ::execvp(cargv[0], cargv.data());
        _exit(127);
    }

    // Parent
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);

    int in_fd  = in_pipe[1];
    int out_fd = out_pipe[0];
    ::fcntl(in_fd, F_SETFL, ::fcntl(in_fd, F_GETFL, 0) | O_NONBLOCK);
    ::fcntl(out_fd, F_SETFL, ::fcntl(out_fd, F_GETFL, 0) | O_NONBLOCK);

    size_t written = 0;
    if (stdin_data.empty()) {
        ::close(in_fd);
        in_fd = -1;
    }

    int64_t deadline = hook_steady_ms() + (timeout_ms > 0 ? timeout_ms : 10000);
    char buf[4096];
    constexpr size_t kMaxCapture = 2 * 1024 * 1024;

    while (in_fd >= 0 || out_fd >= 0) {
        int64_t rem = deadline - hook_steady_ms();
        if (rem <= 0) {
            res.timed_out = true;
            break;
        }
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        int in_idx = -1, out_idx = -1;
        if (in_fd >= 0) {
            in_idx = static_cast<int>(nfds);
            pfds[nfds].fd = in_fd;
            pfds[nfds].events = POLLOUT;
            pfds[nfds].revents = 0;
            ++nfds;
        }
        if (out_fd >= 0) {
            out_idx = static_cast<int>(nfds);
            pfds[nfds].fd = out_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            ++nfds;
        }

        int wait_ms = rem > 5000 ? 5000 : static_cast<int>(rem);
        int prc = ::poll(pfds, nfds, wait_ms);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (prc == 0) continue;

        if (in_idx >= 0 && (pfds[in_idx].revents & (POLLOUT | POLLERR | POLLHUP))) {
            ssize_t n = write_pipe_nosigpipe(in_fd, stdin_data.data() + written, stdin_data.size() - written);
            if (n > 0) {
                written += static_cast<size_t>(n);
                if (written >= stdin_data.size()) {
                    ::close(in_fd);
                    in_fd = -1;
                }
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                // Retry on next poll.
            } else {
                ::close(in_fd);
                in_fd = -1;
            }
        }

        if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = ::read(out_fd, buf, sizeof(buf));
            if (n > 0) {
                if (res.output.size() < kMaxCapture) {
                    size_t take = std::min(static_cast<size_t>(n), kMaxCapture - res.output.size());
                    res.output.append(buf, take);
                }
            } else if (n == 0) {
                ::close(out_fd);
                out_fd = -1;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                ::close(out_fd);
                out_fd = -1;
            }
        }
    }

    if (in_fd >= 0) ::close(in_fd);
    if (out_fd >= 0) ::close(out_fd);

    if (res.timed_out) {
        ::kill(pid, SIGKILL);
    }

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) break;
    }

    if (res.timed_out) {
        res.exit_code = 124;
    } else if (WIFEXITED(status)) {
        res.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        res.exit_code = 128 + WTERMSIG(status);
    } else {
        res.exit_code = 1;
    }
    return res;
#endif
}

} // namespace detail

bool SafetyPolicy::is_read_only_tool(const std::string& tool_name) {
    return tool_name == "read_file" ||
           tool_name == "list_files" ||
           tool_name == "grep_search" ||
           tool_name == "read_artifact" ||
           tool_name == "git_status" ||
           tool_name == "git_diff" ||
           tool_name == "find_files";
}

bool SafetyPolicy::is_path_within_workspace(const std::string& workspace, const std::string& target) {
    if (workspace.empty() || target.empty()) return false;
    if (target.find('\0') != std::string::npos || workspace.find('\0') != std::string::npos) {
        return false;
    }
    namespace fs = std::filesystem;
    std::error_code ec;

    fs::path ws_abs = fs::absolute(fs::path(workspace), ec);
    if (ec) return false;
    fs::path ws_canon = fs::weakly_canonical(ws_abs, ec);
    if (ec) return false;
    ws_canon = ws_canon.lexically_normal();

    fs::path tgt_raw(target);
    fs::path tgt_combined = tgt_raw.is_absolute() ? tgt_raw : (ws_canon / tgt_raw);
    fs::path tgt_canon = fs::weakly_canonical(tgt_combined, ec);
    if (ec) return false;
    tgt_canon = tgt_canon.lexically_normal();

    auto strip_trailing = [](const fs::path& p) {
        std::vector<std::string> parts;
        for (const auto& comp : p) {
            std::string s = comp.string();
            if (s.empty() || s == ".") continue;
            parts.push_back(std::move(s));
        }
        return parts;
    };

    auto ws_parts  = strip_trailing(ws_canon);
    auto tgt_parts = strip_trailing(tgt_canon);
    if (ws_parts.empty() || tgt_parts.size() < ws_parts.size()) return false;
    for (size_t i = 0; i < ws_parts.size(); ++i) {
        if (tgt_parts[i] != ws_parts[i]) return false;
    }
    return true;
}

HookOutcome SafetyPolicy::check_tool(const std::string& tool_name, const std::string& target_path) const {
    if (!target_path.empty()) {
        bool allowed_path = is_path_within_workspace(workspace_dir_, target_path);
        if (!allowed_path && is_read_only_tool(tool_name)) {
            for (const auto& root : allowed_read_roots_) {
                std::filesystem::path resolved_root =
                    std::filesystem::path(root).is_absolute()
                        ? std::filesystem::path(root)
                        : (std::filesystem::path(workspace_dir_) / root);
                if (is_path_within_workspace(resolved_root.string(), target_path)) {
                    allowed_path = true;
                    break;
                }
            }
        }
        if (!allowed_path) {
            return {HookAction::Block, "Path outside allowed workspace: " + target_path, 2};
        }
    }

    if (!is_write_or_exec_tool(tool_name)) {
        return {HookAction::Allow, "", 0};
    }

    switch (mode_) {
        case SafetyMode::ReadOnly:
            return {HookAction::Block, "Tool blocked in read-only safety mode: " + tool_name, 2};
        case SafetyMode::AskWrites:
            return {HookAction::Ask, "User approval required for tool: " + tool_name, 0};
        case SafetyMode::AutoWorktree:
            return {HookAction::Allow, "Allowed in AutoWorktree mode", 0};
    }
    return {HookAction::Block, "Unknown safety mode", 2};
}

std::string TrustedHookStore::default_store_path() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return (std::filesystem::path(xdg) / "mako" / "trusted_hooks.json").string();
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return (std::filesystem::path(home) / ".config" / "mako" / "trusted_hooks.json").string();
    }
    return ".mako/trusted_hooks.json";
}

std::string TrustedHookStore::canonical_hook_key(const HookDefinition& def) {
    std::string ws_part;
    if (def.origin == HookOrigin::RepoLocal && !def.workspace_dir.empty()) {
        std::error_code ec;
        std::filesystem::path canon = std::filesystem::weakly_canonical(
            std::filesystem::absolute(def.workspace_dir, ec), ec);
        ws_part = (ec ? def.workspace_dir : canon.lexically_normal().string()) + "::";
    }
    if (!def.id.empty()) {
        return def.event + "::" + ws_part + def.id;
    }
    std::string body = def.command;
    for (const auto& a : def.args) {
        body.push_back('\x1f');
        body += a;
    }
    return def.event + "::" + ws_part + body;
}

std::string TrustedHookStore::compute_file_sha256(const std::string& file_path, bool* ok) {
    if (ok) *ok = false;
    std::ifstream ifs(file_path, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) return "";
    Sha256 h;
    char buf[16384];
    while (ifs.good()) {
        ifs.read(buf, sizeof(buf));
        std::streamsize n = ifs.gcount();
        if (n > 0) {
            h.update(buf, static_cast<size_t>(n));
        }
    }
    if (!ifs.eof() && ifs.fail()) {
        return "";
    }
    if (ok) *ok = true;
    return Sha256::hex(h.finalize());
}

std::string TrustedHookStore::compute_hook_sha256(const HookDefinition& def,
                                                  std::string* out_script_path) {
    if (out_script_path) out_script_path->clear();
    Sha256 h;
    h.update("mako-hook-v1\n");
    h.update("event:");
    h.update(def.event);
    h.update("\n");
    h.update("command:");
    h.update(def.command);
    h.update("\n");
    for (size_t i = 0; i < def.args.size(); ++i) {
        h.update("arg[");
        h.update(std::to_string(i));
        h.update("]:");
        h.update(def.args[i]);
        h.update("\n");
    }

    const auto scripts = resolve_local_script_paths(def);
    if (!scripts.empty() && out_script_path) {
        *out_script_path = scripts.front();
    }
    for (const auto& sp : scripts) {
        h.update("script:");
        h.update(sp);
        h.update("\n");
        std::ifstream ifs(sp, std::ios::in | std::ios::binary);
        if (ifs.is_open()) {
            std::string content((std::istreambuf_iterator<char>(ifs)),
                                std::istreambuf_iterator<char>());
            h.update("script_len:");
            h.update(std::to_string(content.size()));
            h.update("\n");
            if (!content.empty()) {
                h.update(content.data(), content.size());
            }
            h.update("\n");
        } else {
            h.update("script_unreadable\n");
        }
    }
    return Sha256::hex(h.finalize());
}

bool TrustedHookStore::load(std::string* err) {
    if (err) err->clear();
    pinned_hashes_.clear();

    const std::string path = store_path_.empty() ? default_store_path() : store_path_;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return true; // Clean empty store when file does not yet exist.
    }

    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) {
        if (err) *err = "Failed to open trusted_hooks store: " + path;
        return false;
    }
    std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (trim_hook_str(raw).empty()) {
        return true;
    }

    Json root;
    if (!Json::try_parse(raw, root) || !root.is_object()) {
        if (err) *err = "Invalid JSON in trusted_hooks store: " + path;
        return false;
    }

    const Json& entries = root.has("entries") ? root.get("entries") : root;
    if (!entries.is_object()) {
        if (err) *err = "Invalid 'entries' field in trusted_hooks store: " + path;
        return false;
    }
    for (const auto& [k, v] : entries.as_obj()) {
        std::string sha;
        if (v.is_string()) {
            sha = v.as_str();
        } else if (v.is_object() && v.get("sha256").is_string()) {
            sha = v.get("sha256").as_str();
        }
        sha = to_lower_ascii(trim_hook_str(sha));
        if (!sha.empty()) {
            pinned_hashes_[k] = sha;
        }
    }
    return true;
}

bool TrustedHookStore::save(std::string* err) const {
    if (err) err->clear();
    const std::string path = store_path_.empty() ? default_store_path() : store_path_;
    std::filesystem::path p(path);
    std::filesystem::path parent = p.parent_path();
    std::error_code ec;
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            if (err) *err = "Failed to create trusted_hooks directory: " + ec.message();
            return false;
        }
    }

    Json root = Json::object();
    root["version"] = 1;
    Json entries = Json::object();
    for (const auto& [k, sha] : pinned_hashes_) {
        Json item = Json::object();
        item["sha256"] = sha;
        entries[k] = std::move(item);
    }
    root["entries"] = std::move(entries);
    const std::string data = root.dump() + "\n";

#ifdef _WIN32
    const std::string tmp_path = path + ".tmp." + std::to_string(::_getpid());
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            if (err) *err = "Failed to create temp trusted_hooks file";
            return false;
        }
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::error_code rm_ec;
            std::filesystem::remove(tmp_path, rm_ec);
            if (err) *err = "Write failed for trusted_hooks file";
            return false;
        }
    }
#else
    const std::string tmp_path = path + ".tmp." + std::to_string(::getpid());
    int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (err) *err = std::string("Failed to create temp trusted_hooks file: ") + std::strerror(errno);
        return false;
    }

    size_t written = 0;
    while (written < data.size()) {
        ssize_t n = ::write(fd, data.data() + written, data.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (err) *err = std::string("Write failed for trusted_hooks file: ") + std::strerror(errno);
            ::close(fd);
            ::unlink(tmp_path.c_str());
            return false;
        }
        written += static_cast<size_t>(n);
    }
    ::close(fd);
#endif

    if (::rename(tmp_path.c_str(), path.c_str()) != 0) {
        if (err) *err = std::string("Atomic rename failed for trusted_hooks file: ") + std::strerror(errno);
        ::unlink(tmp_path.c_str());
        return false;
    }
    return true;
}

std::string TrustedHookStore::approve_hook(const HookDefinition& def) {
    const std::string key = canonical_hook_key(def);
    const std::string sha = to_lower_ascii(compute_hook_sha256(def));
    pinned_hashes_[key] = sha;
    return sha;
}

void TrustedHookStore::approve_hash(const std::string& hook_key, const std::string& sha256_hex) {
    pinned_hashes_[hook_key] = to_lower_ascii(trim_hook_str(sha256_hex));
}

bool TrustedHookStore::revoke_hook(const HookDefinition& def) {
    return revoke_key(canonical_hook_key(def));
}

bool TrustedHookStore::revoke_key(const std::string& hook_key) {
    return pinned_hashes_.erase(hook_key) > 0;
}

void TrustedHookStore::clear() {
    pinned_hashes_.clear();
}

bool TrustedHookStore::has_pin(const std::string& hook_key) const {
    return pinned_hashes_.find(hook_key) != pinned_hashes_.end();
}

std::string TrustedHookStore::expected_hash(const std::string& hook_key) const {
    auto it = pinned_hashes_.find(hook_key);
    return (it == pinned_hashes_.end()) ? "" : it->second;
}

HookTrustResult TrustedHookStore::verify_hook(const HookDefinition& def,
                                              bool require_trusted_for_repo,
                                              bool require_trusted_for_user) const {
    HookTrustResult res;
    res.hook_key = canonical_hook_key(def);

    if (def.origin == HookOrigin::InProcess) {
        res.trusted = true;
        res.pinned  = false;
        return res;
    }

    res.actual_sha256 = to_lower_ascii(compute_hook_sha256(def, &res.script_path));

    auto it = pinned_hashes_.find(res.hook_key);
    if (it != pinned_hashes_.end()) {
        res.pinned          = true;
        res.expected_sha256 = it->second;
        if (constant_time_eq(res.expected_sha256, res.actual_sha256)) {
            res.trusted = true;
            return res;
        }
        res.trusted = false;
        res.reason  = "Hook SHA-256 mismatch (tampered): expected=" + res.expected_sha256 +
                      " actual=" + res.actual_sha256;
        return res;
    }

    // Not pinned in store.
    res.pinned = false;
    const bool must_be_pinned =
        (def.origin == HookOrigin::RepoLocal && require_trusted_for_repo) ||
        (def.origin == HookOrigin::UserGlobal && require_trusted_for_user);

    if (must_be_pinned) {
        res.trusted = false;
        res.reason  = "Unpinned " + std::string(hook_origin_name(def.origin)) +
                      " hook blocked (trusted_hash required): actual_sha256=" + res.actual_sha256;
        return res;
    }

    res.trusted = true;
    return res;
}

void DeferredApprovalGate::record_defer(const std::string& ask_id,
                                        const std::string& tool_name,
                                        const std::string& reason) {
    if (ask_id.empty()) return;
    entries_[ask_id] = Entry{State::Pending, tool_name, reason};
}

bool DeferredApprovalGate::approve(const std::string& ask_id) {
    auto it = entries_.find(ask_id);
    if (it == entries_.end()) return false;
    it->second.state = State::Approved;
    return true;
}

bool DeferredApprovalGate::deny(const std::string& ask_id) {
    auto it = entries_.find(ask_id);
    if (it == entries_.end()) return false;
    it->second.state = State::Denied;
    return true;
}

bool DeferredApprovalGate::is_pending(const std::string& ask_id) const {
    auto it = entries_.find(ask_id);
    return it != entries_.end() && it->second.state == State::Pending;
}

bool DeferredApprovalGate::is_approved(const std::string& ask_id) const {
    auto it = entries_.find(ask_id);
    return it != entries_.end() && it->second.state == State::Approved;
}

bool DeferredApprovalGate::is_denied(const std::string& ask_id) const {
    auto it = entries_.find(ask_id);
    return it != entries_.end() && it->second.state == State::Denied;
}

bool DeferredApprovalGate::consume_approval(const std::string& ask_id) {
    auto it = entries_.find(ask_id);
    if (it == entries_.end() || it->second.state != State::Approved) return false;
    entries_.erase(it);
    return true;
}

size_t DeferredApprovalGate::pending_count() const {
    size_t count = 0;
    for (const auto& [_, e] : entries_) {
        if (e.state == State::Pending) ++count;
    }
    return count;
}

void HookRunner::register_inproc_hook(std::string event, InProcHookFn fn, std::string id) {
    if (!fn) return;
    if (id.empty()) {
        id = "inproc_" + std::to_string(inproc_hooks_.size() + 1);
    }
    inproc_hooks_.push_back(InProcHookEntry{std::move(id), std::move(event), std::move(fn)});
}

bool HookRunner::unregister_inproc_hook(const std::string& id) {
    auto it = std::remove_if(inproc_hooks_.begin(), inproc_hooks_.end(),
                             [&](const InProcHookEntry& e) { return e.id == id; });
    if (it == inproc_hooks_.end()) return false;
    inproc_hooks_.erase(it, inproc_hooks_.end());
    return true;
}

void HookRunner::clear_inproc_hooks() {
    inproc_hooks_.clear();
}

HookOutcome HookRunner::run_inproc_hooks(const std::string& event,
                                         const std::string& tool_name,
                                         const Json& payload) const {
    for (const auto& entry : inproc_hooks_) {
        if (entry.event != event && entry.event != "*") continue;
        HookOutcome out = entry.fn(event, tool_name, payload);
        if (out.action == HookDecision::Defer && out.ask_id.empty()) {
            out.ask_id = generate_defer_ask_id();
        }
        if (out.action != HookDecision::Allow) {
            return out;
        }
    }
    return {HookAction::Allow, "", 0};
}

HookOutcome HookRunner::run_command_hook(const std::string& command,
                                         const Json& payload,
                                         int timeout_ms,
                                         const std::string& cwd) {
    if (command.empty()) return {HookAction::Allow, "", 0};
    std::vector<std::string> argv = {"/bin/sh", "-c", command};
    return run_command_hook_argv(argv, payload, timeout_ms, cwd);
}

HookOutcome HookRunner::run_command_hook_argv(const std::vector<std::string>& argv,
                                              const Json& payload,
                                              int timeout_ms,
                                              const std::string& cwd) {
    if (argv.empty()) return {HookAction::Allow, "", 0};
    std::string payload_str = payload.dump() + "\n";
    auto exec_res = detail::run_process_with_stdin(argv, payload_str, timeout_ms, cwd);
    return parse_hook_exec_result(exec_res);
}

HookOutcome HookRunner::run_hook_definition(const HookDefinition& def,
                                            const Json& payload,
                                            int timeout_ms) const {
    if (def.command.empty()) return {HookAction::Allow, "", 0};

    HookDefinition effective = def;
    if (effective.workspace_dir.empty()) {
        effective.workspace_dir = cwd_;
    }

    // Hard block ALL repo hooks when block_all_repo_hooks_ is enabled (--safe-mode).
    if (effective.origin == HookOrigin::RepoLocal && block_all_repo_hooks_) {
        HookOutcome out;
        out.action        = HookDecision::Block;
        out.exit_code     = 126;
        out.actual_sha256 = TrustedHookStore::compute_hook_sha256(effective);
        out.trust_blocked = true;
        out.reason        = "Repo-local hooks are disabled by security mode";
        return out;
    }

    // H5: Hardened RepoLocal hook verification & TOCTOU-free snapshot execution.
    if (effective.origin == HookOrigin::RepoLocal && require_trusted_hash_for_repo_hooks_) {
        ResolvedRepoHookTarget target;
        std::string reject_reason;
        if (!resolve_direct_repo_hook_target(effective, target, reject_reason)) {
            HookOutcome out;
            out.action        = HookDecision::Block;
            out.exit_code     = 126;
            out.trust_blocked = true;
            out.reason        = reject_reason;
            return out;
        }

        // Single O_NOFOLLOW open+read eliminates TOCTOU between SHA-256 verification and execution.
        std::string script_bytes;
        std::string read_err;
        if (!read_regular_file_nofollow(target.script_canon_path, script_bytes, read_err)) {
            HookOutcome out;
            out.action        = HookDecision::Block;
            out.exit_code     = 126;
            out.trust_blocked = true;
            out.reason        = read_err;
            return out;
        }

        const std::string actual_sha = compute_hook_sha256_from_bytes(
            effective, target.script_canon_path, script_bytes);
        const std::string hook_key = TrustedHookStore::canonical_hook_key(effective);

        if (trust_store_ == nullptr) {
            HookOutcome out;
            out.action        = HookDecision::Block;
            out.exit_code     = 126;
            out.actual_sha256 = actual_sha;
            out.trust_blocked = true;
            out.reason        = "Unpinned repo_local hook blocked (no TrustedHookStore configured): actual_sha256=" +
                                actual_sha;
            return out;
        }

        if (!trust_store_->has_pin(hook_key)) {
            HookOutcome out;
            out.action        = HookDecision::Block;
            out.exit_code     = 126;
            out.actual_sha256 = actual_sha;
            out.trust_blocked = true;
            out.reason        = "Unpinned repo_local hook blocked (trusted_hash required): actual_sha256=" +
                                actual_sha;
            return out;
        }

        const std::string expected_sha = trust_store_->expected_hash(hook_key);
        if (!constant_time_eq(expected_sha, actual_sha)) {
            HookOutcome out;
            out.action          = HookDecision::Block;
            out.exit_code       = 126;
            out.expected_sha256 = expected_sha;
            out.actual_sha256   = actual_sha;
            out.trust_blocked   = true;
            out.reason          = "Hook SHA-256 mismatch (tampered): expected=" + expected_sha +
                                  " actual=" + actual_sha;
            return out;
        }

        // Execute the exact verified in-memory bytes via a private 0700 dir + 0500 snapshot file (never reopen repo path).
        PrivateHookSnapshot snapshot;
        std::string snap_err;
        if (!snapshot.create(script_bytes, snap_err)) {
            HookOutcome out;
            out.action        = HookDecision::Block;
            out.exit_code     = 126;
            out.trust_blocked = true;
            out.reason        = snap_err;
            return out;
        }

        std::vector<std::string> exec_argv;
        if (target.uses_interpreter) {
            exec_argv.reserve(2 + target.extra_args.size());
            exec_argv.push_back(effective.command);
            exec_argv.push_back(snapshot.path());
        } else {
            exec_argv.reserve(1 + target.extra_args.size());
            exec_argv.push_back(snapshot.path());
        }
        for (const auto& a : target.extra_args) {
            exec_argv.push_back(a);
        }
        return run_command_hook_argv(exec_argv, payload, timeout_ms, effective.workspace_dir);
    }

    // Supply-chain SHA-256 trusted_hash check BEFORE fork()/execvp() for non-RepoLocal (or explicitly unguarded) hooks.
    if (effective.origin != HookOrigin::InProcess) {
        if (trust_store_ != nullptr) {
            const HookTrustResult tr = trust_store_->verify_hook(
                effective, require_trusted_hash_for_repo_hooks_, require_trusted_hash_for_user_hooks_);
            if (!tr.trusted) {
                HookOutcome out;
                out.action          = HookDecision::Block;
                out.reason          = tr.reason;
                out.exit_code       = 126;
                out.expected_sha256 = tr.expected_sha256;
                out.actual_sha256   = tr.actual_sha256;
                out.trust_blocked   = true;
                return out;
            }
        } else if ((effective.origin == HookOrigin::RepoLocal && require_trusted_hash_for_repo_hooks_) ||
                   (effective.origin == HookOrigin::UserGlobal && require_trusted_hash_for_user_hooks_)) {
            HookOutcome out;
            out.action        = HookDecision::Block;
            out.exit_code     = 126;
            out.actual_sha256 = TrustedHookStore::compute_hook_sha256(effective);
            out.trust_blocked = true;
            out.reason        = "Unpinned " + std::string(hook_origin_name(effective.origin)) +
                                " hook blocked (no TrustedHookStore configured): actual_sha256=" +
                                out.actual_sha256;
            return out;
        }
    }

    const std::string& effective_cwd = effective.workspace_dir;
    if (effective.args.empty()) {
        return run_command_hook(effective.command, payload, timeout_ms, effective_cwd);
    }
    std::vector<std::string> argv;
    argv.reserve(1 + effective.args.size());
    argv.push_back(effective.command);
    for (const auto& a : effective.args) {
        argv.push_back(a);
    }
    return run_command_hook_argv(argv, payload, timeout_ms, effective_cwd);
}

HookOutcome HookRunner::run_pre_tool(const std::string& tool_name, const Json& arguments, int timeout_ms) const {
    if (inproc_hooks_.empty() && pre_tool_cmd_.empty()) {
        return {HookAction::Allow, "", 0};
    }

    // Fast path when only in-process hooks are registered: pass arguments directly
    // without allocating an outer payload wrapper unless needed, or keep minimal Json.
    if (!inproc_hooks_.empty()) {
        HookOutcome inproc = run_inproc_hooks("pre_tool", tool_name, arguments);
        if (inproc.action != HookDecision::Allow) {
            return inproc;
        }
    }

    if (pre_tool_cmd_.empty()) {
        return {HookAction::Allow, "", 0};
    }

    Json payload = Json::object();
    payload["event"] = "pre_tool";
    payload["tool"] = tool_name;
    payload["arguments"] = arguments;

    HookDefinition def;
    def.event         = "pre_tool";
    def.command       = pre_tool_cmd_;
    def.origin        = pre_tool_origin_;
    def.workspace_dir = cwd_;
    return run_hook_definition(def, payload, timeout_ms);
}

HookOutcome HookRunner::run_post_tool(const std::string& tool_name, const ToolResult& result, int timeout_ms) const {
    if (inproc_hooks_.empty() && post_tool_cmd_.empty()) {
        return {HookAction::Allow, "", 0};
    }
    Json payload = Json::object();
    payload["event"] = "post_tool";
    payload["tool"] = tool_name;
    payload["call_id"] = result.call_id;
    payload["exit_code"] = result.exit_code;
    payload["output_len"] = static_cast<uint64_t>(result.output.size());

    if (!inproc_hooks_.empty()) {
        HookOutcome inproc = run_inproc_hooks("post_tool", tool_name, payload);
        if (inproc.action != HookDecision::Allow) {
            return inproc;
        }
    }
    if (post_tool_cmd_.empty()) return {HookAction::Allow, "", 0};

    HookDefinition def;
    def.event         = "post_tool";
    def.command       = post_tool_cmd_;
    def.origin        = post_tool_origin_;
    def.workspace_dir = cwd_;
    return run_hook_definition(def, payload, timeout_ms);
}

HookOutcome HookRunner::run_pre_commit(const GitState& git, const std::string& commit_msg, int timeout_ms) const {
    if (inproc_hooks_.empty() && pre_commit_cmd_.empty()) {
        return {HookAction::Allow, "", 0};
    }
    Json payload = Json::object();
    payload["event"] = "pre_commit";
    payload["branch"] = git.branch;
    payload["head_sha"] = git.head_sha;
    payload["diff_sha256"] = git.diff_sha256;
    payload["message"] = commit_msg;

    if (!inproc_hooks_.empty()) {
        HookOutcome inproc = run_inproc_hooks("pre_commit", "git_commit", payload);
        if (inproc.action != HookDecision::Allow) {
            return inproc;
        }
    }
    if (pre_commit_cmd_.empty()) return {HookAction::Allow, "", 0};

    HookDefinition def;
    def.event         = "pre_commit";
    def.command       = pre_commit_cmd_;
    def.origin        = pre_commit_origin_;
    def.workspace_dir = cwd_;
    return run_hook_definition(def, payload, timeout_ms);
}

HookOutcome HookRunner::run_on_handoff(const HandoffPacket& packet, int timeout_ms) const {
    if (inproc_hooks_.empty() && on_handoff_cmd_.empty()) {
        return {HookAction::Allow, "", 0};
    }
    Json payload = Json::object();
    payload["event"] = "on_handoff";
    payload["seq"] = packet.seq;
    payload["prev_ctx_tokens"] = packet.prev_ctx_tokens;
    payload["new_ctx_tokens"] = packet.new_ctx_tokens;
    payload["file_path"] = packet.file_path;

    if (!inproc_hooks_.empty()) {
        HookOutcome inproc = run_inproc_hooks("on_handoff", "handoff", payload);
        if (inproc.action != HookDecision::Allow) {
            return inproc;
        }
    }
    if (on_handoff_cmd_.empty()) return {HookAction::Allow, "", 0};

    HookDefinition def;
    def.event         = "on_handoff";
    def.command       = on_handoff_cmd_;
    def.origin        = on_handoff_origin_;
    def.workspace_dir = cwd_;
    return run_hook_definition(def, payload, timeout_ms);
}

bool WorktreeSandbox::is_valid_branch_name(const std::string& branch) {
    if (branch.empty() || branch.front() == '-') return false;
    if (branch.find("..") != std::string::npos) return false;
    for (unsigned char c : branch) {
        if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.') continue;
        return false;
    }
    return true;
}

bool WorktreeSandbox::create_isolated_worktree(const std::string& repo_dir,
                                               const std::string& branch_name,
                                               std::string& out_path,
                                               std::string& err) {
    err.clear();
    if (repo_dir.empty()) {
        err = "repo_dir is empty";
        return false;
    }
    if (!is_valid_branch_name(branch_name)) {
        err = "invalid branch name: " + branch_name;
        return false;
    }

    namespace fs = std::filesystem;
    std::error_code ec;
    if (out_path.empty()) {
        std::string safe = branch_name;
        for (char& c : safe) {
            if (c == '/' || c == '\\') c = '-';
        }
        fs::path wt = fs::path(repo_dir) / ".harness" / "worktrees" / safe;
        out_path = wt.string();
    }

    fs::path parent = fs::path(out_path).parent_path();
    if (!parent.empty()) {
        fs::create_directories(parent, ec);
        if (ec) {
            err = "failed to create worktree parent dir: " + ec.message();
            return false;
        }
    }

    std::vector<std::string> argv = {
        "git", "-C", repo_dir, "worktree", "add", "-b", branch_name, out_path
    };
    auto res = detail::run_process_with_stdin(argv, "", 30000);
    if (!res.spawn_error.empty()) {
        err = res.spawn_error;
        return false;
    }
    if (res.exit_code != 0) {
        err = trim_hook_str(res.output);
        if (err.empty()) err = "git worktree add failed with exit code " + std::to_string(res.exit_code);
        return false;
    }
    return true;
}

bool WorktreeSandbox::remove_worktree(const std::string& repo_dir,
                                      const std::string& wt_path,
                                      std::string* err_out) {
    std::vector<std::string> argv = {
        "git", "-C", repo_dir, "worktree", "remove", "--force", wt_path
    };
    auto res = detail::run_process_with_stdin(argv, "", 30000);
    if (!res.spawn_error.empty() || res.exit_code != 0) {
        if (err_out) {
            *err_out = !res.spawn_error.empty() ? res.spawn_error : trim_hook_str(res.output);
        }
        return false;
    }
    return true;
}

} // namespace wh
