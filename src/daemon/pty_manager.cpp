#include "daemon/pty_manager.hpp"
#include "tui/libvterm_backend.hpp"
#include "tui/screen.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>

namespace wh::daemon {

// ---------------------------------------------------------------------------
// RingScrollback
// ---------------------------------------------------------------------------
RingScrollback::RingScrollback(size_t capacity)
    : buf_(capacity > 0 ? capacity : kDefaultScrollbackBytes),
      cap_(capacity > 0 ? capacity : kDefaultScrollbackBytes) {}

void RingScrollback::append(const char* data, size_t len) {
    if (!data || len == 0 || cap_ == 0) return;

    if (len >= cap_) {
        const char* tail = data + (len - cap_);
        std::memcpy(buf_.data(), tail, cap_);
        head_ = 0;
        size_ = cap_;
        return;
    }

    const size_t write_pos = (head_ + size_) % cap_;
    const size_t first_part = std::min(len, cap_ - write_pos);
    std::memcpy(buf_.data() + write_pos, data, first_part);
    const size_t second_part = len - first_part;
    if (second_part > 0) {
        std::memcpy(buf_.data(), data + first_part, second_part);
    }

    if (size_ + len <= cap_) {
        size_ += len;
    } else {
        const size_t overflow = (size_ + len) - cap_;
        head_ = (head_ + overflow) % cap_;
        size_ = cap_;
    }
}

void RingScrollback::append(const std::string& data) {
    append(data.data(), data.size());
}

std::string RingScrollback::snapshot(size_t max_bytes) const {
    if (size_ == 0 || max_bytes == 0) return {};
    const size_t take = std::min(size_, max_bytes);
    const size_t skip = size_ - take;
    const size_t start = (head_ + skip) % cap_;

    std::string out;
    out.resize(take);
    const size_t first_part = std::min(take, cap_ - start);
    std::memcpy(out.data(), buf_.data() + start, first_part);
    const size_t second_part = take - first_part;
    if (second_part > 0) {
        std::memcpy(out.data() + first_part, buf_.data(), second_part);
    }
    return out;
}

void RingScrollback::clear() {
    head_ = 0;
    size_ = 0;
}

// ---------------------------------------------------------------------------
// PtyManager
// ---------------------------------------------------------------------------
PtyManager::~PtyManager() {
    close_all();
}

int PtyManager::decode_wait_status(int status) {
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 0;
}

bool PtyManager::spawn(const PtySpawnSpec& spec,
                       int& out_master_fd,
                       pid_t& out_pid,
                       std::string& out_error) {
    out_master_fd = -1;
    out_pid       = -1;
    out_error.clear();

    if (spec.pane_id.empty()) {
        out_error = "pane_id is empty";
        return false;
    }
    if (sessions_.find(spec.pane_id) != sessions_.end()) {
        out_error = "pane_id already exists: " + spec.pane_id;
        return false;
    }

    if (!spec.cwd.empty()) {
        struct stat st{};
        if (::stat(spec.cwd.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
            out_error = "invalid cwd: " + spec.cwd;
            return false;
        }
    }

    std::vector<std::string> cmd = spec.cmd;
    if (cmd.empty()) {
        cmd.push_back("/bin/sh");
    }

    // Open POSIX PTY master (no -lutil required)
    int master_fd = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (master_fd < 0) {
        out_error = std::string("posix_openpt failed: ") + std::strerror(errno);
        return false;
    }

    // Set O_NONBLOCK | FD_CLOEXEC on master
    int fl = ::fcntl(master_fd, F_GETFL, 0);
    if (fl < 0 || ::fcntl(master_fd, F_SETFL, fl | O_NONBLOCK) != 0 ||
        ::fcntl(master_fd, F_SETFD, FD_CLOEXEC) != 0) {
        out_error = std::string("fcntl on master_fd failed: ") + std::strerror(errno);
        ::close(master_fd);
        return false;
    }

    if (::grantpt(master_fd) != 0 || ::unlockpt(master_fd) != 0) {
        out_error = std::string("grantpt/unlockpt failed: ") + std::strerror(errno);
        ::close(master_fd);
        return false;
    }

    char slave_name[256] = {};
    if (::ptsname_r(master_fd, slave_name, sizeof(slave_name)) != 0) {
        out_error = std::string("ptsname_r failed: ") + std::strerror(errno);
        ::close(master_fd);
        return false;
    }

    const uint16_t cols = spec.cols > 0 ? spec.cols : 80;
    const uint16_t rows = spec.rows > 0 ? spec.rows : 24;
    struct winsize ws{};
    ws.ws_col = cols;
    ws.ws_row = rows;
    (void)::ioctl(master_fd, TIOCSWINSZ, &ws);

    // Prepare argv and env before fork() for clean child execution
    std::vector<char*> argv;
    argv.reserve(cmd.size() + 1);
    for (auto& a : cmd) argv.push_back(a.data());
    argv.push_back(nullptr);

    std::vector<std::pair<std::string, std::string>> env_kv;
    env_kv.reserve(spec.env.size());
    for (const auto& [k, v] : spec.env) {
        if (!k.empty()) env_kv.emplace_back(k, v);
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        out_error = std::string("fork failed: ") + std::strerror(errno);
        ::close(master_fd);
        return false;
    }

    if (pid == 0) {
        // Child process: restore clean signal mask & dispositions
        sigset_t empty_set;
        sigemptyset(&empty_set);
        (void)::sigprocmask(SIG_SETMASK, &empty_set, nullptr);
        ::signal(SIGPIPE, SIG_DFL);
        ::signal(SIGINT,  SIG_DFL);
        ::signal(SIGTERM, SIG_DFL);
        ::signal(SIGHUP,  SIG_DFL);
        ::signal(SIGCHLD, SIG_DFL);
        ::signal(SIGQUIT, SIG_DFL);

        ::close(master_fd);

        if (::setsid() < 0) _exit(125);

        int slave_fd = ::open(slave_name, O_RDWR);
        if (slave_fd < 0) _exit(125);

        (void)::ioctl(slave_fd, TIOCSCTTY, 0);
        (void)::ioctl(slave_fd, TIOCSWINSZ, &ws);

        if (::dup2(slave_fd, STDIN_FILENO) < 0 ||
            ::dup2(slave_fd, STDOUT_FILENO) < 0 ||
            ::dup2(slave_fd, STDERR_FILENO) < 0) {
            _exit(125);
        }
        if (slave_fd > STDERR_FILENO) ::close(slave_fd);

        if (!spec.cwd.empty()) {
            if (::chdir(spec.cwd.c_str()) != 0) _exit(126);
        }

        if (!std::getenv("TERM")) {
            ::setenv("TERM", "xterm-256color", 1);
        }
        for (const auto& [k, v] : env_kv) {
            ::setenv(k.c_str(), v.c_str(), 1);
        }

        ::execvp(argv[0], argv.data());
        _exit(127);
    }

    // Parent process
    PtySession sess;
    sess.pane_id   = spec.pane_id;
    sess.master_fd = master_fd;
    sess.child_pid = pid;
    sess.cols      = cols;
    sess.rows      = rows;
    sess.alive     = true;
    sess.exit_code = 0;
    if (vt_enabled_) {
        constexpr size_t kVtScrollbackLines = 2000u;
        if (vt_factory_) {
            sess.vt = vt_factory_(static_cast<int>(cols), static_cast<int>(rows), kVtScrollbackLines);
        } else {
            sess.vt = wh::tui::create_default_vt_backend(
                static_cast<int>(cols), static_cast<int>(rows), kVtScrollbackLines);
        }
    }

    fd_to_pane_[master_fd] = spec.pane_id;
    pid_to_pane_[pid]      = spec.pane_id;
    sessions_.emplace(spec.pane_id, std::move(sess));

    out_master_fd = master_fd;
    out_pid       = pid;
    return true;
}

bool PtyManager::write_input(const std::string& pane_id,
                             const char* data,
                             size_t len,
                             bool& out_want_write) {
    out_want_write = false;
    auto it = sessions_.find(pane_id);
    if (it == sessions_.end()) return false;
    PtySession& s = it->second;
    if (s.master_fd < 0 || !s.alive) return false;
    if (!data || len == 0) {
        out_want_write = s.has_pending_write();
        return true;
    }

    const size_t pending = s.write_queue.size() - s.write_offset;
    if (pending + len > kMaxPtyWriteQueueBytes) {
        return false;
    }

    // If queue is empty, try direct non-blocking write first
    if (!s.has_pending_write()) {
        size_t written = 0;
        while (written < len) {
            ssize_t n = ::write(s.master_fd, data + written, len - written);
            if (n > 0) {
                written += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                s.write_queue.assign(data + written, len - written);
                s.write_offset = 0;
                out_want_write = true;
                return true;
            }
            return false;
        }
        return true;
    }

    // Append to existing pending queue
    if (s.write_offset > 0 && s.write_offset >= 4096) {
        s.write_queue.erase(0, s.write_offset);
        s.write_offset = 0;
    }
    s.write_queue.append(data, len);
    out_want_write = true;
    return true;
}

bool PtyManager::flush_writes(int master_fd, bool& out_still_pending) {
    out_still_pending = false;
    auto fit = fd_to_pane_.find(master_fd);
    if (fit == fd_to_pane_.end()) return false;
    auto sit = sessions_.find(fit->second);
    if (sit == sessions_.end()) return false;
    PtySession& s = sit->second;

    while (s.write_offset < s.write_queue.size()) {
        const size_t rem = s.write_queue.size() - s.write_offset;
        ssize_t n = ::write(s.master_fd, s.write_queue.data() + s.write_offset, rem);
        if (n > 0) {
            s.write_offset += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            out_still_pending = true;
            return true;
        }
        // Broken PTY
        s.write_queue.clear();
        s.write_offset = 0;
        return false;
    }

    s.write_queue.clear();
    s.write_offset = 0;
    out_still_pending = false;
    return true;
}

ssize_t PtyManager::read_output(int master_fd,
                                std::string& out_pane_id,
                                uint64_t& out_seq,
                                std::string& out_chunk,
                                bool& out_eof,
                                size_t max_bytes) {
    out_pane_id.clear();
    out_seq = 0;
    out_chunk.clear();
    out_eof = false;

    auto fit = fd_to_pane_.find(master_fd);
    if (fit == fd_to_pane_.end()) return -1;
    auto sit = sessions_.find(fit->second);
    if (sit == sessions_.end()) return -1;

    PtySession& s = sit->second;
    out_pane_id = s.pane_id;
    if (max_bytes == 0) max_bytes = 65536;

    char buf[8192];
    size_t total = 0;
    while (total < max_bytes) {
        const size_t want = std::min(sizeof(buf), max_bytes - total);
        ssize_t n = ::read(master_fd, buf, want);
        if (n > 0) {
            out_chunk.append(buf, static_cast<size_t>(n));
            total += static_cast<size_t>(n);
            continue;
        }
        if (n == 0) {
            out_eof = true;
            break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }
        // On Linux, master PTY returns EIO once all slave fds have closed.
        out_eof = true;
        break;
    }

    if (!out_chunk.empty()) {
        s.scrollback.append(out_chunk);
        ++s.output_seq;
        out_seq = s.output_seq;
        if (s.vt) {
            s.vt->feed(out_chunk);
            std::string vt_responses = s.vt->drain_pty_responses();
            if (!vt_responses.empty() && s.master_fd >= 0 && s.alive) {
                bool want_write = false;
                (void)write_input(s.pane_id, vt_responses.data(), vt_responses.size(), want_write);
            }
        }
    }
    return static_cast<ssize_t>(total);
}

void PtyManager::detach_master_fd(int master_fd) {
    auto fit = fd_to_pane_.find(master_fd);
    if (fit != fd_to_pane_.end()) {
        auto sit = sessions_.find(fit->second);
        if (sit != sessions_.end() && sit->second.master_fd == master_fd) {
            sit->second.master_fd = -1;
            sit->second.write_queue.clear();
            sit->second.write_offset = 0;
        }
        fd_to_pane_.erase(fit);
    }
    if (master_fd >= 0) {
        ::close(master_fd);
    }
}

bool PtyManager::resize(const std::string& pane_id, uint16_t cols, uint16_t rows) {
    auto it = sessions_.find(pane_id);
    if (it == sessions_.end()) return false;
    PtySession& s = it->second;
    if (s.master_fd < 0) return false;

    const uint16_t c = cols > 0 ? cols : 80;
    const uint16_t r = rows > 0 ? rows : 24;
    s.cols = c;
    s.rows = r;

    struct winsize ws{};
    ws.ws_col = c;
    ws.ws_row = r;
    if (::ioctl(s.master_fd, TIOCSWINSZ, &ws) != 0) {
        return false;
    }

    if (s.vt) {
        s.vt->resize(static_cast<int>(c), static_cast<int>(r));
    }

    // Notify foreground process group (or session leader's pgrp) with SIGWINCH
    pid_t fg = ::tcgetpgrp(s.master_fd);
    if (fg > 0) {
        (void)::kill(-fg, SIGWINCH);
    } else if (s.child_pid > 0) {
        (void)::kill(-s.child_pid, SIGWINCH);
    }
    return true;
}

void PtyManager::terminate_and_reap(PtySession& s) {
    if (s.master_fd >= 0) {
        fd_to_pane_.erase(s.master_fd);
        ::close(s.master_fd);
        s.master_fd = -1;
    }
    s.write_queue.clear();
    s.write_offset = 0;

    if (s.child_pid <= 0) return;

    const pid_t pid = s.child_pid;
    if (s.alive) {
        // Graceful SIGHUP + SIGTERM to the entire process group & child
        (void)::kill(-pid, SIGHUP);
        (void)::kill(pid, SIGHUP);
        (void)::kill(-pid, SIGTERM);
        (void)::kill(pid, SIGTERM);

        int status = 0;
        bool reaped = false;
        for (int attempt = 0; attempt < 75; ++attempt) {
            pid_t r = ::waitpid(pid, &status, WNOHANG);
            if (r == pid) {
                s.alive     = false;
                s.exit_code = decode_wait_status(status);
                reaped = true;
                break;
            }
            if (r < 0 && errno == ECHILD) {
                s.alive = false;
                reaped = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        if (!reaped) {
            (void)::kill(-pid, SIGKILL);
            (void)::kill(pid, SIGKILL);
            while (true) {
                pid_t r = ::waitpid(pid, &status, 0);
                if (r == pid) {
                    s.alive     = false;
                    s.exit_code = decode_wait_status(status);
                    break;
                }
                if (r < 0 && errno == EINTR) continue;
                s.alive = false;
                break;
            }
        }
    } else {
        // Ensure no unreaped zombie remains even if marked !alive
        int status = 0;
        (void)::waitpid(pid, &status, WNOHANG);
    }

    pid_to_pane_.erase(pid);
}

bool PtyManager::close_pane(const std::string& pane_id) {
    auto it = sessions_.find(pane_id);
    if (it == sessions_.end()) return false;
    terminate_and_reap(it->second);
    sessions_.erase(it);
    return true;
}

std::vector<PtyExitInfo> PtyManager::reap_children() {
    std::vector<PtyExitInfo> exited;
    while (true) {
        int status = 0;
        pid_t pid = ::waitpid(-1, &status, WNOHANG);
        if (pid <= 0) break;

        auto pit = pid_to_pane_.find(pid);
        if (pit == pid_to_pane_.end()) continue;

        const std::string pane_id = pit->second;
        pid_to_pane_.erase(pit);

        auto sit = sessions_.find(pane_id);
        if (sit == sessions_.end()) continue;

        PtySession& s = sit->second;
        s.alive     = false;
        s.exit_code = decode_wait_status(status);

        PtyExitInfo info;
        info.pane_id   = pane_id;
        info.pid       = pid;
        info.exit_code = s.exit_code;
        exited.push_back(std::move(info));
    }
    return exited;
}

void PtyManager::close_all() {
    // Signal all active process groups in parallel first so shutdown is fast
    for (auto& [id, s] : sessions_) {
        if (s.master_fd >= 0) {
            fd_to_pane_.erase(s.master_fd);
            ::close(s.master_fd);
            s.master_fd = -1;
        }
        if (s.alive && s.child_pid > 0) {
            (void)::kill(-s.child_pid, SIGHUP);
            (void)::kill(-s.child_pid, SIGTERM);
        }
    }
    for (auto& [id, s] : sessions_) {
        terminate_and_reap(s);
    }
    sessions_.clear();
    fd_to_pane_.clear();
    pid_to_pane_.clear();
}

int PtyManager::master_fd_for(const std::string& pane_id) const {
    auto it = sessions_.find(pane_id);
    if (it == sessions_.end()) return -1;
    return it->second.master_fd;
}

bool PtyManager::has_pending_write(int master_fd) const {
    const PtySession* s = find_by_fd(master_fd);
    return s != nullptr && s->has_pending_write();
}

const PtySession* PtyManager::find_by_pane(const std::string& pane_id) const {
    auto it = sessions_.find(pane_id);
    if (it == sessions_.end()) return nullptr;
    return &it->second;
}

const PtySession* PtyManager::find_by_fd(int master_fd) const {
    auto fit = fd_to_pane_.find(master_fd);
    if (fit == fd_to_pane_.end()) return nullptr;
    auto sit = sessions_.find(fit->second);
    if (sit == sessions_.end()) return nullptr;
    return &sit->second;
}

bool PtyManager::get_scrollback(const std::string& pane_id,
                                size_t max_bytes,
                                std::string& out_data,
                                bool& out_alive,
                                pid_t& out_pid) const {
    auto it = sessions_.find(pane_id);
    if (it == sessions_.end()) return false;
    const PtySession& s = it->second;
    out_data  = s.scrollback.snapshot(max_bytes > 0 ? max_bytes : kDefaultScrollbackBytes);
    out_alive = s.alive;
    out_pid   = s.child_pid;
    return true;
}

VtScreenSnapshot PtyManager::snapshot_vt_screen(const std::string& pane_id) const {
    VtScreenSnapshot snap;
    auto it = sessions_.find(pane_id);
    if (it == sessions_.end() || !it->second.vt) return snap;

    const PtySession& s = it->second;
    const int cols = std::max(1, s.vt->cols());
    const int rows = std::max(1, s.vt->rows());

    wh::tui::Screen tmp_screen(cols, rows);
    const wh::tui::Rgb def_fg{212, 212, 212};
    const wh::tui::Rgb def_bg{30, 30, 30};
    tmp_screen.clear(def_bg, def_fg);
    s.vt->render_to(tmp_screen, 0, 0, cols, rows, def_fg, def_bg);

    const wh::tui::VtCursorState cur = s.vt->cursor_state();
    snap.valid          = true;
    snap.pane_id        = pane_id;
    snap.cols           = cols;
    snap.rows           = rows;
    snap.cursor_x       = cur.x;
    snap.cursor_y       = cur.y;
    snap.cursor_visible = cur.visible;
    snap.alt_screen     = s.vt->alt_screen_active();
    snap.plain_lines.reserve(static_cast<size_t>(rows));

    for (int y = 0; y < rows; ++y) {
        std::string line;
        line.reserve(static_cast<size_t>(cols));
        for (int x = 0; x < cols; ++x) {
            const wh::tui::Cell& cell = tmp_screen.at(x, y);
            if (cell.is_continuation()) continue;
            std::string g = tmp_screen.cell_utf8(x, y);
            line += g.empty() ? " " : g;
        }
        while (!line.empty() && line.back() == ' ') {
            line.pop_back();
        }
        snap.plain_lines.push_back(std::move(line));
    }
    return snap;
}

size_t PtyManager::active_count() const {
    size_t n = 0;
    for (const auto& [id, s] : sessions_) {
        if (s.alive) ++n;
    }
    return n;
}

std::vector<int> PtyManager::all_master_fds() const {
    std::vector<int> fds;
    fds.reserve(fd_to_pane_.size());
    for (const auto& [fd, pane_id] : fd_to_pane_) {
        fds.push_back(fd);
    }
    return fds;
}

} // namespace wh::daemon
