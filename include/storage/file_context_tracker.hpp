#pragma once
// MAKO Harness v4 (Track F2A): Linux inotify FileContextTracker
// Tracks (path, content_sha256, mtime_ns, size, last_read_turn) for agent-read files,
// watches live external edits via Linux inotify_init1(IN_NONBLOCK | IN_CLOEXEC), and
// deduplicates unchanged file rereads to a ~15-token stub instead of re-injecting full files.

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace wh::storage {

struct TrackedFileEntry {
    std::string path;
    std::string content_sha256;
    int64_t     mtime_ns       = 0;
    uint64_t    size           = 0;
    int64_t     last_read_turn = 0;
    int         watch_fd       = -1;
    bool        externally_dirty = false;
    std::string last_content;
};

struct ExternalFileChange {
    std::string path;
    uint32_t    mask    = 0;
    bool        deleted = false;
};

struct Unchanged {
    int64_t     last_turn = 0;
    std::string sha12;
    std::string dedup_stub; // compact ~15-token dedup notice
};

struct Changed {
    std::string unified_delta_summary;
    std::string prev_sha12;
    std::string new_sha12;
    int         lines_added   = 0;
    int         lines_removed = 0;
    bool        was_tracked   = false;
};

using RereadResult = std::variant<Unchanged, Changed>;

class FileContextTracker {
public:
    FileContextTracker();
    ~FileContextTracker();

    FileContextTracker(const FileContextTracker&)            = delete;
    FileContextTracker& operator=(const FileContextTracker&) = delete;
    FileContextTracker(FileContextTracker&&)                 = delete;
    FileContextTracker& operator=(FileContextTracker&&)      = delete;

    // True when the underlying Linux inotify instance initialized cleanly.
    bool is_watching_enabled() const { return inotify_fd_ >= 0; }
    int  inotify_fd() const { return inotify_fd_; }

    // Record a file read at the given turn, storing SHA-256 + mtime_ns + size and adding an inotify watch.
    bool record_read(const std::string& path, const std::string& content, int64_t turn);

    // Non-blocking read of pending Linux inotify events.
    // Returns deduplicated list of externally modified/deleted tracked paths.
    std::vector<ExternalFileChange> poll_external_changes();

    // Compare current_content against the last recorded read of path.
    // Returns Unchanged{last_turn, sha12, dedup_stub} when SHA-256 matches,
    // or Changed{unified_delta_summary, ...} when content changed or was not yet tracked.
    RereadResult check_reread(const std::string& path, const std::string& current_content) const;

    // Inspect a tracked entry (returns nullopt if path is not tracked).
    std::optional<TrackedFileEntry> get_tracked(const std::string& path) const;

    // Stop watching and remove a tracked file.
    void untrack(const std::string& path);

    size_t tracked_count() const;

private:
    static std::string normalize_path(const std::string& path);
    static bool        stat_file(const std::string& path, int64_t& out_mtime_ns, uint64_t& out_size);
    static std::string build_delta_summary(const std::string& path,
                                           int64_t            last_turn,
                                           const std::string& prev_sha12,
                                           const std::string& new_sha12,
                                           const std::string& prev_content,
                                           const std::string& curr_content,
                                           int&               out_added,
                                           int&               out_removed);

    mutable std::mutex                             mu_;
    int                                            inotify_fd_ = -1;
    std::unordered_map<std::string, TrackedFileEntry> files_;
    std::unordered_map<int, std::string>           wd_to_path_;
};

} // namespace wh::storage
