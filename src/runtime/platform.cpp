#include "harness/platform.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <thread>
#else
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace wh {

namespace {

char path_sep() {
#if defined(_WIN32)
    return '\\';
#else
    return '/';
#endif
}

bool is_sep(char c) {
    return c == '/' || c == '\\';
}

std::string getenv_nonempty(const char* name) {
    const char* v = std::getenv(name);
    if (v != nullptr && *v != '\0') {
        return std::string(v);
    }
    return {};
}

bool is_executable_file(const std::string& path) {
    if (path.empty()) return false;
#if defined(_WIN32)
    DWORD attrs = ::GetFileAttributesA(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return false;
    if (!S_ISREG(st.st_mode)) return false;
    return ::access(path.c_str(), X_OK) == 0;
#endif
}

#if defined(_WIN32)
std::string ascii_lower(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool has_windows_exe_ext(const std::string& name) {
    const size_t dot = name.find_last_of('.');
    const size_t sep = name.find_last_of("/\\");
    if (dot == std::string::npos) return false;
    if (sep != std::string::npos && dot < sep) return false;
    const std::string ext = ascii_lower(name.substr(dot));
    return ext == ".exe" || ext == ".cmd" || ext == ".bat" || ext == ".com";
}

std::string quote_windows_arg(const std::string& arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
        return arg;
    }
    std::string out;
    out.push_back('"');
    for (size_t i = 0; i < arg.size(); ++i) {
        size_t num_bs = 0;
        while (i < arg.size() && arg[i] == '\\') {
            ++num_bs;
            ++i;
        }
        if (i == arg.size()) {
            out.append(num_bs * 2, '\\');
            break;
        } else if (arg[i] == '"') {
            out.append(num_bs * 2 + 1, '\\');
            out.push_back('"');
        } else {
            out.append(num_bs, '\\');
            out.push_back(arg[i]);
        }
    }
    out.push_back('"');
    return out;
}
#endif

void emit_lines_from_buffer(std::string& line_buf,
                            const char* chunk,
                            size_t len,
                            const std::function<void(const std::string&)>& cb) {
    if (!cb || len == 0) return;
    line_buf.append(chunk, len);
    size_t start = 0;
    while (true) {
        size_t nl = line_buf.find('\n', start);
        if (nl == std::string::npos) break;
        std::string line = line_buf.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        cb(line);
        start = nl + 1;
    }
    if (start > 0) {
        line_buf.erase(0, start);
    }
}

void flush_remaining_line(std::string& line_buf,
                          const std::function<void(const std::string&)>& cb) {
    if (!cb || line_buf.empty()) return;
    if (line_buf.back() == '\r') {
        line_buf.pop_back();
    }
    cb(line_buf);
    line_buf.clear();
}

#if !defined(_WIN32)
bool set_nonblocking(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool set_cloexec(int fd) {
    int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags < 0) return false;
    return ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

ssize_t write_no_sigpipe(int fd, const void* buf, size_t count) {
#if defined(F_SETNOSIGPIPE)
    return ::write(fd, buf, count);
#else
    sigset_t block_set;
    sigset_t old_set;
    sigemptyset(&block_set);
    sigaddset(&block_set, SIGPIPE);
    const bool masked = (::pthread_sigmask(SIG_BLOCK, &block_set, &old_set) == 0);
    const bool was_already_blocked = masked && (sigismember(&old_set, SIGPIPE) == 1);

    ssize_t n = ::write(fd, buf, count);
    int saved_errno = errno;

    if (masked && !was_already_blocked) {
        if (n < 0 && saved_errno == EPIPE) {
            struct timespec ts {};
            ts.tv_sec = 0;
            ts.tv_nsec = 0;
            while (::sigtimedwait(&block_set, nullptr, &ts) < 0 && errno == EINTR) {
            }
        }
        ::pthread_sigmask(SIG_SETMASK, &old_set, nullptr);
    }
    errno = saved_errno;
    return n;
#endif
}

struct ExecErrMsg {
    int stage;  // 1 = chdir, 2 = execvp
    int err_no;
};
#endif

} // namespace

PlatformKind classify_platform_from_proc_version(const std::string& proc_version) {
    std::string lower;
    lower.reserve(proc_version.size());
    for (unsigned char c : proc_version) {
        lower.push_back(static_cast<char>(std::tolower(c)));
    }
    if (lower.find("microsoft") != std::string::npos ||
        lower.find("wsl") != std::string::npos) {
        return PlatformKind::LinuxWSL;
    }
    return PlatformKind::Linux;
}

PlatformKind detect_platform() {
#if defined(_WIN32)
    return PlatformKind::Windows;
#elif defined(__APPLE__)
    return PlatformKind::MacOS;
#else
    std::ifstream f("/proc/version", std::ios::in | std::ios::binary);
    if (f.is_open()) {
        std::string content((std::istreambuf_iterator<char>(f)),
                            std::istreambuf_iterator<char>());
        return classify_platform_from_proc_version(content);
    }
    if (std::getenv("WSL_DISTRO_NAME") != nullptr ||
        std::getenv("WSL_INTEROP") != nullptr) {
        return PlatformKind::LinuxWSL;
    }
    return PlatformKind::Linux;
#endif
}

PlatformCapabilities query_platform_capabilities() {
    PlatformCapabilities caps;
    caps.os = detect_platform();

#if defined(_WIN32)
    caps.has_unix_sockets = false;
    {
        HANDLE h_out = ::GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD mode = 0;
        if (h_out != INVALID_HANDLE_VALUE && h_out != nullptr && ::GetConsoleMode(h_out, &mode)) {
            caps.has_vt_console = (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
        }
        if (!caps.has_vt_console) {
            caps.has_vt_console = (std::getenv("WT_SESSION") != nullptr ||
                                   std::getenv("ANSICON") != nullptr ||
                                   std::getenv("TERM_PROGRAM") != nullptr);
        }
    }
    caps.has_psi = false;
#elif defined(__APPLE__)
    caps.has_unix_sockets = true;
    {
        const char* term = std::getenv("TERM");
        caps.has_vt_console = (term == nullptr || std::string(term) != "dumb");
    }
    caps.has_psi = false;
#else
    caps.has_unix_sockets = true;
    {
        const char* term = std::getenv("TERM");
        caps.has_vt_console = (term == nullptr || std::string(term) != "dumb");
    }
    {
        std::ifstream psi("/proc/pressure/memory", std::ios::in);
        caps.has_psi = psi.is_open();
    }
#endif

    std::ostringstream oss;
    oss << platform_kind_name(caps.os)
        << " (unix_sockets=" << (caps.has_unix_sockets ? "yes" : "no")
        << ", vt_console=" << (caps.has_vt_console ? "yes" : "no")
        << ", psi=" << (caps.has_psi ? "yes" : "no") << ")";
    caps.summary = oss.str();
    return caps;
}

namespace platform_detail {

std::string strip_trailing_seps(const std::string& p) {
    if (p.empty()) return p;
    size_t end = p.size();
#if defined(_WIN32)
    while (end > 1 && is_sep(p[end - 1])) {
        if (end == 3 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':') break;
        --end;
    }
#else
    while (end > 1 && p[end - 1] == '/') {
        --end;
    }
#endif
    return p.substr(0, end);
}

std::string join_path(const std::string& base, const std::string& child) {
    if (base.empty()) return child;
    if (child.empty()) return base;
    if (is_sep(base.back())) {
        return base + child;
    }
    return base + path_sep() + child;
}

} // namespace platform_detail

std::string home_directory() {
#if defined(_WIN32)
    std::string up = getenv_nonempty("USERPROFILE");
    if (!up.empty()) return up;
    std::string hd = getenv_nonempty("HOMEDRIVE");
    std::string hp = getenv_nonempty("HOMEPATH");
    if (!hd.empty() && !hp.empty()) return hd + hp;
    std::string h = getenv_nonempty("HOME");
    if (!h.empty()) return h;
    return {};
#else
    std::string h = getenv_nonempty("HOME");
    if (!h.empty()) return h;
    struct passwd* pw = ::getpwuid(::getuid());
    if (pw != nullptr && pw->pw_dir != nullptr && *pw->pw_dir != '\0') {
        return std::string(pw->pw_dir);
    }
    return {};
#endif
}

std::string expand_user_path(const std::string& p) {
    if (p.empty() || p[0] != '~') return p;
    if (p.size() == 1) {
        std::string home = home_directory();
        return home.empty() ? p : home;
    }
    if (p[1] == '/' || p[1] == '\\') {
        std::string home = home_directory();
        if (home.empty()) return p;
        home = platform_detail::strip_trailing_seps(home);
        if (home == "/" || home == "\\") {
            return home + p.substr(2);
        }
        return home + p.substr(1);
    }
    return p;
}

std::string default_state_dir() {
#if defined(_WIN32)
    std::string local = getenv_nonempty("LOCALAPPDATA");
    if (!local.empty()) {
        return platform_detail::join_path(platform_detail::strip_trailing_seps(local), "warp-harness");
    }
    std::string appdata = getenv_nonempty("APPDATA");
    if (!appdata.empty()) {
        return platform_detail::join_path(platform_detail::strip_trailing_seps(appdata), "warp-harness");
    }
    std::string home = home_directory();
    if (!home.empty()) {
        return platform_detail::join_path(
            platform_detail::join_path(
                platform_detail::join_path(platform_detail::strip_trailing_seps(home), "AppData"),
                "Local"),
            "warp-harness");
    }
    return ".warp-harness";
#elif defined(__APPLE__)
    std::string home = home_directory();
    if (!home.empty()) {
        return platform_detail::join_path(
            platform_detail::join_path(
                platform_detail::join_path(platform_detail::strip_trailing_seps(home), "Library"),
                "Application Support"),
            "warp-harness");
    }
    return ".warp-harness";
#else
    std::string xdg = getenv_nonempty("XDG_STATE_HOME");
    if (!xdg.empty()) {
        return platform_detail::join_path(platform_detail::strip_trailing_seps(xdg), "warp-harness");
    }
    std::string home = home_directory();
    if (!home.empty()) {
        return platform_detail::join_path(
            platform_detail::join_path(
                platform_detail::join_path(platform_detail::strip_trailing_seps(home), ".local"),
                "state"),
            "warp-harness");
    }
    return ".warp-harness";
#endif
}

std::string default_collie_socket_path() {
    return platform_detail::join_path(default_state_dir(), "collie.sock");
}

std::string find_executable_in_path(const std::string& name) {
    if (name.empty()) return {};

#if defined(_WIN32)
    const bool has_sep = (name.find('/') != std::string::npos ||
                          name.find('\\') != std::string::npos ||
                          name.find(':') != std::string::npos);
#else
    const bool has_sep = (name.find('/') != std::string::npos);
#endif
    if (has_sep) {
        const std::string expanded = expand_user_path(name);
        if (is_executable_file(expanded)) {
            return expanded;
        }
#if defined(_WIN32)
        if (!has_windows_exe_ext(expanded)) {
            static const char* kExts[] = {".exe", ".cmd", ".bat", ".com"};
            for (const char* ext : kExts) {
                std::string cand = expanded + ext;
                if (is_executable_file(cand)) return cand;
            }
        }
#endif
        return {};
    }

    const char* path_env = std::getenv("PATH");
    if (path_env == nullptr || *path_env == '\0') return {};

#if defined(_WIN32)
    constexpr char kDelim = ';';
#else
    constexpr char kDelim = ':';
#endif

    std::string path_str(path_env);
    size_t start = 0;
    while (start <= path_str.size()) {
        size_t pos = path_str.find(kDelim, start);
        if (pos == std::string::npos) pos = path_str.size();
        std::string dir = path_str.substr(start, pos - start);
        start = pos + 1;

        if (dir.empty()) continue;
        if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"') {
            dir = dir.substr(1, dir.size() - 2);
            if (dir.empty()) continue;
        }

        const std::string candidate = platform_detail::join_path(dir, name);
#if defined(_WIN32)
        if (has_windows_exe_ext(name)) {
            if (is_executable_file(candidate)) return candidate;
        } else {
            static const char* kExts[] = {".exe", ".cmd", ".bat", ".com"};
            for (const char* ext : kExts) {
                std::string with_ext = candidate + ext;
                if (is_executable_file(with_ext)) return with_ext;
            }
            if (is_executable_file(candidate)) return candidate;
        }
#else
        if (is_executable_file(candidate)) {
            return candidate;
        }
#endif
    }
    return {};
}

std::string resolve_system_curl_binary() {
#if defined(_WIN32)
    std::string found = find_executable_in_path("curl.exe");
    return found.empty() ? "curl.exe" : found;
#else
    namespace fs = std::filesystem;
    std::error_code cwd_ec;
    fs::path cwd_canon = fs::weakly_canonical(fs::current_path(cwd_ec), cwd_ec);

    auto is_inside_or_equal_cwd = [&](const fs::path& dir_canon) -> bool {
        if (cwd_ec || cwd_canon.empty()) return false;
        auto cw_it = cwd_canon.begin();
        auto d_it  = dir_canon.begin();
        for (; cw_it != cwd_canon.end(); ++cw_it, ++d_it) {
            if (d_it == dir_canon.end() || *d_it != *cw_it) return false;
        }
        return true;
    };

    if (const char* path_env = std::getenv("PATH"); path_env && *path_env) {
        std::string path_str(path_env);
        size_t start = 0;
        while (start <= path_str.size()) {
            size_t pos = path_str.find(':', start);
            if (pos == std::string::npos) pos = path_str.size();
            std::string dir = path_str.substr(start, pos - start);
            start = pos + 1;

            // Reject empty, relative (., ./bin), or CWD/workspace-local PATH entries.
            if (dir.empty() || dir[0] != '/') continue;
            std::error_code dec;
            fs::path dir_canon = fs::weakly_canonical(fs::path(dir), dec);
            if (dec || dir_canon.empty() || is_inside_or_equal_cwd(dir_canon)) continue;

            const std::string candidate = (dir_canon / "curl").string();
            if (is_executable_file(candidate)) {
                return candidate;
            }
        }
    }

    static constexpr const char* kFallbackPaths[] = {
        "/usr/bin/curl",
        "/bin/curl",
        "/usr/local/bin/curl"
    };
    for (const char* p : kFallbackPaths) {
        if (is_executable_file(p)) {
            return p;
        }
    }
    return "/usr/bin/curl";
#endif
}

IsolatedProcessResult run_process_isolated(
    const std::string& executable,
    const std::vector<std::string>& args,
    const std::string& cwd,
    const std::map<std::string, std::string>& env_overrides,
    const std::vector<std::string>& env_unset,
    const std::string& stdin_data,
    std::function<void(const std::string& line)> on_stdout_line,
    int timeout_ms) {

    IsolatedProcessResult res;
    if (executable.empty()) {
        res.spawn_failed = true;
        res.error = "executable path is empty";
        return res;
    }

#if defined(_WIN32)
    std::string cmdline = quote_windows_arg(executable);
    for (const auto& a : args) {
        cmdline.push_back(' ');
        cmdline += quote_windows_arg(a);
    }
    std::vector<char> cmdline_buf(cmdline.begin(), cmdline.end());
    cmdline_buf.push_back('\0');

    struct CaseInsensitiveLess {
        bool operator()(const std::string& a, const std::string& b) const {
            return ascii_lower(a) < ascii_lower(b);
        }
    };
    std::map<std::string, std::string, CaseInsensitiveLess> env_map;
    if (LPCH raw_env = ::GetEnvironmentStringsA()) {
        const char* p = raw_env;
        while (*p != '\0') {
            std::string entry(p);
            p += entry.size() + 1;
            size_t eq = entry.find('=', entry.empty() ? 0 : (entry[0] == '=' ? 1 : 0));
            if (eq != std::string::npos) {
                env_map[entry.substr(0, eq)] = entry.substr(eq + 1);
            }
        }
        ::FreeEnvironmentStringsA(raw_env);
    }
    for (const auto& k : env_unset) {
        if (!k.empty()) env_map.erase(k);
    }
    for (const auto& kv : env_overrides) {
        if (!kv.first.empty()) {
            env_map.erase(kv.first);
            env_map[kv.first] = kv.second;
        }
    }
    std::string env_block;
    for (const auto& kv : env_map) {
        env_block += kv.first;
        env_block.push_back('=');
        env_block += kv.second;
        env_block.push_back('\0');
    }
    env_block.push_back('\0');
    if (env_block.size() < 2) env_block.push_back('\0');

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = nullptr;
    sa.bInheritHandle = TRUE;

    HANDLE stdin_read = nullptr, stdin_write = nullptr;
    HANDLE stdout_read = nullptr, stdout_write = nullptr;
    HANDLE stderr_read = nullptr, stderr_write = nullptr;

    auto close_handle_safe = [](HANDLE& h) {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            ::CloseHandle(h);
            h = nullptr;
        }
    };
    auto cleanup_all = [&]() {
        close_handle_safe(stdin_read);
        close_handle_safe(stdin_write);
        close_handle_safe(stdout_read);
        close_handle_safe(stdout_write);
        close_handle_safe(stderr_read);
        close_handle_safe(stderr_write);
    };

    if (!::CreatePipe(&stdin_read, &stdin_write, &sa, 0) ||
        !::CreatePipe(&stdout_read, &stdout_write, &sa, 0) ||
        !::CreatePipe(&stderr_read, &stderr_write, &sa, 0)) {
        res.spawn_failed = true;
        res.error = "CreatePipe failed: error " + std::to_string(::GetLastError());
        cleanup_all();
        return res;
    }

    ::SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(stderr_read, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = stdin_read;
    si.hStdOutput = stdout_write;
    si.hStdError = stderr_write;

    PROCESS_INFORMATION pi{};
    const char* cwd_ptr = cwd.empty() ? nullptr : cwd.c_str();
    BOOL created = ::CreateProcessA(
        nullptr,
        cmdline_buf.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        static_cast<LPVOID>(env_block.data()),
        cwd_ptr,
        &si,
        &pi);

    close_handle_safe(stdin_read);
    close_handle_safe(stdout_write);
    close_handle_safe(stderr_write);

    if (!created) {
        res.spawn_failed = true;
        res.error = "CreateProcessA failed: error " + std::to_string(::GetLastError());
        cleanup_all();
        return res;
    }

    std::thread stdin_thread([&]() {
        size_t off = 0;
        while (off < stdin_data.size()) {
            DWORD chunk = static_cast<DWORD>(std::min<size_t>(stdin_data.size() - off, 65536));
            DWORD written = 0;
            if (!::WriteFile(stdin_write, stdin_data.data() + off, chunk, &written, nullptr) || written == 0) {
                break;
            }
            off += written;
        }
        close_handle_safe(stdin_write);
    });

    std::string stdout_line_buf;
    std::thread stdout_thread([&]() {
        char buf[4096];
        DWORD nread = 0;
        while (::ReadFile(stdout_read, buf, sizeof(buf), &nread, nullptr) && nread > 0) {
            res.stdout_data.append(buf, nread);
            emit_lines_from_buffer(stdout_line_buf, buf, nread, on_stdout_line);
        }
        flush_remaining_line(stdout_line_buf, on_stdout_line);
    });

    std::thread stderr_thread([&]() {
        char buf[4096];
        DWORD nread = 0;
        while (::ReadFile(stderr_read, buf, sizeof(buf), &nread, nullptr) && nread > 0) {
            res.stderr_data.append(buf, nread);
        }
    });

    DWORD wait_ms = (timeout_ms > 0) ? static_cast<DWORD>(timeout_ms) : INFINITE;
    DWORD wait_rc = ::WaitForSingleObject(pi.hProcess, wait_ms);
    if (wait_rc == WAIT_TIMEOUT) {
        res.timed_out = true;
        res.exit_code = -1;
        res.error = "process timed out after " + std::to_string(timeout_ms) + " ms";
        ::TerminateProcess(pi.hProcess, 1);
        ::WaitForSingleObject(pi.hProcess, 2000);
    } else if (wait_rc == WAIT_OBJECT_0) {
        DWORD code = 0;
        if (::GetExitCodeProcess(pi.hProcess, &code)) {
            res.exit_code = static_cast<int>(code);
        }
    }

    if (stdin_thread.joinable()) stdin_thread.join();
    if (stdout_thread.joinable()) stdout_thread.join();
    if (stderr_thread.joinable()) stderr_thread.join();

    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    cleanup_all();
    return res;

#else
    int stdin_pipe[2]    = {-1, -1};
    int stdout_pipe[2]   = {-1, -1};
    int stderr_pipe[2]   = {-1, -1};
    int exec_err_pipe[2] = {-1, -1};

    auto close_fd = [](int& fd) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    };
    auto close_all_pipes = [&]() {
        close_fd(stdin_pipe[0]);    close_fd(stdin_pipe[1]);
        close_fd(stdout_pipe[0]);   close_fd(stdout_pipe[1]);
        close_fd(stderr_pipe[0]);   close_fd(stderr_pipe[1]);
        close_fd(exec_err_pipe[0]); close_fd(exec_err_pipe[1]);
    };

    if (::pipe(stdin_pipe) != 0 ||
        ::pipe(stdout_pipe) != 0 ||
        ::pipe(stderr_pipe) != 0 ||
        ::pipe(exec_err_pipe) != 0) {
        res.spawn_failed = true;
        res.error = std::string("pipe() failed: ") + std::strerror(errno);
        close_all_pipes();
        return res;
    }

    set_cloexec(exec_err_pipe[0]);
    set_cloexec(exec_err_pipe[1]);

    std::vector<std::string> argv_storage;
    argv_storage.reserve(args.size() + 1);
    argv_storage.push_back(executable);
    for (const auto& a : args) {
        argv_storage.push_back(a);
    }
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(argv_storage.size() + 1);
    for (auto& s : argv_storage) {
        argv_ptrs.push_back(s.data());
    }
    argv_ptrs.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) {
        res.spawn_failed = true;
        res.error = std::string("fork() failed: ") + std::strerror(errno);
        close_all_pipes();
        return res;
    }

    if (pid == 0) {
        (void)::setpgid(0, 0);
        (void)::signal(SIGPIPE, SIG_DFL);

        while (::dup2(stdin_pipe[0], STDIN_FILENO) < 0 && errno == EINTR) {}
        while (::dup2(stdout_pipe[1], STDOUT_FILENO) < 0 && errno == EINTR) {}
        while (::dup2(stderr_pipe[1], STDERR_FILENO) < 0 && errno == EINTR) {}

        ::close(stdin_pipe[0]);
        ::close(stdin_pipe[1]);
        ::close(stdout_pipe[0]);
        ::close(stdout_pipe[1]);
        ::close(stderr_pipe[0]);
        ::close(stderr_pipe[1]);
        ::close(exec_err_pipe[0]);

        if (!cwd.empty()) {
            if (::chdir(cwd.c_str()) != 0) {
                ExecErrMsg msg{1, errno};
                ssize_t ignored = ::write(exec_err_pipe[1], &msg, sizeof(msg));
                (void)ignored;
                ::_exit(127);
            }
        }

        for (const auto& k : env_unset) {
            if (!k.empty()) {
                ::unsetenv(k.c_str());
            }
        }
        for (const auto& kv : env_overrides) {
            if (!kv.first.empty()) {
                ::setenv(kv.first.c_str(), kv.second.c_str(), 1);
            }
        }

        ::execvp(executable.c_str(), argv_ptrs.data());

        ExecErrMsg msg{2, errno};
        ssize_t ignored = ::write(exec_err_pipe[1], &msg, sizeof(msg));
        (void)ignored;
        ::_exit(127);
    }

    (void)::setpgid(pid, pid);

    close_fd(stdin_pipe[0]);
    close_fd(stdout_pipe[1]);
    close_fd(stderr_pipe[1]);
    close_fd(exec_err_pipe[1]);

    if (stdin_data.empty()) {
        close_fd(stdin_pipe[1]);
    } else {
        set_nonblocking(stdin_pipe[1]);
#if defined(F_SETNOSIGPIPE)
        (void)::fcntl(stdin_pipe[1], F_SETNOSIGPIPE, 1);
#endif
    }
    set_nonblocking(stdout_pipe[0]);
    set_nonblocking(stderr_pipe[0]);
    set_nonblocking(exec_err_pipe[0]);

    size_t stdin_off = 0;
    std::string stdout_line_buf;
    ExecErrMsg exec_err{};
    size_t exec_err_bytes = 0;

    const auto start_tp = std::chrono::steady_clock::now();
    const bool has_timeout = (timeout_ms > 0);
    const auto deadline = start_tp + std::chrono::milliseconds(has_timeout ? timeout_ms : 0);

    bool child_reaped = false;
    int child_status = 0;

    auto drain_read_fd = [&](int& fd, std::string& target, bool is_stdout) {
        char buf[4096];
        while (fd >= 0) {
            ssize_t n = ::read(fd, buf, sizeof(buf));
            if (n > 0) {
                target.append(buf, static_cast<size_t>(n));
                if (is_stdout && on_stdout_line) {
                    emit_lines_from_buffer(
                        stdout_line_buf, buf, static_cast<size_t>(n), on_stdout_line);
                }
            } else if (n == 0) {
                close_fd(fd);
                break;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                close_fd(fd);
                break;
            }
        }
    };

    while (stdin_pipe[1] >= 0 || stdout_pipe[0] >= 0 || stderr_pipe[0] >= 0 || exec_err_pipe[0] >= 0) {
        int poll_ms = 50;
        if (has_timeout) {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                res.timed_out = true;
                (void)::kill(-pid, SIGTERM);
                (void)::kill(pid, SIGTERM);

                const auto kill_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
                while (std::chrono::steady_clock::now() < kill_deadline) {
                    pid_t w = ::waitpid(pid, &child_status, WNOHANG);
                    if (w == pid) {
                        child_reaped = true;
                        break;
                    }
                    if (w < 0 && errno != EINTR) break;
                    ::poll(nullptr, 0, 10);
                }
                if (!child_reaped) {
                    (void)::kill(-pid, SIGKILL);
                    (void)::kill(pid, SIGKILL);
                }
                break;
            }
            auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            poll_ms = static_cast<int>(std::clamp<long long>(rem_ms, 1, 50));
        }

        struct pollfd fds[4];
        int nfds = 0;
        int idx_in  = -1;
        int idx_out = -1;
        int idx_err = -1;
        int idx_exc = -1;

        if (stdin_pipe[1] >= 0) {
            idx_in = nfds;
            fds[nfds++] = {stdin_pipe[1], POLLOUT, 0};
        }
        if (stdout_pipe[0] >= 0) {
            idx_out = nfds;
            fds[nfds++] = {stdout_pipe[0], POLLIN, 0};
        }
        if (stderr_pipe[0] >= 0) {
            idx_err = nfds;
            fds[nfds++] = {stderr_pipe[0], POLLIN, 0};
        }
        if (exec_err_pipe[0] >= 0) {
            idx_exc = nfds;
            fds[nfds++] = {exec_err_pipe[0], POLLIN, 0};
        }

        int rc = ::poll(fds, static_cast<nfds_t>(nfds), poll_ms);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) continue;

        if (idx_exc >= 0 && (fds[idx_exc].revents & (POLLIN | POLLHUP | POLLERR))) {
            while (exec_err_pipe[0] >= 0) {
                char* dst = reinterpret_cast<char*>(&exec_err) + exec_err_bytes;
                size_t want = sizeof(exec_err) - exec_err_bytes;
                if (want == 0) {
                    close_fd(exec_err_pipe[0]);
                    break;
                }
                ssize_t n = ::read(exec_err_pipe[0], dst, want);
                if (n > 0) {
                    exec_err_bytes += static_cast<size_t>(n);
                } else if (n == 0) {
                    close_fd(exec_err_pipe[0]);
                    break;
                } else {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    close_fd(exec_err_pipe[0]);
                    break;
                }
            }
        }

        if (idx_in >= 0 && (fds[idx_in].revents & (POLLOUT | POLLHUP | POLLERR))) {
            if (fds[idx_in].revents & (POLLHUP | POLLERR)) {
                close_fd(stdin_pipe[1]);
            } else {
                while (stdin_pipe[1] >= 0 && stdin_off < stdin_data.size()) {
                    ssize_t n = write_no_sigpipe(
                        stdin_pipe[1],
                        stdin_data.data() + stdin_off,
                        stdin_data.size() - stdin_off);
                    if (n > 0) {
                        stdin_off += static_cast<size_t>(n);
                    } else if (n < 0 && errno == EINTR) {
                        continue;
                    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else {
                        close_fd(stdin_pipe[1]);
                        break;
                    }
                }
                if (stdin_off >= stdin_data.size()) {
                    close_fd(stdin_pipe[1]);
                }
            }
        }

        if (idx_out >= 0 && (fds[idx_out].revents & (POLLIN | POLLHUP | POLLERR))) {
            drain_read_fd(stdout_pipe[0], res.stdout_data, true);
        }

        if (idx_err >= 0 && (fds[idx_err].revents & (POLLIN | POLLHUP | POLLERR))) {
            drain_read_fd(stderr_pipe[0], res.stderr_data, false);
        }
    }

    if (stdout_pipe[0] >= 0) drain_read_fd(stdout_pipe[0], res.stdout_data, true);
    if (stderr_pipe[0] >= 0) drain_read_fd(stderr_pipe[0], res.stderr_data, false);
    flush_remaining_line(stdout_line_buf, on_stdout_line);

    close_all_pipes();

    if (!child_reaped) {
        while (true) {
            pid_t w = ::waitpid(pid, &child_status, 0);
            if (w == pid) {
                child_reaped = true;
                break;
            }
            if (w < 0 && errno == EINTR) continue;
            break;
        }
    }

    if (exec_err_bytes == sizeof(exec_err)) {
        res.spawn_failed = true;
        res.exit_code = -1;
        res.error = std::string(exec_err.stage == 1 ? "chdir() failed: " : "execvp() failed: ") +
                    std::strerror(exec_err.err_no);
    } else if (res.timed_out) {
        res.exit_code = -1;
        res.error = "process timed out after " + std::to_string(timeout_ms) + " ms";
    } else if (child_reaped) {
        if (WIFEXITED(child_status)) {
            res.exit_code = WEXITSTATUS(child_status);
        } else if (WIFSIGNALED(child_status)) {
            res.exit_code = 128 + WTERMSIG(child_status);
        } else {
            res.exit_code = -1;
        }
    }

    return res;
#endif
}

} // namespace wh
