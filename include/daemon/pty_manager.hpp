#pragma once
// Real POSIX PTY Manager for mako-daemon (no -lutil, zero external dependencies).
// Uses posix_openpt + grantpt + unlockpt + ptsname_r + fork + setsid + TIOCSCTTY.

#include "tui/vt_backend.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

namespace wh::daemon {

inline constexpr size_t kDefaultScrollbackBytes = 256u * 1024u; // 256 KiB per pane
inline constexpr size_t kMaxPtyWriteQueueBytes  = 1024u * 1024u; // 1 MiB safety cap

// Bounded O(n) circular byte buffer for terminal scrollback history.
class RingScrollback {
public:
    explicit RingScrollback(size_t capacity = kDefaultScrollbackBytes);

    void        append(const char* data, size_t len);
    void        append(const std::string& data);
    std::string snapshot(size_t max_bytes = kDefaultScrollbackBytes) const;
    size_t      size() const { return size_; }
    size_t      capacity() const { return cap_; }
    void        clear();

private:
    std::vector<char> buf_;
    size_t            cap_  = kDefaultScrollbackBytes;
    size_t            head_ = 0; // oldest byte index
    size_t            size_ = 0;
};

struct PtySpawnSpec {
    std::string                        pane_id;
    std::vector<std::string>           cmd;  // defaults to {"/bin/sh"}
    std::string                        cwd;  // optional working directory
    uint16_t                           cols = 80;
    uint16_t                           rows = 24;
    std::map<std::string, std::string> env;  // extra env vars
};

struct PtySession {
    std::string    pane_id;
    int            master_fd    = -1;
    pid_t          child_pid    = -1;
    uint16_t       cols         = 80;
    uint16_t       rows         = 24;
    bool           alive        = false;
    int            exit_code    = 0;
    uint64_t       output_seq   = 0;
    RingScrollback scrollback{kDefaultScrollbackBytes};

    // Non-blocking outbound input queue (handles EAGAIN partial writes)
    std::string    write_queue;
    size_t         write_offset = 0;

    // Optional production virtual terminal emulator (LibVTermBackend by default)
    std::unique_ptr<wh::tui::VtBackend> vt;

    bool has_pending_write() const { return write_offset < write_queue.size(); }
};

struct VtScreenSnapshot {
    bool                     valid          = false;
    std::string              pane_id;
    int                      cols           = 0;
    int                      rows           = 0;
    int                      cursor_x       = 0;
    int                      cursor_y       = 0;
    bool                     cursor_visible = true;
    bool                     alt_screen     = false;
    std::vector<std::string> plain_lines;
};

struct PtyExitInfo {
    std::string pane_id;
    pid_t       pid       = -1;
    int         exit_code = 0;
};

class PtyManager {
public:
    using VtFactory = std::function<std::unique_ptr<wh::tui::VtBackend>(int cols, int rows, size_t max_scrollback)>;

    PtyManager() = default;
    ~PtyManager();

    PtyManager(const PtyManager&)            = delete;
    PtyManager& operator=(const PtyManager&) = delete;
    PtyManager(PtyManager&&)                 = delete;
    PtyManager& operator=(PtyManager&&)      = delete;

    // Optional pluggable VT backend factory (defaults to wh::tui::create_default_vt_backend).
    void set_vt_factory(VtFactory factory) { vt_factory_ = std::move(factory); }
    void set_vt_enabled(bool enabled) { vt_enabled_ = enabled; }
    bool vt_enabled() const { return vt_enabled_; }

    // Spawn a real PTY child process. Returns true on success.
    bool spawn(const PtySpawnSpec& spec,
               int& out_master_fd,
               pid_t& out_pid,
               std::string& out_error);

    // Non-blocking write to PTY master fd with internal EAGAIN retry queue.
    // Sets out_want_write=true when caller should arm EPOLLOUT on master_fd.
    bool write_input(const std::string& pane_id,
                     const char* data,
                     size_t len,
                     bool& out_want_write);

    // Drain pending writes when EPOLLOUT fires on master_fd.
    // Sets out_still_pending=true if more bytes remain to be written.
    bool flush_writes(int master_fd, bool& out_still_pending);

    // Non-blocking read from PTY master fd (up to max_bytes per turn).
    // Appends to scrollback, advances output_seq, and detects EOF/EIO.
    ssize_t read_output(int master_fd,
                        std::string& out_pane_id,
                        uint64_t& out_seq,
                        std::string& out_chunk,
                        bool& out_eof,
                        size_t max_bytes = 65536);

    // Close master_fd when EOF/EIO is observed while preserving scrollback.
    void detach_master_fd(int master_fd);

    // Send TIOCSWINSZ + SIGWINCH to pane PTY.
    bool resize(const std::string& pane_id, uint16_t cols, uint16_t rows);

    // Gracefully terminate (SIGHUP/SIGTERM -> SIGKILL fallback) and reap child.
    bool close_pane(const std::string& pane_id);

    // Non-blocking waitpid(-1, WNOHANG) loop -> guarantees 0 zombies.
    std::vector<PtyExitInfo> reap_children();

    // Cleanly terminate and reap all owned PTYs on daemon shutdown.
    void close_all();

    // Queries
    int               master_fd_for(const std::string& pane_id) const;
    bool              has_pending_write(int master_fd) const;
    const PtySession* find_by_pane(const std::string& pane_id) const;
    const PtySession* find_by_fd(int master_fd) const;
    bool              get_scrollback(const std::string& pane_id,
                                     size_t max_bytes,
                                     std::string& out_data,
                                     bool& out_alive,
                                     pid_t& out_pid) const;
    VtScreenSnapshot  snapshot_vt_screen(const std::string& pane_id) const;
    size_t            active_count() const;
    size_t            total_count() const { return sessions_.size(); }
    std::vector<int>  all_master_fds() const;

private:
    static int decode_wait_status(int status);
    void       terminate_and_reap(PtySession& s);

    bool                                        vt_enabled_ = true;
    VtFactory                                   vt_factory_;
    std::unordered_map<std::string, PtySession> sessions_;
    std::unordered_map<int, std::string>        fd_to_pane_;
    std::unordered_map<pid_t, std::string>      pid_to_pane_;
};

} // namespace wh::daemon
