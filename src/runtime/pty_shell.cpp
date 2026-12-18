#include "harness/pty_shell.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

namespace wh {

PtyShellManager::PtyShellManager() {
    // Background shell jobs stream raw PTY deltas directly; no libvterm cell grid needed.
    pty_.set_vt_enabled(false);
    if (::pipe2(wake_pipe_, O_CLOEXEC | O_NONBLOCK) != 0) {
        wake_pipe_[0] = -1;
        wake_pipe_[1] = -1;
    }
    pump_thread_ = std::thread([this]() { pump_loop(); });
}

PtyShellManager::~PtyShellManager() {
    stop_pump_.store(true, std::memory_order_release);
    wake_pump();
    if (pump_thread_.joinable()) {
        pump_thread_.join();
    }
    kill_all();
    if (wake_pipe_[0] >= 0) {
        ::close(wake_pipe_[0]);
        wake_pipe_[0] = -1;
    }
    if (wake_pipe_[1] >= 0) {
        ::close(wake_pipe_[1]);
        wake_pipe_[1] = -1;
    }
}

int64_t PtyShellManager::now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void PtyShellManager::wake_pump() {
    if (wake_pipe_[1] >= 0) {
        const char b = 'w';
        ssize_t r = ::write(wake_pipe_[1], &b, 1);
        (void)r;
    }
}

void PtyShellManager::drain_pty_output_locked(JobRecord& job) {
    if (job.master_fd < 0) return;

    // Drain up to 256 KiB per tick without blocking so noisy jobs never stall on the kernel PTY buffer
    constexpr size_t kMaxDrainPerTick = kMaxJobRingBytes;
    size_t drained = 0;
    while (drained < kMaxDrainPerTick && job.master_fd >= 0) {
        std::string pane_id;
        uint64_t seq = 0;
        std::string chunk;
        bool eof = false;
        const size_t budget = kMaxDrainPerTick - drained;
        ssize_t n = pty_.read_output(job.master_fd, pane_id, seq, chunk, eof,
                                     budget > 65536u ? 65536u : budget);
        if (!chunk.empty()) {
            job.unread_ring.append(chunk);
            job.bytes_read += chunk.size();
            drained += chunk.size();
        }
        if (eof) {
            pty_.detach_master_fd(job.master_fd);
            job.master_fd = -1;
            break;
        }
        if (n <= 0) {
            break;
        }
    }
}

void PtyShellManager::pump_job_locked(JobRecord& job) {
    if (!job.running) return;

    // Flush any pending queued stdin writes first
    if (job.master_fd >= 0 && pty_.has_pending_write(job.master_fd)) {
        bool still_pending = false;
        (void)pty_.flush_writes(job.master_fd, still_pending);
    }

    // Non-blocking drain of newly produced PTY output into bounded per-job ring buffer
    drain_pty_output_locked(job);

    // Peek child exit state for THIS EXACT PID using WNOWAIT (never steals other threads' children)
    if (job.pid > 0) {
        siginfo_t si{};
        int rc = ::waitid(P_PID, static_cast<id_t>(job.pid), &si, WEXITED | WNOHANG | WNOWAIT);
        if (rc == 0 && si.si_pid == job.pid) {
            // Drain any final bytes flushed right before process exit
            drain_pty_output_locked(job);

            int ec = 0;
            if (si.si_code == CLD_EXITED) {
                ec = si.si_status;
            } else if (si.si_code == CLD_KILLED || si.si_code == CLD_DUMPED) {
                ec = 128 + si.si_status;
            }

            // Reap the zombie child cleanly via PtyManager (instant waitpid on already-exited pid)
            (void)pty_.close_pane(job.job_id);
            job.master_fd = -1;
            job.running   = false;
            job.exit_code = ec;
        } else if (rc < 0 && errno == ECHILD) {
            drain_pty_output_locked(job);
            (void)pty_.close_pane(job.job_id);
            job.master_fd = -1;
            job.running   = false;
        }
    }
}

void PtyShellManager::pump_loop() {
    std::vector<struct pollfd> pfds;
    while (!stop_pump_.load(std::memory_order_acquire)) {
        pfds.clear();
        if (wake_pipe_[0] >= 0) {
            struct pollfd wp{};
            wp.fd     = wake_pipe_[0];
            wp.events = POLLIN;
            pfds.push_back(wp);
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            for (auto& [id, job] : jobs_) {
                if (job.running && job.master_fd >= 0) {
                    struct pollfd jp{};
                    jp.fd     = job.master_fd;
                    jp.events = POLLIN | (pty_.has_pending_write(job.master_fd) ? POLLOUT : 0);
                    pfds.push_back(jp);
                }
            }
        }

        if (!pfds.empty()) {
            int prc = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 100);
            (void)prc;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        // Drain wakeup pipe
        if (wake_pipe_[0] >= 0) {
            char drain_buf[64];
            while (::read(wake_pipe_[0], drain_buf, sizeof(drain_buf)) > 0) {}
        }

        if (stop_pump_.load(std::memory_order_acquire)) {
            break;
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            for (auto& [id, job] : jobs_) {
                if (job.running) {
                    pump_job_locked(job);
                }
            }
        }
    }
}

std::string PtyShellManager::start_job(const std::string& cmd,
                                       const std::string& cwd,
                                       std::string* err) {
    if (err) err->clear();
    std::string job_id;
    {
        std::lock_guard<std::mutex> lock(mu_);

        job_id = "bg_" + std::to_string(++next_id_);

        wh::daemon::PtySpawnSpec spec;
        spec.pane_id = job_id;
        spec.cwd     = cwd;
        spec.cols    = 120;
        spec.rows    = 36;
        if (cmd.empty()) {
            spec.cmd = {"/bin/sh"};
        } else {
            spec.cmd = {"/bin/sh", "-c", cmd};
        }

        int master_fd = -1;
        pid_t pid = -1;
        std::string spawn_err;
        if (!pty_.spawn(spec, master_fd, pid, spawn_err)) {
            if (err) *err = spawn_err;
            return {};
        }

        JobRecord rec;
        rec.job_id     = job_id;
        rec.command    = cmd.empty() ? "/bin/sh" : cmd;
        rec.cwd        = cwd;
        rec.master_fd  = master_fd;
        rec.pid        = pid;
        rec.running    = true;
        rec.exit_code  = 0;
        rec.started_ms = now_ms();
        rec.bytes_read = 0;

        job_order_.push_back(job_id);
        jobs_.emplace(job_id, std::move(rec));
    }
    wake_pump();
    return job_id;
}

bool PtyShellManager::poll_job(const std::string& job_id,
                               std::string& delta_out,
                               bool& running_out,
                               int& exit_code_out) {
    delta_out.clear();
    running_out   = false;
    exit_code_out = 0;

    std::lock_guard<std::mutex> lock(mu_);
    auto it = jobs_.find(job_id);
    if (it == jobs_.end()) return false;

    JobRecord& job = it->second;
    if (job.running) {
        pump_job_locked(job);
    }

    if (job.unread_ring.size() > 0) {
        delta_out = job.unread_ring.snapshot(kMaxJobRingBytes);
        job.unread_ring.clear();
    }

    running_out   = job.running;
    exit_code_out = job.exit_code;
    return true;
}

bool PtyShellManager::send_input(const std::string& job_id, const std::string& text) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = jobs_.find(job_id);
        if (it == jobs_.end()) return false;

