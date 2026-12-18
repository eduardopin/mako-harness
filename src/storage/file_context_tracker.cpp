#include "storage/file_context_tracker.hpp"

#include "harness/sha256.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/inotify.h>
#endif

namespace fs = std::filesystem;

namespace wh::storage {

namespace {

#ifdef __linux__
constexpr uint32_t kWatchMask =
    IN_CLOSE_WRITE | IN_MODIFY | IN_MOVED_TO | IN_DELETE_SELF | IN_ATTRIB;
#endif

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t nl = text.find('\n', start);
        if (nl == std::string::npos) {
            if (start < text.size()) {
                lines.push_back(text.substr(start));
            }
            break;
        }
        lines.push_back(text.substr(start, nl - start));
        start = nl + 1;
        if (start == text.size()) break;
    }
    return lines;
}

std::string basename_of(const std::string& path) {
    const fs::path p(path);
    const std::string base = p.filename().string();
    return base.empty() ? path : base;
}

} // namespace

FileContextTracker::FileContextTracker() {
#ifdef __linux__
    inotify_fd_ = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
#else
    inotify_fd_ = -1;
#endif
}

FileContextTracker::~FileContextTracker() {
    std::lock_guard<std::mutex> lock(mu_);
    if (inotify_fd_ >= 0) {
        ::close(inotify_fd_);
        inotify_fd_ = -1;
    }
    wd_to_path_.clear();
    files_.clear();
}

std::string FileContextTracker::normalize_path(const std::string& path) {
    if (path.empty()) return {};
    std::error_code ec;
    const fs::path abs = fs::weakly_canonical(fs::path(path), ec);
    if (!ec && !abs.empty()) {
        return abs.string();
    }
    return fs::path(path).lexically_normal().string();
}

bool FileContextTracker::stat_file(const std::string& path,
                                   int64_t&           out_mtime_ns,
                                   uint64_t&          out_size) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) {
        return false;
    }
#ifdef _WIN32
    out_mtime_ns = static_cast<int64_t>(st.st_mtime) * 1000000000LL;
#else
    out_mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
                   static_cast<int64_t>(st.st_mtim.tv_nsec);
#endif
    out_size = static_cast<uint64_t>(st.st_size);
    return true;
}

std::string FileContextTracker::build_delta_summary(const std::string& path,
                                                    int64_t            last_turn,
                                                    const std::string& prev_sha12,
                                                    const std::string& new_sha12,
                                                    const std::string& prev_content,
                                                    const std::string& curr_content,
                                                    int&               out_added,
                                                    int&               out_removed) {
    const auto old_lines = split_lines(prev_content);
    const auto new_lines = split_lines(curr_content);

    size_t prefix = 0;
    const size_t min_len = std::min(old_lines.size(), new_lines.size());
    while (prefix < min_len && old_lines[prefix] == new_lines[prefix]) {
        ++prefix;
    }

    size_t old_end = old_lines.size();
    size_t new_end = new_lines.size();
    while (old_end > prefix && new_end > prefix &&
           old_lines[old_end - 1] == new_lines[new_end - 1]) {
        --old_end;
        --new_end;
    }

    out_removed = static_cast<int>(old_end - prefix);
    out_added   = static_cast<int>(new_end - prefix);

    const std::string base = basename_of(path);
    std::ostringstream oss;
    oss << "--- " << base << " (turn " << last_turn << " sha256:" << prev_sha12 << ")\n"
        << "+++ " << base << " (current sha256:" << new_sha12 << ")\n"
        << "@@ -" << (prefix + 1) << "," << out_removed
        << " +" << (prefix + 1) << "," << out_added
        << " @@ (+" << out_added << " -" << out_removed << " lines)\n";

    constexpr int kMaxPreviewLines = 40;
    int emitted = 0;
    for (size_t i = prefix; i < old_end; ++i) {
        if (emitted < kMaxPreviewLines) {
            oss << "-" << old_lines[i] << "\n";
            ++emitted;
        }
    }
    for (size_t i = prefix; i < new_end; ++i) {
        if (emitted < kMaxPreviewLines) {
            oss << "+" << new_lines[i] << "\n";
            ++emitted;
        }
    }
    const int total_diff = out_removed + out_added;
    if (total_diff > kMaxPreviewLines) {
        oss << "... (" << (total_diff - kMaxPreviewLines) << " more diff lines truncated)\n";
    }
    return oss.str();
}

bool FileContextTracker::record_read(const std::string& path,
                                     const std::string& content,
                                     int64_t            turn) {
    const std::string norm = normalize_path(path);
    if (norm.empty()) return false;

    const std::string sha = wh::Sha256::hash_hex(content, 64);
    int64_t  mtime_ns = 0;
    uint64_t size     = static_cast<uint64_t>(content.size());
    stat_file(norm, mtime_ns, size);

    std::lock_guard<std::mutex> lock(mu_);
    auto& entry = files_[norm];
    const int old_wd = entry.watch_fd;

    entry.path             = norm;
    entry.content_sha256   = sha;
    entry.mtime_ns         = mtime_ns;
    entry.size             = size;
    entry.last_read_turn   = turn;
    entry.externally_dirty = false;
    entry.last_content     = content;

#ifdef __linux__
    if (inotify_fd_ >= 0) {
        const int new_wd = ::inotify_add_watch(inotify_fd_, norm.c_str(), kWatchMask);
        if (new_wd >= 0) {
            if (old_wd >= 0 && old_wd != new_wd) {
                ::inotify_rm_watch(inotify_fd_, old_wd);
                wd_to_path_.erase(old_wd);
            }
            entry.watch_fd       = new_wd;
            wd_to_path_[new_wd]  = norm;
        }
    }
#endif
    return true;
}

