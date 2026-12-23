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

} // namespace wh