        JobRecord& job = it->second;
        if (!job.running || job.master_fd < 0) return false;

        bool want_write = false;
        if (!pty_.write_input(job_id, text.data(), text.size(), want_write)) {
            return false;
        }
        if (want_write && job.master_fd >= 0) {
            bool still_pending = false;
            (void)pty_.flush_writes(job.master_fd, still_pending);
        }
        ok = true;
    }
    if (ok) wake_pump();
    return ok;
}

bool PtyShellManager::kill_job(const std::string& job_id) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = jobs_.find(job_id);
        if (it == jobs_.end()) return false;

        JobRecord& job = it->second;
        if (!job.running) return true;

        // Preserve natural exit code if child had already exited before kill_job was called
        int exit_code = 128 + SIGTERM;
        bool already_exited = false;
        if (job.pid > 0) {
            siginfo_t si{};
            if (::waitid(P_PID, static_cast<id_t>(job.pid), &si, WEXITED | WNOHANG | WNOWAIT) == 0 &&
                si.si_pid == job.pid) {
                already_exited = true;
                if (si.si_code == CLD_EXITED) {
                    exit_code = si.si_status;
                } else if (si.si_code == CLD_KILLED || si.si_code == CLD_DUMPED) {
                    exit_code = 128 + si.si_status;
                }
            }

            // ALWAYS signal the entire process group (-job.pid) with SIGTERM then SIGKILL
            // BEFORE reaping job.pid, so grandchildren ignoring SIGTERM can NEVER survive as orphans.
            (void)::kill(-job.pid, SIGHUP);
            (void)::kill(-job.pid, SIGTERM);
            if (!already_exited) {
                for (int i = 0; i < 20; ++i) {
                    siginfo_t check_si{};
                    if (::waitid(P_PID, static_cast<id_t>(job.pid), &check_si,
                                 WEXITED | WNOHANG | WNOWAIT) == 0 &&
                        check_si.si_pid == job.pid) {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            }
            (void)::kill(-job.pid, SIGKILL);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            (void)::kill(-job.pid, SIGKILL);
        }

        // Reap child and close master_fd via PtyManager
        (void)pty_.close_pane(job_id);
        job.master_fd = -1;
        job.running   = false;
        job.exit_code = exit_code;
    }
    wake_pump();
    return true;
}

std::vector<BgJobSummary> PtyShellManager::list_jobs() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<BgJobSummary> out;
    out.reserve(job_order_.size());
    for (const auto& id : job_order_) {
        auto it = jobs_.find(id);
        if (it == jobs_.end()) continue;
        const JobRecord& j = it->second;
        BgJobSummary s;
        s.job_id     = j.job_id;
        s.command    = j.command;
        s.cwd        = j.cwd;
        s.pid        = j.pid;
        s.running    = j.running;
        s.exit_code  = j.exit_code;
        s.started_ms = j.started_ms;
        s.bytes_read = j.bytes_read;
        out.push_back(std::move(s));
    }
    return out;
}

void PtyShellManager::kill_all() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<pid_t> active_pids;
        for (const auto& [id, job] : jobs_) {
            if (job.running && job.pid > 0) {
                active_pids.push_back(job.pid);
            }
        }
        // Send SIGTERM to all active process groups first, then ALWAYS SIGKILL before reaping
        for (pid_t pid : active_pids) {
            (void)::kill(-pid, SIGHUP);
            (void)::kill(-pid, SIGTERM);
        }
        if (!active_pids.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            for (pid_t pid : active_pids) {
                (void)::kill(-pid, SIGKILL);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            for (pid_t pid : active_pids) {
                (void)::kill(-pid, SIGKILL);
            }
        }
        pty_.close_all();
        for (auto& [id, job] : jobs_) {
            if (job.running) {
                job.running   = false;
                job.exit_code = 128 + SIGTERM;
            }
            job.master_fd = -1;
        }
    }
    wake_pump();
}

} // namespace wh
