#include "tools_internal.hpp"
#include "harness/parallel_search.hpp"
#include "harness/platform.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <regex>
#include <sstream>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#include <unordered_map>
#endif

namespace wh {

namespace {

std::filesystem::path resolve_ws_path(const std::string& workspace_dir, const std::string& target) {
    std::filesystem::path p(target);
    if (p.is_absolute()) return p;
    return std::filesystem::path(workspace_dir) / p;
}

// FIFOs and devices can block a speculative worker indefinitely or consume data.
std::ifstream open_regular_file(const std::filesystem::path& path, std::ios::openmode mode = std::ios::in) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return {};
    return std::ifstream(path, mode);
}

#ifdef _WIN32
struct WinDirTable {
    std::mutex mu;
    int next_id = 10000;
    std::unordered_map<int, std::filesystem::path> dirs;

    static WinDirTable& instance() {
        static WinDirTable tbl;
        return tbl;
    }

    int alloc(std::filesystem::path p) {
        std::lock_guard<std::mutex> lk(mu);
        int id = next_id++;
        dirs.emplace(id, std::move(p));
        return id;
    }

    bool lookup(int id, std::filesystem::path& out) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = dirs.find(id);
        if (it == dirs.end()) return false;
        out = it->second;
        return true;
    }

    void release_id(int id) {
        std::lock_guard<std::mutex> lk(mu);
        dirs.erase(id);
    }
};
#endif

struct ScopedFd {
    int fd = -1;
    ScopedFd() = default;
    explicit ScopedFd(int f) noexcept : fd(f) {}
    ~ScopedFd() { reset(); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& o) noexcept : fd(o.fd) { o.fd = -1; }
    ScopedFd& operator=(ScopedFd&& o) noexcept {
        if (this != &o) {
            reset();
            fd = o.fd;
            o.fd = -1;
        }
        return *this;
    }
    void reset(int new_fd = -1) noexcept {
        if (fd >= 0) {
#ifdef _WIN32
            WinDirTable::instance().release_id(fd);
#else
            ::close(fd);
#endif
        }
        fd = new_fd;
    }
    int release() noexcept {
        int f = fd;
        fd = -1;
        return f;
    }
    bool valid() const noexcept { return fd >= 0; }
};

bool split_workspace_rel_path(const std::string& workspace_dir,
                              const std::string& raw_target,
                              std::filesystem::path& out_ws_canon,
                              std::filesystem::path& out_rel_parent,
                              std::string& out_leaf,
                              std::string* err_out) {
    namespace fs = std::filesystem;
    if (workspace_dir.empty() || raw_target.empty() ||
        workspace_dir.find('\0') != std::string::npos ||
        raw_target.find('\0') != std::string::npos) {
        if (err_out) *err_out = "invalid path";
        return false;
    }
    std::error_code ec;
    fs::path ws_abs = fs::absolute(fs::path(workspace_dir), ec);
    if (ec) {
        if (err_out) *err_out = "cannot resolve workspace directory: " + ec.message();
        return false;
    }
    fs::path ws_canon = fs::weakly_canonical(ws_abs, ec);
    if (ec) {
        if (err_out) *err_out = "cannot canonicalize workspace directory: " + ec.message();
        return false;
    }
    ws_canon = ws_canon.lexically_normal();

    fs::path tgt(raw_target);
    fs::path rel;
    if (tgt.is_absolute()) {
        fs::path tgt_norm = tgt.lexically_normal();
        rel = tgt_norm.lexically_relative(ws_canon);
        if (rel.empty() || rel.is_absolute() || (*rel.begin()).string() == "..") {
            rel = tgt_norm.lexically_relative(ws_abs.lexically_normal());
        }
        if (rel.empty() || rel.is_absolute() || (*rel.begin()).string() == "..") {
            if (err_out) *err_out = "path escapes workspace: " + raw_target;
            return false;
        }
    } else {
        rel = tgt.lexically_normal();
    }

    std::vector<std::string> comps;
    for (const auto& c : rel) {
        const std::string s = c.string();
        if (s.empty() || s == ".") continue;
        if (s == ".." || s.find('/') != std::string::npos) {
            if (err_out) *err_out = "path escapes workspace: " + raw_target;
            return false;
        }
        comps.push_back(s);
    }
    if (comps.empty()) {
        if (err_out) *err_out = "invalid file path: " + raw_target;
        return false;
    }

    out_leaf = comps.back();
    out_rel_parent.clear();
    for (size_t i = 0; i + 1 < comps.size(); ++i) {
        out_rel_parent /= comps[i];
    }
    out_ws_canon = std::move(ws_canon);
    return true;
}