std::vector<ExternalFileChange> FileContextTracker::poll_external_changes() {
    std::vector<ExternalFileChange> changes;
#ifdef __linux__
    std::lock_guard<std::mutex> lock(mu_);
    if (inotify_fd_ < 0) return changes;

    std::unordered_map<std::string, size_t> path_to_idx;
    alignas(struct inotify_event) char buf[8192];

    while (true) {
        const ssize_t n = ::read(inotify_fd_, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            // EAGAIN / EWOULDBLOCK -> drained all pending events
            break;
        }
        if (n == 0) break;

        ssize_t offset = 0;
        while (offset < n) {
            const auto* ev = reinterpret_cast<const struct inotify_event*>(buf + offset);
            offset += static_cast<ssize_t>(sizeof(struct inotify_event) + ev->len);

            auto wit = wd_to_path_.find(ev->wd);
            if (wit == wd_to_path_.end()) continue;
            const std::string tracked_path = wit->second;

            const bool is_deleted = (ev->mask & IN_DELETE_SELF) != 0;
            const bool is_change  = (ev->mask & (IN_CLOSE_WRITE | IN_MODIFY |
                                                 IN_MOVED_TO | IN_DELETE_SELF | IN_ATTRIB)) != 0;

            if (is_change) {
                auto fit = files_.find(tracked_path);
                if (fit != files_.end()) {
                    fit->second.externally_dirty = true;
                }

                auto idx_it = path_to_idx.find(tracked_path);
                if (idx_it == path_to_idx.end()) {
                    path_to_idx[tracked_path] = changes.size();
                    ExternalFileChange c;
                    c.path    = tracked_path;
                    c.mask    = ev->mask;
                    c.deleted = is_deleted;
                    changes.push_back(std::move(c));
                } else {
                    changes[idx_it->second].mask |= ev->mask;
                    changes[idx_it->second].deleted =
                        changes[idx_it->second].deleted || is_deleted;
                }
            }

            if ((ev->mask & IN_IGNORED) != 0 || is_deleted) {
                auto fit = files_.find(tracked_path);
                if (fit != files_.end() && fit->second.watch_fd == ev->wd) {
                    fit->second.watch_fd = -1;
                }
                wd_to_path_.erase(ev->wd);
            }
        }
    }
#endif
    return changes;
}

RereadResult FileContextTracker::check_reread(const std::string& path,
                                              const std::string& current_content) const {
    const std::string norm    = normalize_path(path);
    const std::string cur_sha = wh::Sha256::hash_hex(current_content, 64);
    const std::string sha12   = cur_sha.substr(0, 12);

    std::lock_guard<std::mutex> lock(mu_);
    auto it = files_.find(norm);
    if (it != files_.end() && it->second.content_sha256 == cur_sha) {
        Unchanged u;
        u.last_turn  = it->second.last_read_turn;
        u.sha12      = sha12;
        u.dedup_stub = "[unchanged: " + basename_of(norm) +
                       " sha256:" + sha12 +
                       " (last read turn " + std::to_string(u.last_turn) + ")]";
        return u;
    }

    Changed c;
    c.new_sha12 = sha12;
    if (it != files_.end()) {
        c.was_tracked = true;
        c.prev_sha12  = it->second.content_sha256.substr(0, 12);
        c.unified_delta_summary = build_delta_summary(
            norm,
            it->second.last_read_turn,
            c.prev_sha12,
            c.new_sha12,
            it->second.last_content,
            current_content,
            c.lines_added,
            c.lines_removed);
    } else {
        c.was_tracked = false;
        const auto lines = split_lines(current_content);
        c.lines_added = static_cast<int>(lines.size());
        c.unified_delta_summary =
            "[new/untracked: " + basename_of(norm) + " " +
            std::to_string(lines.size()) + " lines sha256:" + sha12 + "]";
    }
    return c;
}

std::optional<TrackedFileEntry> FileContextTracker::get_tracked(const std::string& path) const {
    const std::string norm = normalize_path(path);
    std::lock_guard<std::mutex> lock(mu_);
    auto it = files_.find(norm);
    if (it == files_.end()) return std::nullopt;
    return it->second;
}

void FileContextTracker::untrack(const std::string& path) {
    const std::string norm = normalize_path(path);
    std::lock_guard<std::mutex> lock(mu_);
    auto it = files_.find(norm);
    if (it == files_.end()) return;
#ifdef __linux__
    if (inotify_fd_ >= 0 && it->second.watch_fd >= 0) {
        ::inotify_rm_watch(inotify_fd_, it->second.watch_fd);
        wd_to_path_.erase(it->second.watch_fd);
    }
#endif
    files_.erase(it);
}

size_t FileContextTracker::tracked_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return files_.size();
}

} // namespace wh::storage
