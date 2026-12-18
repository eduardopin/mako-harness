#pragma once
// PTY Background Shell Manager for MAKO Harness v4.
// Reuses wh::daemon::PtyManager (real POSIX PTY, zero -lutil, zero external dependencies)
// to run interactive background shell jobs with continuous background PTY draining into a
// bounded 256 KiB per-job ring buffer, automatic reaping, interactive stdin,
// process-group SIGTERM -> SIGKILL termination, and guaranteed zero-orphan cleanup.

#include "daemon/pty_manager.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <thread>
#include <unordered_map>
#include <vector>

namespace wh {

struct BgJobSummary {
    std::string job_id;
    std::string command;
    std::string cwd;
    pid_t       pid        = -1;
    bool        running    = false;
    int         exit_code  = 0;
    int64_t     started_ms = 0;
    size_t      bytes_read = 0;
};

class PtyShellManager {
public:
    static constexpr size_t kMaxJobRingBytes = 256u * 1024u;

    PtyShellManager();
    ~PtyShellManager();

    PtyShellManager(const PtyShellManager&)            = delete;
    PtyShellManager& operator=(const PtyShellManager&) = delete;
    PtyShellManager(PtyShellManager&&)                 = delete;
    PtyShellManager& operator=(PtyShellManager&&)      = delete;

    // Launches a background interactive shell command in a real POSIX PTY.
    // Returns a job identifier ("bg_1", "bg_2", ...) on success, or "" on error.
    std::string start_job(const std::string& cmd,
                          const std::string& cwd = "",
                          std::string* err = nullptr);

    // Non-blocking poll of new PTY output since the last poll plus running/exit state.
    // Returns false if job_id is unknown.
    bool poll_job(const std::string& job_id,
                  std::string& delta_out,
                  bool& running_out,
                  int& exit_code_out);

    // Sends interactive stdin bytes to a running background PTY job.
    bool send_input(const std::string& job_id, const std::string& text);

    // Terminates the entire process group (SIGTERM -> SIGKILL) and cleanly reaps a background job.
    bool kill_job(const std::string& job_id);

    // Returns summaries of all jobs in creation order.
    std::vector<BgJobSummary> list_jobs() const;

    // Terminates and reaps all active jobs.
    void kill_all();

private:
    struct JobRecord {
        std::string                job_id;
        std::string                command;
        std::string                cwd;
        int                        master_fd  = -1;
        pid_t                      pid        = -1;
        bool                       running    = false;
        int                        exit_code  = 0;
        int64_t                    started_ms = 0;
        size_t                     bytes_read = 0;
        wh::daemon::RingScrollback unread_ring{kMaxJobRingBytes};
    };

    static int64_t now_ms();
    void wake_pump();
    void pump_loop();
    void drain_pty_output_locked(JobRecord& job);
    void pump_job_locked(JobRecord& job);

    mutable std::mutex                         mu_;
    wh::daemon::PtyManager                     pty_;
    uint64_t                                   next_id_ = 0;
    std::vector<std::string>                   job_order_;
    std::unordered_map<std::string, JobRecord> jobs_;

    int               wake_pipe_[2] = {-1, -1};
    std::atomic<bool> stop_pump_{false};
    std::thread       pump_thread_;
};

} // namespace wh