int open_dir_beneath_no_follow(const std::filesystem::path& workspace_root,
                               const std::filesystem::path& rel_parent_dir,
                               bool create_missing,
                               std::string* err_out = nullptr,
                               int* out_errno = nullptr,
                               mode_t mkdir_mode = 0755) {
    if (out_errno) *out_errno = 0;
#ifdef _WIN32
    (void)mkdir_mode;
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(workspace_root, ec) || ec) {
        if (out_errno) *out_errno = ENOENT;
        if (err_out) *err_out = "cannot open workspace root directory";
        return -1;
    }
    fs::path cur = workspace_root;
    for (const auto& comp_p : rel_parent_dir) {
        const std::string comp = comp_p.string();
        if (comp.empty() || comp == ".") continue;
        if (comp == ".." || comp.find('/') != std::string::npos || comp.find('\\') != std::string::npos) {
            if (out_errno) *out_errno = EINVAL;
            if (err_out) *err_out = "invalid parent directory component: " + comp;
            return -1;
        }
        cur /= comp;
        auto st = fs::symlink_status(cur, ec);
        if (!ec && fs::is_symlink(st)) {
            if (out_errno) *out_errno = EINVAL;
            if (err_out) *err_out = "refusing to traverse symlink directory component: " + comp;
            return -1;
        }
        if (ec || !fs::exists(st)) {
            if (create_missing) {
                ec.clear();
                fs::create_directory(cur, ec);
                if (ec) {
                    if (out_errno) *out_errno = EIO;
                    if (err_out) *err_out = "failed creating directory component '" + comp + "': " + ec.message();
                    return -1;
                }
            } else {
                if (out_errno) *out_errno = ENOENT;
                if (err_out) *err_out = "cannot open parent directory component '" + comp + "'";
                return -1;
            }
        } else if (!fs::is_directory(st)) {
            if (out_errno) *out_errno = ENOTDIR;
            if (err_out) *err_out = "parent component is not a directory: " + comp;
            return -1;
        }
    }
    return WinDirTable::instance().alloc(std::move(cur));
#else
    ScopedFd cur(::open(workspace_root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!cur.valid()) {
        const int e = errno;
        if (out_errno) *out_errno = e;
        if (err_out) *err_out = "cannot open workspace root directory: " + std::string(std::strerror(e));
        return -1;
    }

    for (const auto& comp_p : rel_parent_dir) {
        const std::string comp = comp_p.string();
        if (comp.empty() || comp == ".") continue;
        if (comp == ".." || comp.find('/') != std::string::npos) {
            if (out_errno) *out_errno = EINVAL;
            if (err_out) *err_out = "invalid parent directory component: " + comp;
            return -1;
        }
        int next = ::openat(cur.fd, comp.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) {
            int e = errno;
            if (e == ENOTDIR) {
                // On Linux, openat(O_DIRECTORY | O_NOFOLLOW) on a symlink returns ENOTDIR instead of ELOOP.
                struct stat cst{};
                if (::fstatat(cur.fd, comp.c_str(), &cst, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(cst.st_mode)) {
                    e = ELOOP;
                }
            }
            if (e == ELOOP) {
                if (out_errno) *out_errno = e;
                if (err_out) *err_out = "refusing to traverse symlink directory component: " + comp;
                return -1;
            }
            if (e == ENOENT && create_missing) {
                if (::mkdirat(cur.fd, comp.c_str(), mkdir_mode) != 0 && errno != EEXIST) {
                    const int me = errno;
                    if (out_errno) *out_errno = me;
                    if (err_out) *err_out = "failed creating directory component '" + comp + "': " + std::strerror(me);
                    return -1;
                }
                next = ::openat(cur.fd, comp.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (next < 0) {
                    int re = errno;
                    if (re == ENOTDIR) {
                        struct stat cst{};
                        if (::fstatat(cur.fd, comp.c_str(), &cst, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(cst.st_mode)) {
                            re = ELOOP;
                        }
                    }
                    if (out_errno) *out_errno = re;
                    if (err_out) {
                        *err_out = (re == ELOOP)
                                       ? ("refusing to traverse symlink directory component: " + comp)
                                       : ("failed opening directory component '" + comp + "': " + std::strerror(re));
                    }
                    return -1;
                }
            } else {
                if (out_errno) *out_errno = e;
                if (err_out) *err_out = "cannot open parent directory component '" + comp + "': " + std::strerror(e);
                return -1;
            }
        }
        cur.reset(next);
    }
    return cur.release();
#endif
}

#ifndef _WIN32
bool read_all_from_fd(int fd, std::string& out, std::string* err_out) {
    out.clear();
    char buf[16384];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (err_out) *err_out = "failed reading file: " + std::string(std::strerror(errno));
            return false;
        }
        if (n == 0) break;
        out.append(buf, static_cast<size_t>(n));
    }
    return true;
}
#endif

bool read_file_at_no_follow(int dirfd,
                            const std::string& leaf_name,
                            std::string& out_content,
                            bool& out_existed,
                            mode_t& out_mode,
                            std::string* err_out) {
    out_content.clear();
    out_existed = false;
    out_mode    = 0644;
#ifdef _WIN32
    namespace fs = std::filesystem;
    fs::path dir_path;
    if (!WinDirTable::instance().lookup(dirfd, dir_path)) {
        if (err_out) *err_out = "invalid directory handle";
        return false;
    }
    const fs::path full = dir_path / leaf_name;
    std::error_code ec;
    auto st = fs::symlink_status(full, ec);
    if (ec || !fs::exists(st)) return true;
    if (fs::is_symlink(st)) {
        if (err_out) *err_out = "refusing to overwrite symlink: " + leaf_name;
        return false;
    }
    if (fs::is_directory(st)) {
        if (err_out) *err_out = "target path is a directory: " + leaf_name;
        return false;
    }
    if (!fs::is_regular_file(st)) {
        if (err_out) *err_out = "target path is not a regular file: " + leaf_name;
        return false;
    }
    std::ifstream ifs(full, std::ios::binary);
    if (!ifs) {
        if (err_out) *err_out = "cannot open file '" + leaf_name + "'";
        return false;
    }
    out_content.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    out_existed = true;
    return true;
#else
    struct stat st{};
    if (::fstatat(dirfd, leaf_name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) return true;
        if (err_out) *err_out = "cannot stat file '" + leaf_name + "': " + std::strerror(errno);
        return false;
    }
    if (S_ISLNK(st.st_mode)) {
        if (err_out) *err_out = "refusing to overwrite symlink: " + leaf_name;
        return false;
    }
    if (S_ISDIR(st.st_mode)) {
        if (err_out) *err_out = "target path is a directory: " + leaf_name;
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        if (err_out) *err_out = "target path is not a regular file: " + leaf_name;
        return false;
    }

    ScopedFd fd(::openat(dirfd, leaf_name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (!fd.valid()) {
        if (errno == ENOENT) return true;
        if (errno == ELOOP) {
            if (err_out) *err_out = "refusing to overwrite symlink: " + leaf_name;
            return false;
        }
        if (err_out) *err_out = "cannot open file '" + leaf_name + "': " + std::strerror(errno);
        return false;
    }

    struct stat fd_st{};
    if (::fstat(fd.fd, &fd_st) != 0) {
        if (err_out) *err_out = "fstat failed on '" + leaf_name + "': " + std::strerror(errno);
        return false;
    }
    if (!S_ISREG(fd_st.st_mode)) {
        if (err_out) *err_out = "target path is not a regular file: " + leaf_name;
        return false;
    }
    out_mode = static_cast<mode_t>(fd_st.st_mode & 0777);
    if (!read_all_from_fd(fd.fd, out_content, err_out)) {
        return false;
    }
    out_existed = true;
    return true;
#endif
}

bool atomic_write_at_cas(int dirfd,
                         const std::string& leaf_name,
                         const std::string& new_content,
                         const std::string& expected_before_sha256,
                         bool require_nonexistent,
                         std::string* err_out,
                         mode_t default_mode = 0644) {
    static std::atomic<uint64_t> tmp_seq{0};
#ifdef _WIN32
    (void)default_mode;
    namespace fs = std::filesystem;
    fs::path dir_path;
    if (!WinDirTable::instance().lookup(dirfd, dir_path)) {
        if (err_out) *err_out = "invalid directory handle";
        return false;
    }
    const fs::path target = dir_path / leaf_name;
    std::error_code ec;
    auto st = fs::symlink_status(target, ec);
    const bool exists_now = (!ec && fs::exists(st));
    if (exists_now) {
        if (fs::is_symlink(st)) {
            if (err_out) *err_out = "refusing to overwrite symlink: " + leaf_name;
            return false;
        }
        if (fs::is_directory(st)) {
            if (err_out) *err_out = "target path is a directory: " + leaf_name;
            return false;
        }
        if (!fs::is_regular_file(st)) {
            if (err_out) *err_out = "target path is not a regular file: " + leaf_name;
            return false;
        }
        if (require_nonexistent) {
            if (err_out) *err_out = "Conflict: file already exists: " + leaf_name;
            return false;
        }
        if (!expected_before_sha256.empty()) {
            std::ifstream ifs(target, std::ios::binary);
            std::string live_content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            if (Sha256::hash_hex(live_content) != expected_before_sha256) {
                if (err_out) *err_out = "Conflict: file modified concurrently on disk (SHA-256 conflict: " + leaf_name + ")";
                return false;
            }
        }
    } else if (!expected_before_sha256.empty() && !require_nonexistent) {
        if (err_out) *err_out = "Conflict: file disappeared: " + leaf_name;
        return false;
    }

    const std::string tmp_name = "." + leaf_name + ".mako.tmp." +
                                 std::to_string(static_cast<uint64_t>(::_getpid())) + "." +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    const fs::path tmp_path = dir_path / tmp_name;
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            if (err_out) *err_out = "cannot create temp file for atomic write";
            return false;
        }
        if (!new_content.empty()) {
            ofs.write(new_content.data(), static_cast<std::streamsize>(new_content.size()));
        }
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            fs::remove(tmp_path, ec);
            if (err_out) *err_out = "failed writing temp file";
            return false;
        }
    }
    ec.clear();
    fs::rename(tmp_path, target, ec);
    if (ec) {
        // On Windows, rename over existing file can fail on some FS; remove & retry
        std::error_code rm_ec;
        fs::remove(target, rm_ec);
        ec.clear();
        fs::rename(tmp_path, target, ec);
        if (ec) {
            fs::remove(tmp_path, rm_ec);
            if (err_out) *err_out = "atomic rename failed: " + ec.message();
            return false;
        }
    }
    return true;
#else
    mode_t mode = default_mode;
    struct stat st{};
    if (::fstatat(dirfd, leaf_name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISLNK(st.st_mode)) {
            if (err_out) *err_out = "refusing to overwrite symlink: " + leaf_name;
            return false;
        }
        if (S_ISDIR(st.st_mode)) {
            if (err_out) *err_out = "target path is a directory: " + leaf_name;
            return false;
        }
        if (!S_ISREG(st.st_mode)) {
            if (err_out) *err_out = "target path is not a regular file: " + leaf_name;
            return false;
        }
        if (require_nonexistent) {
            if (err_out) {
                *err_out = "Conflict: file modified concurrently on disk (conflict: file already exists: " +
                           leaf_name + ")";
            }
            return false;
        }
        mode = static_cast<mode_t>(st.st_mode & 0777);
    } else if (errno == ENOENT) {
        if (!expected_before_sha256.empty() && !require_nonexistent) {
            if (err_out) {
                *err_out = "Conflict: file modified concurrently on disk (conflict: file disappeared: " +
                           leaf_name + ")";
            }
            return false;
        }
    } else {
        if (err_out) *err_out = "cannot stat target file '" + leaf_name + "': " + std::strerror(errno);
        return false;
    }

    const std::string tmp_name = "." + leaf_name + ".mako.tmp." +
                                 std::to_string(static_cast<uint64_t>(::getpid())) + "." +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));

    const int tmp_fd = ::openat(dirfd, tmp_name.c_str(),
                                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (tmp_fd < 0) {
        if (err_out) *err_out = "cannot create temp file for atomic write: " + std::string(std::strerror(errno));
        return false;
    }

    size_t written = 0;
    while (written < new_content.size()) {
        const ssize_t n = ::write(tmp_fd, new_content.data() + written, new_content.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            const int saved = errno;
            ::close(tmp_fd);
            ::unlinkat(dirfd, tmp_name.c_str(), 0);
            if (err_out) *err_out = "failed writing temp file: " + std::string(std::strerror(saved));
            return false;
        }
        written += static_cast<size_t>(n);
    }

    if (::fchmod(tmp_fd, mode) != 0) {
        const int saved = errno;
        ::close(tmp_fd);
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        if (err_out) *err_out = "fchmod failed: " + std::string(std::strerror(saved));
        return false;
    }
    if (::fsync(tmp_fd) != 0) {
        const int saved = errno;
        ::close(tmp_fd);
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        if (err_out) *err_out = "fsync failed: " + std::string(std::strerror(saved));
        return false;
    }
    if (::close(tmp_fd) != 0) {
        const int saved = errno;
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        if (err_out) *err_out = "close failed: " + std::string(std::strerror(saved));
        return false;
    }

    // Final CAS + symlink check immediately before renameat inside the pinned dirfd.
    struct stat st_pre{};
    if (::fstatat(dirfd, leaf_name.c_str(), &st_pre, AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISLNK(st_pre.st_mode)) {
            ::unlinkat(dirfd, tmp_name.c_str(), 0);
            if (err_out) *err_out = "refusing to overwrite symlink: " + leaf_name;
            return false;
        }
        if (S_ISDIR(st_pre.st_mode)) {
            ::unlinkat(dirfd, tmp_name.c_str(), 0);
            if (err_out) *err_out = "target path is a directory: " + leaf_name;
            return false;
        }
        if (!S_ISREG(st_pre.st_mode)) {
            ::unlinkat(dirfd, tmp_name.c_str(), 0);
            if (err_out) *err_out = "target path is not a regular file: " + leaf_name;
            return false;
        }
        if (require_nonexistent) {
            ::unlinkat(dirfd, tmp_name.c_str(), 0);
            if (err_out) {
                *err_out = "Conflict: file modified concurrently on disk (conflict: file created concurrently: " +
                           leaf_name + ")";
            }
            return false;
        }
    } else if (errno == ENOENT) {
        if (!expected_before_sha256.empty() && !require_nonexistent) {
            ::unlinkat(dirfd, tmp_name.c_str(), 0);
            if (err_out) {
                *err_out = "Conflict: file modified concurrently on disk (conflict: file disappeared: " +
                           leaf_name + ")";
            }
            return false;
        }
    } else {
        const int saved = errno;
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        if (err_out) *err_out = "cannot re-stat target file before rename: " + std::string(std::strerror(saved));
        return false;
    }

    if (!expected_before_sha256.empty() && !require_nonexistent) {
        ScopedFd live_fd(::openat(dirfd, leaf_name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        if (!live_fd.valid()) {
            const int saved = errno;
            ::unlinkat(dirfd, tmp_name.c_str(), 0);
            if (err_out) {
                *err_out = (saved == ELOOP)
                               ? ("refusing to overwrite symlink: " + leaf_name)
                               : ("Conflict: file modified concurrently on disk (conflict: " +
                                  std::string(std::strerror(saved)) + ")");
            }
            return false;
        }
        std::string live_content;
        std::string rerr;
        if (!read_all_from_fd(live_fd.fd, live_content, &rerr)) {
            ::unlinkat(dirfd, tmp_name.c_str(), 0);
            if (err_out) *err_out = rerr;
            return false;
        }
        live_fd.reset();
        const std::string live_sha = Sha256::hash_hex(live_content);
        if (live_sha != expected_before_sha256) {
            ::unlinkat(dirfd, tmp_name.c_str(), 0);
            if (err_out) {
                *err_out = "Conflict: file modified concurrently on disk (SHA-256 conflict: " +
                           leaf_name + ")";
            }
            return false;
        }
    }

    if (::renameat(dirfd, tmp_name.c_str(), dirfd, leaf_name.c_str()) != 0) {
        const int saved = errno;
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        if (err_out) *err_out = "atomic rename failed: " + std::string(std::strerror(saved));
        return false;
    }

    if (::fsync(dirfd) != 0 && errno != EINVAL && errno != ENOTSUP) {
        if (err_out) *err_out = "parent directory fsync failed: " + std::string(std::strerror(errno));
        return false;
    }
    return true;
#endif
}

bool ensure_private_artifact_dir_nosymlink(const std::filesystem::path& ws) {
#ifdef _WIN32
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path p_mako = ws / ".mako";
    auto st1 = fs::symlink_status(p_mako, ec);
    if (!ec && fs::exists(st1)) {
        if (fs::is_symlink(st1) || !fs::is_directory(st1)) return false;
    } else {
        ec.clear();
        fs::create_directory(p_mako, ec);
        if (ec) return false;
    }
    const fs::path p_art = p_mako / "artifacts";
    auto st2 = fs::symlink_status(p_art, ec);
    if (!ec && fs::exists(st2)) {
        if (fs::is_symlink(st2) || !fs::is_directory(st2)) return false;
    } else {
        ec.clear();
        fs::create_directory(p_art, ec);
        if (ec) return false;
    }
    return true;
#else
    struct stat st{};
    const std::filesystem::path p_mako = ws / ".mako";
    if (::lstat(p_mako.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return false;
    } else {
        if (::mkdir(p_mako.c_str(), 0700) != 0 && errno != EEXIST) return false;
        if (::lstat(p_mako.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return false;
    }
    const std::filesystem::path p_art = p_mako / "artifacts";
    if (::lstat(p_art.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return false;
    } else {
        if (::mkdir(p_art.c_str(), 0700) != 0 && errno != EEXIST) return false;
        if (::lstat(p_art.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return false;
    }
    return true;
#endif
}

} // namespace

bool create_private_file(const std::filesystem::path& path, const std::string& content,
                         std::string* err_out) {
    std::error_code ec;
    const auto absolute = std::filesystem::absolute(path, ec);
    if (ec || !absolute.has_filename() || absolute.string().find('\0') != std::string::npos) return false;
    for (const auto& part : absolute) if (part == "..") return false;
    ScopedFd dir(open_dir_beneath_no_follow(absolute.root_path(), absolute.relative_path().parent_path(),
                                             true, err_out, nullptr, 0700));
    return dir.valid() && atomic_write_at_cas(dir.fd, absolute.filename().string(), content,
                                               {}, true, err_out, 0600);
}

bool tools_detail::store_command_artifact(const std::string& workspace_dir, const std::string& sha12,
                                          const std::string& output) {
    const std::filesystem::path ws(workspace_dir.empty() ? "." : workspace_dir);
    if (!ensure_private_artifact_dir_nosymlink(ws)) return false;
    std::filesystem::path ws_canon, rel_parent;
    std::string art_leaf;
    if (!split_workspace_rel_path(ws.string(), ".mako/artifacts/" + sha12 + ".txt",
                                  ws_canon, rel_parent, art_leaf, nullptr)) return false;
    ScopedFd art_dirfd(open_dir_beneath_no_follow(ws_canon, rel_parent, /*create_missing=*/false));
    return art_dirfd.valid() &&
           atomic_write_at_cas(art_dirfd.fd, art_leaf, output, "", false, nullptr, 0600);
}

ToolResult ToolRegistry::read_file(const std::string& path, int start_line, int end_line) const {
    ToolResult tr;
    tr.name = "read_file";
    tr.command_hint = "read_file " + path;

    if (!SafetyPolicy::is_path_within_workspace(workspace_dir_, path)) {
        tr.exit_code = 2;
        tr.output = "Error: path escapes workspace: " + path;
        return tr;
    }
    std::filesystem::path full = resolve_ws_path(workspace_dir_, path);
    auto in = open_regular_file(full);
    if (!in.is_open()) {
        tr.exit_code = 1;
        tr.output = "Error: cannot open file: " + path;
        return tr;
    }

    constexpr size_t kMaxReadFileBytes = 32768u;
    int s = std::max(1, start_line);
    std::ostringstream oss;
    std::string line;
    int line_no = 0;
    int last_emitted_line = s - 1;
    size_t emitted_bytes = 0;
    bool truncated = false;
    while (std::getline(in, line)) {
        ++line_no;
        if (line_no < s) continue;
        if (end_line > 0 && line_no > end_line) break;
        if (truncated) continue;
        const size_t add_len = line.size() + 10u;
        if (emitted_bytes > 0 && emitted_bytes + add_len > kMaxReadFileBytes) {
            truncated = true;
            continue;
        }
        oss << line_no << ": " << line << "\n";
        emitted_bytes += add_len;
        last_emitted_line = line_no;
    }
    if (truncated) {
        oss << "... [truncado em 32 KiB na linha " << last_emitted_line << " de " << line_no
            << " — use read_file(\"" << path << "\", start_line=" << (last_emitted_line + 1)
            << ", end_line=" << (last_emitted_line + 250) << ") para continuar]\n";
    }
    tr.exit_code = 0;
    tr.output = oss.str();
    return tr;
}

ToolResult ToolRegistry::read_file_hashline(const std::string& path, int start_line, int end_line) const {
    ToolResult tr;
    tr.name = "read_file_hashline";
    tr.command_hint = "read_file_hashline " + path;

    if (!SafetyPolicy::is_path_within_workspace(workspace_dir_, path)) {
        tr.exit_code = 2;
        tr.output = "Error: path escapes workspace: " + path;
        return tr;
    }
    std::filesystem::path full = resolve_ws_path(workspace_dir_, path);
    auto in = open_regular_file(full, std::ios::binary);
    if (!in.is_open()) {
        tr.exit_code = 1;
        tr.output = "Error: cannot open file: " + path;
        return tr;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string raw = ss.str();
    const std::string file_sha12 = compute_content_sha12(raw);
    const std::string body = format_hashline_slice(raw, start_line, end_line, /*max_lines=*/300);
    tr.exit_code = 0;
    std::ostringstream out;
    out << "[hashline file=\"" << path << "\" sha12=" << file_sha12 << "]\n" << body;
    tr.output = out.str();
    return tr;
}

EditFileResult ToolRegistry::edit_file_hashline(const std::string& path,
                                                const std::vector<HashlineEditOp>& edits,
                                                bool preview_only,
                                                const std::string& expected_sha12) const {
    EditFileResult er;
    if (!SafetyPolicy::is_path_within_workspace(workspace_dir_, path)) {
        er.error = "path escapes workspace: " + path;
        return er;
    }
    if (edits.empty()) {
        er.error = "edits list must not be empty";
        return er;
    }

    std::filesystem::path ws_canon, rel_parent;
    std::string leaf;
    if (!split_workspace_rel_path(workspace_dir_, path, ws_canon, rel_parent, leaf, &er.error)) {
        return er;
    }

    int dir_errno = 0;
    ScopedFd dirfd(open_dir_beneath_no_follow(ws_canon, rel_parent, /*create_missing=*/false, &er.error, &dir_errno));
    if (!dirfd.valid()) {
        return er;
    }

    std::string before;
    bool existed = false;
    mode_t mode = 0644;
    if (!read_file_at_no_follow(dirfd.fd, leaf, before, existed, mode, &er.error)) {
        return er;
    }
    if (!existed) {
        er.error = "cannot open file for reading: " + path;
        return er;
    }

    HashlineApplyResult hres = apply_hashline_edits(before, edits, expected_sha12);
    if (!hres.ok) {
        er.error = hres.error;
        return er;
    }

    er.diff = compute_file_diff(path, before, hres.content);
    er.diff.is_new_file = false;
    er.diff.applied     = false;
    if (!preview_only) {
        std::string werr;
        if (!atomic_write_at_cas(dirfd.fd, leaf, hres.content, er.diff.before_sha256,
                                 /*require_nonexistent=*/false, &werr, mode)) {
            er.error = werr.empty() ? ("failed writing file: " + path) : werr;
            return er;
        }
        er.applied      = true;
        er.diff.applied = true;
        for (auto& h : er.diff.hunks) {
            h.decision = HunkDecision::Accepted;
        }
    }
    er.ok = true;
    return er;
}

bool ToolRegistry::apply_diff(const FileDiff& diff, std::string* err_out) const {
    if (diff.path.empty()) {
        if (err_out) *err_out = "diff path must not be empty";
        return false;
    }
    if (!SafetyPolicy::is_path_within_workspace(workspace_dir_, diff.path)) {
        if (err_out) *err_out = "path outside workspace: " + diff.path;
        return false;
    }

    size_t n_accepted = 0;
    size_t n_rejected = 0;
    size_t n_pending  = 0;
    for (const auto& h : diff.hunks) {
        if (h.decision == HunkDecision::Accepted) ++n_accepted;
        else if (h.decision == HunkDecision::Rejected) ++n_rejected;
        else ++n_pending;
    }

    std::string content_to_write;
    if (diff.hunks.empty() || (n_rejected == 0 && (n_accepted == 0 || n_pending == 0))) {
        // Either all hunks are Accepted, or none have been individually decided yet (all Pending):
        // applying the diff writes diff.after_content (never silently clobbering with before_content).
        content_to_write = diff.after_content;
    } else if (n_accepted > 0) {
        // Selective hunk application: apply only explicitly Accepted hunks.
        content_to_write = apply_accepted_hunks(diff);
    } else {
        // At least one hunk was explicitly Rejected and zero Accepted.
        if (err_out) *err_out = "no accepted hunks to apply for " + diff.path;
        return false;
    }

    std::filesystem::path ws_canon, rel_parent;
    std::string leaf;
    if (!split_workspace_rel_path(workspace_dir_, diff.path, ws_canon, rel_parent, leaf, err_out)) {
        return false;
    }

    const bool allow_create_parent = diff.is_new_file || diff.before_content.empty();
    int dir_errno = 0;
    ScopedFd dirfd(open_dir_beneath_no_follow(ws_canon, rel_parent, allow_create_parent, err_out, &dir_errno));
    if (!dirfd.valid()) {
        if (!allow_create_parent && dir_errno == ENOENT && err_out) {
            *err_out = "Conflict: file modified concurrently on disk (conflict: parent directory disappeared: " +
                       diff.path + ")";
        }
        return false;
    }

    bool require_nonexistent = diff.is_new_file;
    std::string expected_sha;
    if (!diff.is_new_file) {
#ifdef _WIN32
        std::filesystem::path dpath;
        std::error_code sec;
        if (WinDirTable::instance().lookup(dirfd.fd, dpath) &&
            std::filesystem::exists(std::filesystem::symlink_status(dpath / leaf, sec)) && !sec) {
            expected_sha =
                !diff.before_sha256.empty() ? diff.before_sha256 : Sha256::hash_hex(diff.before_content);
        } else {
            if (!diff.before_content.empty()) {
                if (err_out) {
                    *err_out = "Conflict: file modified concurrently on disk (conflict: file disappeared: " +
                               diff.path + ")";
                }
                return false;
            }
            require_nonexistent = true;
        }
#else
        struct stat st{};
        if (::fstatat(dirfd.fd, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
            expected_sha =
                !diff.before_sha256.empty() ? diff.before_sha256 : Sha256::hash_hex(diff.before_content);
        } else if (errno == ENOENT) {
            if (!diff.before_content.empty()) {
                if (err_out) {
                    *err_out = "Conflict: file modified concurrently on disk (conflict: file disappeared: " +
                               diff.path + ")";
                }
                return false;
            }
            // Manually constructed FileDiff with empty before_content targeting a new file.
            require_nonexistent = true;
        } else {
            if (err_out) {
                *err_out = "cannot stat target file '" + diff.path + "': " + std::strerror(errno);
            }
            return false;
        }
#endif
    }

    return atomic_write_at_cas(dirfd.fd, leaf, content_to_write, expected_sha, require_nonexistent, err_out);
}

EditFileResult ToolRegistry::edit_file(const std::string& path,
                                       const std::string& target,
                                       const std::string& replacement,
                                       bool preview_only) const {
    EditFileResult er;
    if (!SafetyPolicy::is_path_within_workspace(workspace_dir_, path)) {
        er.error = "path escapes workspace: " + path;
        return er;
    }
    if (target.empty()) {
        er.error = "target text must not be empty";
        return er;
    }

    std::filesystem::path ws_canon, rel_parent;
    std::string leaf;
    if (!split_workspace_rel_path(workspace_dir_, path, ws_canon, rel_parent, leaf, &er.error)) {
        return er;
    }

    ScopedFd dirfd(open_dir_beneath_no_follow(ws_canon, rel_parent, /*create_missing=*/false, &er.error));
    if (!dirfd.valid()) {
        return er;
    }

    std::string before;
    bool existed = false;
    mode_t mode = 0644;
    if (!read_file_at_no_follow(dirfd.fd, leaf, before, existed, mode, &er.error)) {
        return er;
    }
    if (!existed) {
        er.error = "cannot open file for reading: " + path;
        return er;
    }

    auto pos = before.find(target);
    if (pos == std::string::npos) {
        // Give an actionable recovery hint so local models fix target drift in 1 turn instead of looping.
        std::string first_line;
        size_t ls = 0;
        while (ls < target.size()) {
            size_t le = target.find('\n', ls);
            std::string seg = target.substr(ls, le == std::string::npos ? std::string::npos : (le - ls));
            size_t a = seg.find_first_not_of(" \t\r");
            if (a != std::string::npos) {
                size_t b = seg.find_last_not_of(" \t\r");
                first_line = seg.substr(a, b - a + 1);
                break;
            }
            if (le == std::string::npos) break;
            ls = le + 1;
        }
        std::string hint;
        if (!first_line.empty()) {
            std::string probe = first_line.substr(0, std::min<size_t>(first_line.size(), 28));
            size_t line_no = 1;
            size_t cur = 0;
            while (cur < before.size()) {
                size_t nl = before.find('\n', cur);
                std::string line = before.substr(cur, nl == std::string::npos ? std::string::npos : (nl - cur));
                if (line.find(probe) != std::string::npos) {
                    if (line.size() > 100) line = line.substr(0, 100) + "...";
                    hint = " (closest match at line " + std::to_string(line_no) + ": `" + line +
                           "`; re-read with read_file or use edit_file_hashline / write_file)";
                    break;
                }
                if (nl == std::string::npos) break;
                cur = nl + 1;
                ++line_no;
            }
        }
        if (hint.empty()) {
            hint = " (re-read the file with read_file or use edit_file_hashline / write_file)";
        }
        er.error = "target text not found in " + path + hint;
        return er;
    }
    auto second = before.find(target, pos + 1);
    if (second != std::string::npos) {
        size_t count = 1;
        size_t scan = pos + 1;
        while ((scan = before.find(target, scan)) != std::string::npos) {
            ++count;
            scan += 1;
        }
        er.error = "Ambiguous target in " + path + ": matched " + std::to_string(count) +
                   " occurrences. Include more surrounding lines for a unique match or use edit_file_hashline.";
        return er;
    }

    std::string after = before;
    after.replace(pos, target.size(), replacement);

    er.diff = compute_file_diff(path, before, after);
    er.diff.is_new_file = false;
    er.diff.applied     = false;
    if (!preview_only) {
        std::string werr;
        if (!atomic_write_at_cas(dirfd.fd, leaf, after, er.diff.before_sha256,
                                 /*require_nonexistent=*/false, &werr, mode)) {
            er.error = werr.empty() ? ("failed writing file: " + path) : werr;
            return er;
        }
        er.applied      = true;
        er.diff.applied = true;
        for (auto& h : er.diff.hunks) {
            h.decision = HunkDecision::Accepted;
        }
    }
    er.ok = true;
    return er;
}

EditFileResult ToolRegistry::write_file(const std::string& path,
                                        const std::string& content,
                                        bool preview_only) const {
    EditFileResult er;
    if (path.empty()) {
        er.error = "path must not be empty";
        return er;
    }
    if (!SafetyPolicy::is_path_within_workspace(workspace_dir_, path)) {
        er.error = "path escapes workspace: " + path;
        return er;
    }

    std::filesystem::path ws_canon, rel_parent;
    std::string leaf;
    if (!split_workspace_rel_path(workspace_dir_, path, ws_canon, rel_parent, leaf, &er.error)) {
        return er;
    }

    std::string before;
    bool existed = false;
    mode_t mode = 0644;

    if (preview_only) {
        int dir_errno = 0;
        std::string dir_err;
        ScopedFd dirfd(open_dir_beneath_no_follow(ws_canon, rel_parent, /*create_missing=*/false, &dir_err, &dir_errno));
        if (!dirfd.valid()) {
            if (dir_errno != ENOENT) {
                er.error = dir_err.empty() ? ("failed opening parent directory for: " + path) : dir_err;
                return er;
            }
            // Parent does not exist yet: valid preview for a brand-new file.
            existed = false;
            before.clear();
        } else {
            if (!read_file_at_no_follow(dirfd.fd, leaf, before, existed, mode, &er.error)) {
                return er;
            }
        }
        er.diff = compute_file_diff(path, before, content);
        er.diff.is_new_file = !existed;
        er.diff.applied     = false;
        er.ok = true;
        return er;
    }

    std::string derr;
    ScopedFd dirfd(open_dir_beneath_no_follow(ws_canon, rel_parent, /*create_missing=*/true, &derr));
    if (!dirfd.valid()) {
        er.error = derr.empty() ? ("failed preparing parent directory for: " + path) : derr;
        return er;
    }
    if (!read_file_at_no_follow(dirfd.fd, leaf, before, existed, mode, &er.error)) {
        return er;
    }

    er.diff = compute_file_diff(path, before, content);
    er.diff.is_new_file = !existed;
    er.diff.applied     = false;

    std::string werr;
    if (!atomic_write_at_cas(dirfd.fd, leaf, content,
                             existed ? er.diff.before_sha256 : std::string{},
                             /*require_nonexistent=*/!existed, &werr, mode)) {
        er.error = werr.empty() ? ("failed writing file: " + path) : werr;
        return er;
    }
    er.applied      = true;
    er.diff.applied = true;
    for (auto& h : er.diff.hunks) {
        h.decision = HunkDecision::Accepted;
    }
    er.ok = true;
    return er;
}

ToolResult ToolRegistry::list_files(const std::string& dir, int max_entries) const {
    ToolResult tr;
    tr.name = "list_files";
    tr.command_hint = "list_files " + dir;

    std::string req_dir = dir.empty() ? "." : dir;
    if (!SafetyPolicy::is_path_within_workspace(workspace_dir_, req_dir)) {
        tr.exit_code = 2;
        tr.output = "Error: directory escapes workspace: " + req_dir;
        return tr;
    }

    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path base = resolve_ws_path(workspace_dir_, req_dir);
    if (!fs::exists(base, ec) || !fs::is_directory(base, ec)) {
        tr.exit_code = 1;
        tr.output = "Error: not a directory: " + req_dir;
        return tr;
    }

    std::vector<std::string> entries;
    int limit = max_entries > 0 ? max_entries : 200;
    fs::path ws_canon = fs::weakly_canonical(fs::absolute(fs::path(workspace_dir_), ec), ec);

    auto it = fs::recursive_directory_iterator(base, fs::directory_options::skip_permission_denied, ec);
    for (; it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        std::string fname = it->path().filename().string();
        if (it->is_directory(ec) &&
            (fname == ".git" || fname == ".harness" || fname == ".mako" || fname == ".agenfk" ||
             fname == "node_modules" || fname == "__pycache__" || fname == ".cache" ||
             fname == "build" || fname == "dist" || fname == "target" ||
             fname == ".mypy_cache" || fname == ".pytest_cache" ||
             fname.rfind(".venv", 0) == 0 || fname.rfind("venv", 0) == 0)) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec)) {
            fs::path rel = fs::relative(it->path(), ws_canon, ec);
            entries.push_back(ec ? it->path().string() : rel.generic_string());
        }
    }

    std::sort(entries.begin(), entries.end());
    std::ostringstream oss;
    int count = 0;
    for (const auto& e : entries) {
        if (count >= limit) {
            oss << "... (" << (entries.size() - static_cast<size_t>(count)) << " more)\n";
            break;
        }
        oss << e << "\n";
        ++count;
    }
    tr.exit_code = 0;
    tr.output = oss.str();
    return tr;
}

ToolResult ToolRegistry::grep_search(const std::string& pattern, const std::string& dir) const {
    ToolResult tr;
    tr.name = "grep_search";
    tr.command_hint = "grep_search " + pattern;

    if (pattern.empty()) {
        tr.exit_code = 1;
        tr.output = "Error: empty search pattern";
        return tr;
    }
    std::string req_dir = dir.empty() ? "." : dir;
    if (!SafetyPolicy::is_path_within_workspace(workspace_dir_, req_dir)) {
        tr.exit_code = 2;
        tr.output = "Error: directory escapes workspace: " + req_dir;
        return tr;
    }

    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path base = resolve_ws_path(workspace_dir_, req_dir);
    fs::path ws_canon = fs::weakly_canonical(fs::absolute(fs::path(workspace_dir_), ec), ec);
    fs::path base_canon = fs::weakly_canonical(base, ec);

    // Sprint P1: Route grep_search through parallel_search (rg fast-path + .gitignore-aware C++20 worker pool)
    SearchOptions sopts;
    sopts.query = pattern;
    sopts.regex = true;
    sopts.case_sensitive = true;
    sopts.max_results = 200;
    sopts.max_file_bytes = 2 * 1024 * 1024;
    sopts.prefer_rg = true;
    try {
        std::regex probe(pattern, std::regex::ECMAScript);
        (void)probe;
    } catch (const std::regex_error&) {
        sopts.regex = false;
    }

    auto rep = parallel_search(base.string(), sopts);
    fs::path rel_prefix = fs::relative(base_canon, ws_canon, ec);
    std::string prefix_str = (!ec && !rel_prefix.empty() && rel_prefix != ".")
                                 ? (rel_prefix.generic_string() + "/")
                                 : std::string();

    std::ostringstream oss;
    for (const auto& m : rep.matches) {
        oss << prefix_str << m.rel_path << ":" << m.line << ":" << m.text << "\n";
    }
    tr.exit_code = 0;
    tr.output = oss.str();
    return tr;
}

} // namespace wh
