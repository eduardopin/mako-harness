#include "harness/tools.hpp"
#include "harness/parallel_search.hpp"

#include "harness/ledger.hpp"
#include "harness/platform.hpp"
#include "harness/sandbox_otel.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <mutex>
#include <regex>
#include <sstream>
#include <sys/stat.h>
#ifndef _WIN32
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <process.h>
#include <unordered_map>
#endif

namespace wh {

namespace {

struct SplitText {
    std::vector<std::string> lines;
    bool                     trailing_newline = false;
};

SplitText split_lines_exact(const std::string& text) {
    SplitText out;
    if (text.empty()) return out;
    out.trailing_newline = (text.back() == '\n');
    size_t start = 0;
    while (start < text.size()) {
        size_t nl = text.find('\n', start);
        if (nl == std::string::npos) {
            out.lines.push_back(text.substr(start));
            break;
        }
        out.lines.push_back(text.substr(start, nl - start));
        start = nl + 1;
    }
    return out;
}

struct DiffOp {
    char        kind = ' '; // ' ', '-', '+'
    int         old_idx = 0;
    int         new_idx = 0;
    std::string text;
};

std::vector<DiffOp> myers_diff_lines(const std::vector<std::string>& a,
                                     const std::vector<std::string>& b) {
    int n_full = static_cast<int>(a.size());
    int m_full = static_cast<int>(b.size());

    int prefix = 0;
    while (prefix < n_full && prefix < m_full && a[static_cast<size_t>(prefix)] == b[static_cast<size_t>(prefix)]) {
        ++prefix;
    }
    int suffix = 0;
    while (suffix < (n_full - prefix) && suffix < (m_full - prefix) &&
           a[static_cast<size_t>(n_full - 1 - suffix)] == b[static_cast<size_t>(m_full - 1 - suffix)]) {
        ++suffix;
    }

    int n = n_full - prefix - suffix;
    int m = m_full - prefix - suffix;

    std::vector<DiffOp> ops;
    ops.reserve(static_cast<size_t>(n_full + m_full));

    for (int i = 0; i < prefix; ++i) {
        ops.push_back({' ', i, i, a[static_cast<size_t>(i)]});
    }

    if (n == 0) {
        for (int j = 0; j < m; ++j) {
            ops.push_back({'+', prefix, prefix + j, b[static_cast<size_t>(prefix + j)]});
        }
    } else if (m == 0) {
        for (int i = 0; i < n; ++i) {
            ops.push_back({'-', prefix + i, prefix, a[static_cast<size_t>(prefix + i)]});
        }
    } else {
        const int max_d = std::min(n + m, 2000);
        const int off = max_d;
        std::vector<int> v(static_cast<size_t>(2 * max_d + 1), 0);
        std::vector<std::vector<int>> trace;
        trace.reserve(static_cast<size_t>(std::min(max_d + 1, 256)));

        int found_d = -1;
        for (int d = 0; d <= max_d; ++d) {
            trace.push_back(v);
            for (int k = -d; k <= d; k += 2) {
                int x = 0;
                if (d == 0) {
                    x = 0;
                } else if (k == -d || (k != d && v[static_cast<size_t>(off + k - 1)] < v[static_cast<size_t>(off + k + 1)])) {
                    x = v[static_cast<size_t>(off + k + 1)];
                } else {
                    x = v[static_cast<size_t>(off + k - 1)] + 1;
                }
                int y = x - k;
                while (x < n && y < m &&
                       a[static_cast<size_t>(prefix + x)] == b[static_cast<size_t>(prefix + y)]) {
                    ++x;
                    ++y;
                }
                v[static_cast<size_t>(off + k)] = x;
                if (x >= n && y >= m) {
                    found_d = d;
                    break;
                }
            }
            if (found_d >= 0) break;
        }

        if (found_d < 0) {
            for (int i = 0; i < n; ++i) {
                ops.push_back({'-', prefix + i, prefix, a[static_cast<size_t>(prefix + i)]});
            }
            for (int j = 0; j < m; ++j) {
                ops.push_back({'+', prefix + n, prefix + j, b[static_cast<size_t>(prefix + j)]});
            }
        } else {
            std::vector<DiffOp> mid;
            int x = n;
            int y = m;
            for (int d = found_d; d >= 1; --d) {
                const auto& pv = trace[static_cast<size_t>(d)];
                int k = x - y;
                int prev_k = 0;
                if (k == -d || (k != d && pv[static_cast<size_t>(off + k - 1)] < pv[static_cast<size_t>(off + k + 1)])) {
                    prev_k = k + 1;
                } else {
                    prev_k = k - 1;
                }
                int prev_x = pv[static_cast<size_t>(off + prev_k)];
                int prev_y = prev_x - prev_k;

                while (x > prev_x && y > prev_y) {
                    --x;
                    --y;
                    mid.push_back({' ', prefix + x, prefix + y, a[static_cast<size_t>(prefix + x)]});
                }
                if (x == prev_x) {
                    --y;
                    mid.push_back({'+', prefix + x, prefix + y, b[static_cast<size_t>(prefix + y)]});
                } else {
                    --x;
                    mid.push_back({'-', prefix + x, prefix + y, a[static_cast<size_t>(prefix + x)]});
                }
            }
            while (x > 0 && y > 0) {
                --x;
                --y;
                mid.push_back({' ', prefix + x, prefix + y, a[static_cast<size_t>(prefix + x)]});
            }
            std::reverse(mid.begin(), mid.end());
            for (auto& op : mid) ops.push_back(std::move(op));
        }
    }

    for (int i = 0; i < suffix; ++i) {
        int oi = n_full - suffix + i;
        int ni = m_full - suffix + i;
        ops.push_back({' ', oi, ni, a[static_cast<size_t>(oi)]});
    }
    return ops;
}

std::string one_line_summary(const std::string& text, size_t max_chars = 120) {
    std::string out;
    out.reserve(std::min(text.size(), max_chars));
    bool prev_space = false;
    for (char c : text) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c == ' ') {
            if (prev_space || out.empty()) continue;
            prev_space = true;
        } else {
            prev_space = false;
        }
        out.push_back(c);
        if (out.size() >= max_chars) break;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::filesystem::path resolve_ws_path(const std::string& workspace_dir, const std::string& target) {
    std::filesystem::path p(target);
    if (p.is_absolute()) return p;
    return std::filesystem::path(workspace_dir) / p;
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

std::string pick_nonempty_str_arg(const Json& args,
                                  std::initializer_list<const char*> keys,
                                  const std::string& def = "") {
    if (!args.is_object()) return def;
    for (const char* k : keys) {
        if (args.has(k) && args.get(k).is_string()) {
            const std::string v = args.get(k).as_str();
            if (!v.empty()) return v;
        }
    }
    return def;
}

bool try_pick_str_arg(const Json& args,
                      std::initializer_list<const char*> keys,
                      std::string& out) {
    if (!args.is_object()) return false;
    for (const char* k : keys) {
        if (args.has(k) && args.get(k).is_string()) {
            out = args.get(k).as_str();
            return true;
        }
    }
    return false;
}

bool is_dangerous_shell_cmd(const std::string& cmd) {
    std::string lc;
    lc.reserve(cmd.size());
    for (char c : cmd) {
        lc.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    auto contains = [&](const char* needle) { return lc.find(needle) != std::string::npos; };
    if (contains("rm -rf") || contains("rm -fr") || contains("rm -r /") ||
        contains("sudo ") || lc == "sudo" ||
        contains("mkfs") || contains("dd if=") ||
        contains("chmod 777") || contains("chmod -r 777") ||
        contains("chown ") || contains("shutdown") || contains("reboot") ||
        contains("kill -9") || contains("killall ") || contains("pkill ") ||
        contains("git push") || contains("git reset --hard") || contains("git clean -f") ||
        contains("| sh") || contains("| bash") || contains("|sh") || contains("|bash") ||
        contains("> /dev/sd") || contains(">/dev/sd") ||
        contains("curl ") || contains("wget ") || contains("ssh ") || contains("scp ")) {
        return true;
    }
    return false;
}

} // namespace

FileDiff compute_file_diff(const std::string& path,
                           const std::string& before,
                           const std::string& after,
                           int context_lines) {
    FileDiff diff;
    diff.path = path;
    diff.before_content = before;
    diff.after_content = after;
    diff.before_sha256 = Sha256::hash_hex(before);

    auto s_before = split_lines_exact(before);
    auto s_after  = split_lines_exact(after);
    auto ops = myers_diff_lines(s_before.lines, s_after.lines);

    for (const auto& op : ops) {
        if (op.kind == '+') ++diff.added;
        else if (op.kind == '-') ++diff.removed;
    }
    if (diff.added == 0 && diff.removed == 0) return diff;

    std::vector<size_t> changed;
    for (size_t i = 0; i < ops.size(); ++i) {
        if (ops[i].kind != ' ') changed.push_back(i);
    }

    size_t idx = 0;
    while (idx < changed.size()) {
        size_t first_chg = changed[idx];
        size_t last_chg  = first_chg;
        while (idx + 1 < changed.size() &&
               changed[idx + 1] <= last_chg + static_cast<size_t>(2 * context_lines) + 1) {
            ++idx;
            last_chg = changed[idx];
        }
        ++idx;

        size_t h_start = (first_chg > static_cast<size_t>(context_lines))
                             ? (first_chg - static_cast<size_t>(context_lines))
                             : 0;
        size_t h_end = std::min(ops.size(), last_chg + static_cast<size_t>(context_lines) + 1);

        DiffHunk hunk;
        hunk.decision = HunkDecision::Pending;

        int first_old = -1;
        int first_new = -1;
        for (size_t k = h_start; k < h_end; ++k) {
            const auto& op = ops[k];
            hunk.lines.push_back(std::string(1, op.kind) + op.text);
            if (op.kind == ' ' || op.kind == '-') {
                if (first_old < 0) first_old = op.old_idx;
                ++hunk.old_count;
            }
            if (op.kind == ' ' || op.kind == '+') {
                if (first_new < 0) first_new = op.new_idx;
                ++hunk.new_count;
            }
        }

        if (hunk.old_count > 0) {
            hunk.old_start = first_old + 1;
        } else {
            hunk.old_start = ops[h_start].old_idx;
        }
        if (hunk.new_count > 0) {
            hunk.new_start = first_new + 1;
        } else {
            hunk.new_start = ops[h_start].new_idx;
        }

        hunk.header = "@@ -" + std::to_string(hunk.old_start) + "," + std::to_string(hunk.old_count) +
                      " +" + std::to_string(hunk.new_start) + "," + std::to_string(hunk.new_count) + " @@";
        diff.hunks.push_back(std::move(hunk));
    }

    return diff;
}

std::string apply_accepted_hunks(const FileDiff& diff) {
    auto s_before = split_lines_exact(diff.before_content);
    auto s_after  = split_lines_exact(diff.after_content);

    std::vector<std::string> out_lines;
    out_lines.reserve(s_before.lines.size() + static_cast<size_t>(diff.added));

    size_t orig_idx = 0;
    bool touched_end = false;
    bool any_accepted = false;

    for (const auto& hunk : diff.hunks) {
        if (hunk.decision != HunkDecision::Accepted) continue;
        any_accepted = true;

        size_t start_0 = (hunk.old_count > 0)
                             ? static_cast<size_t>(std::max(0, hunk.old_start - 1))
                             : static_cast<size_t>(std::max(0, hunk.old_start));
        if (start_0 > s_before.lines.size()) start_0 = s_before.lines.size();

        while (orig_idx < start_0) {
            out_lines.push_back(s_before.lines[orig_idx++]);
        }

        for (const auto& hl : hunk.lines) {
            if (hl.empty()) continue;
            char tag = hl[0];
            std::string body = hl.substr(1);
            if (tag == ' ') {
                out_lines.push_back(std::move(body));
                if (orig_idx < s_before.lines.size()) ++orig_idx;
            } else if (tag == '-') {
                if (orig_idx < s_before.lines.size()) ++orig_idx;
            } else if (tag == '+') {
                out_lines.push_back(std::move(body));
            }
        }
        if (orig_idx >= s_before.lines.size()) {
            touched_end = true;
        }
    }

    while (orig_idx < s_before.lines.size()) {
        out_lines.push_back(s_before.lines[orig_idx++]);
    }

    if (!any_accepted) return diff.before_content;
    if (out_lines.empty()) return "";

    bool trailing_nl = (diff.before_content.empty() || touched_end)
                           ? s_after.trailing_newline
                           : s_before.trailing_newline;

    std::string result;
    for (size_t i = 0; i < out_lines.size(); ++i) {
        if (i > 0) result.push_back('\n');
        result += out_lines[i];
    }
    if (trailing_nl) result.push_back('\n');
    return result;
}

Json ToolRegistry::make_tool_schema(const std::string& name,
                                    const std::string& description,
                                    const Json& properties,
                                    const std::vector<std::string>& required) {
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = properties;
    Json req = Json::array();
    for (const auto& r : required) req.push(r);
    params["required"] = std::move(req);

    Json fn = Json::object();
    fn["name"] = name;
    fn["description"] = description;
    fn["parameters"] = std::move(params);

    Json tool = Json::object();
    tool["type"] = "function";
    tool["function"] = std::move(fn);
    return tool;
}

Json ToolRegistry::prop_str(const std::string& desc) {
    Json p = Json::object();
    p["type"] = "string";
    p["description"] = desc;
    return p;
}

Json ToolRegistry::prop_int(const std::string& desc) {
    Json p = Json::object();
    p["type"] = "integer";
    p["description"] = desc;
    return p;
}

namespace {

Json make_mcp_tool_schema_json(const McpToolInfo& t) {
    Json params = t.input_schema.is_object() ? t.input_schema : Json::object();
    if (!params.has("type")) params["type"] = "object";
    if (!params.has("properties")) params["properties"] = Json::object();

    Json fn = Json::object();
    fn["name"]        = t.qualified_name;
    fn["description"] = t.description;
    fn["parameters"]  = std::move(params);

    Json full_tool = Json::object();
    full_tool["type"]     = "function";
    full_tool["function"] = std::move(fn);
    return full_tool;
}

bool is_lsp_read_only_tool(const std::string& name) {
    return name == "lsp_diagnostics" || name == "lsp_definition" || name == "lsp_symbols";
}

const char* lsp_severity_label(int severity) {
    switch (severity) {
        case 1: return "error";
        case 2: return "warning";
        case 3: return "info";
        case 4: return "hint";
        default: return "error";
    }
}

std::map<std::string, Json> build_deferred_lsp_tool_schemas() {
    auto mk_str = [](const std::string& d) {
        Json p = Json::object();
        p["type"] = "string";
        p["description"] = d;
        return p;
    };
    auto mk_int = [](const std::string& d) {
        Json p = Json::object();
        p["type"] = "integer";
        p["description"] = d;
        return p;
    };
    auto mk_tool = [](const std::string& name,
                      const std::string& desc,
                      const Json& props,
                      const std::vector<std::string>& required) {
        Json params = Json::object();
        params["type"] = "object";
        params["properties"] = props;
        Json req = Json::array();
        for (const auto& r : required) req.push(r);
        params["required"] = std::move(req);

        Json fn = Json::object();
        fn["name"]        = name;
        fn["description"] = desc;
        fn["parameters"]  = std::move(params);

        Json tool = Json::object();
        tool["type"]     = "function";
        tool["function"] = std::move(fn);
        return tool;
    };

    std::map<std::string, Json> out;
    {
        Json props = Json::object();
        props["path"]       = mk_str("Workspace-relative path to file to inspect via LSP.");
        props["timeout_ms"] = mk_int("Optional timeout in milliseconds (clamped to [500, 60000], default 3000).");
        out["lsp_diagnostics"] = mk_tool(
            "lsp_diagnostics",
            "Get compiler and type-checker diagnostics (errors/warnings) for a workspace file via LSP.",
            props, {"path"});
    }
    {
        Json props = Json::object();
        props["path"]       = mk_str("Workspace-relative path to file.");
        props["line"]       = mk_int("1-based line number of the symbol.");
        props["col"]        = mk_int("1-based column number of the symbol.");
        props["timeout_ms"] = mk_int("Optional timeout in milliseconds (clamped to [500, 60000], default 3000).");
        out["lsp_definition"] = mk_tool(
            "lsp_definition",
            "Resolve go-to-definition location(s) for a symbol at 1-based line and column via LSP.",
            props, {"path", "line", "col"});
    }
    {
        Json props = Json::object();
        props["path"]       = mk_str("Optional workspace-relative path for document symbols.");
        props["query"]      = mk_str("Optional workspace symbol search query (used when path is omitted).");
        props["language"]   = mk_str("Optional language hint for workspace symbol search (e.g. cpp, python, typescript, rust, go).");
        props["timeout_ms"] = mk_int("Optional timeout in milliseconds (clamped to [500, 60000], default 3000).");
        out["lsp_symbols"] = mk_tool(
            "lsp_symbols",
            "List document symbols in a workspace file or search workspace symbols by query via LSP.",
            props, {});
    }
    return out;
}

} // namespace

void ToolRegistry::promote_lsp_tool(const std::string& tool_name) const {
    if (!is_lsp_read_only_tool(tool_name)) return;
    std::lock_guard<std::mutex> lk(promoted_lsp_mu_);
    promoted_lsp_tools_.insert(tool_name);
}

bool ToolRegistry::is_lsp_tool_promoted(const std::string& tool_name) const {
    std::lock_guard<std::mutex> lk(promoted_lsp_mu_);
    return promoted_lsp_tools_.count(tool_name) > 0;
}

void ToolRegistry::clear_promoted_lsp_tools() const {
    std::lock_guard<std::mutex> lk(promoted_lsp_mu_);
    promoted_lsp_tools_.clear();
}

void ToolRegistry::promote_mcp_tool(const std::string& qualified_name) const {
    if (qualified_name.empty()) return;
    std::lock_guard<std::mutex> lk(promoted_mcp_mu_);
    promoted_mcp_tools_.insert(qualified_name);
}

void ToolRegistry::promote_mcp_server_tools(const std::string& server_name) const {
    if (!mcp_manager_ || server_name.empty()) return;
    auto tools = mcp_manager_->all_discovered_tools();
    std::lock_guard<std::mutex> lk(promoted_mcp_mu_);
    for (const auto& t : tools) {
        if (t.server == server_name) {
            promoted_mcp_tools_.insert(t.qualified_name);
        }
    }
}

bool ToolRegistry::is_mcp_tool_promoted(const std::string& qualified_name) const {
    std::lock_guard<std::mutex> lk(promoted_mcp_mu_);
    return promoted_mcp_tools_.count(qualified_name) > 0;
}

void ToolRegistry::clear_promoted_mcp_tools() const {
    std::lock_guard<std::mutex> lk(promoted_mcp_mu_);
    promoted_mcp_tools_.clear();
}

std::vector<std::pair<std::string, std::string>> ToolRegistry::get_tool_schemas(bool include_extended) const {
    std::map<std::string, std::string> sorted;

    {
        Json props = Json::object();
        props["path"]        = prop_str("Workspace-relative path to file to edit.");
        props["target"]      = prop_str("Exact existing text block to replace.");
        props["replacement"] = prop_str("Replacement text block.");
        sorted["edit_file"] = make_tool_schema(
            "edit_file",
            "Replace an exact target snippet in a file and return a unified diff.",
            props, {"path", "target", "replacement"}).dump();
    }
    {
        Json props = Json::object();
        props["pattern"] = prop_str("Regex or literal substring pattern to search for.");
        props["dir"]     = prop_str("Directory inside workspace to search (default '.').");
        sorted["grep_search"] = make_tool_schema(
            "grep_search",
            "Search files in workspace for lines matching pattern.",
            props, {"pattern"}).dump();
    }
    {
        Json props = Json::object();
        props["dir"]         = prop_str("Directory inside workspace to list (default '.').");
        props["max_entries"] = prop_int("Maximum number of entries to return (default 200).");
        sorted["list_files"] = make_tool_schema(
            "list_files",
            "List files recursively inside workspace directory.",
            props, {}).dump();
    }
    {
        Json props = Json::object();
        props["path"]       = prop_str("Workspace-relative path to file.");
        props["start_line"] = prop_int("1-based inclusive start line (default 1).");
        props["end_line"]   = prop_int("1-based inclusive end line (optional).");
        sorted["read_file"] = make_tool_schema(
            "read_file",
            "Read lines from a file inside the workspace.",
            props, {"path"}).dump();
    }
    {
        Json props = Json::object();
        props["cmd"]        = prop_str("Shell command to execute inside workspace.");
        props["timeout_ms"] = prop_int("Execution timeout in milliseconds (default 30000).");
        sorted["run_command"] = make_tool_schema(
            "run_command",
            "Execute a command in the workspace and return stdout/stderr and exit code.",
            props, {"cmd"}).dump();
    }

    if (include_extended) {
        {
            Json props = Json::object();
            props["path"]       = prop_str("Workspace-relative path to file.");
            props["start_line"] = prop_int("1-based inclusive start line (default 1).");
            props["end_line"]   = prop_int("1-based inclusive end line (optional, max 300 lines default).");
            sorted["read_file_hashline"] = make_tool_schema(
                "read_file_hashline",
                "Read file lines annotated with LINE#HH| content hashes and a header sha12 digest for surgical Hashline edits.",
                props, {"path"}).dump();
        }
        {
            Json edit_item = Json::object();
            edit_item["type"] = "object";
            Json item_props = Json::object();
            item_props["op"]          = prop_str("Operation: replace_range | insert_after | delete_range.");
            item_props["start"]       = prop_str("Start/anchor LINE#HH reference (e.g. '12#a4').");
            item_props["end"]         = prop_str("End LINE#HH reference for range ops (optional for single line).");
            item_props["content"]     = prop_str("New text for replace_range or insert_after.");
            item_props["range_sha12"] = prop_str("Optional 12-hex SHA-256 of [start..end] lines to reject mid-range drift.");
            edit_item["properties"] = std::move(item_props);

            Json edits_prop = Json::object();
            edits_prop["type"]        = "array";
            edits_prop["description"] = "Atomic list of Hashline edit operations (verified before applying).";
            edits_prop["items"]       = std::move(edit_item);

            Json props = Json::object();
            props["path"]           = prop_str("Workspace-relative path to file.");
            props["expected_sha12"] = prop_str("12-hex sha12 from read_file_hashline header (recommended to reject mid-range external edits).");
            props["edits"]          = std::move(edits_prop);
            sorted["edit_file_hashline"] = make_tool_schema(
                "edit_file_hashline",
                "Apply atomic multi-hunk edits using LINE#HH anchors and optional expected_sha12 without repeating old code.",
                props, {"path", "edits"}).dump();
        }
        {
            Json props = Json::object();
            props["id"]         = prop_str("12-hex artifact ID from [artifact:<sha12>].");
            props["start_line"] = prop_int("1-based start line (default 1).");
            props["end_line"]   = prop_int("1-based end line (default 200).");
            sorted["read_artifact"] = make_tool_schema(
                "read_artifact",
                "Read a line slice from an externalized tool artifact by 12-hex ID.",
                props, {"id"}).dump();
        }
        {
            Json props = Json::object();
            props["query"] = prop_str("Keyword or tool name to load full JSON schema(s) on demand.");
            sorted["tool_search"] = make_tool_schema(
                "tool_search",
                "Search available built-in and deferred MCP tools and load their full JSON schemas on demand.",
                props, {"query"}).dump();
        }
        {
            Json props = Json::object();
            props["name"] = prop_str("Skill/plugin/command name or search keyword (empty lists installed skills).");
            sorted["load_skill"] = make_tool_schema(
                "load_skill",
                "Search or load the full instructions of any installed skill, plugin, or workflow from Claude Code, Codex, Pi, AGY, Opencode, or MAKO.",
                props, {"name"}).dump();
        }
        {
            Json step_props = Json::object();
            step_props["title"]  = prop_str("Short step title (2-8 words).");
            step_props["status"] = prop_str("One of: pending, in_progress, done, failed, skipped.");
            Json step_item = Json::object();
            step_item["type"] = Json("object");
            step_item["properties"] = std::move(step_props);
            Json req_item = Json::array();
            req_item.push(Json("title"));
            req_item.push(Json("status"));
            step_item["required"] = std::move(req_item);

            Json steps_arr = Json::object();
            steps_arr["type"] = Json("array");
            steps_arr["description"] = Json("Full ordered checklist shown live in the STEPS sidebar tab.");
            steps_arr["items"] = std::move(step_item);

            Json props = Json::object();
            props["steps"] = std::move(steps_arr);
            sorted["update_steps"] = make_tool_schema(
                "update_steps",
                "Update the live STEPS checklist in the MAKO sidebar (persisted across compaction and handoffs).",
                props, {"steps"}).dump();
        }
        {
            Json props = Json::object();
            props["path"]    = prop_str("Workspace-relative path to create or overwrite.");
            props["content"] = prop_str("Full file content to write atomically.");
            sorted["write_file"] = make_tool_schema(
                "write_file",
                "Create or atomically overwrite a file inside the workspace (creates parent directories and returns a unified diff).",
                props, {"path", "content"}).dump();
        }
        {
            Json props = Json::object();
            props["role"] = prop_str(
                "Specialist subagent ID or role (e.g. research, architect, verifier, coder, warpgrid, studio3d, letsmarketing, or any persona from .mako/harness/subagents.json or ~/projects/skills/agents/*.md).");
            props["task"] = prop_str(
                "Self-contained task prompt specifying exact scope, files/symbols to inspect or edit, and expected output format.");
            Json ro = Json::object();
            ro["type"]        = Json("boolean");
            ro["description"] = Json("Optional. Force read-only Plan isolation (default follows specialist profile).");
            props["read_only"] = std::move(ro);
            sorted["invoke_subagent"] = make_tool_schema(
                "invoke_subagent",
                "Delegate a focused subtask to an isolated specialist sub-session (read-only Plan mode or isolated git worktree) without polluting parent context.",
                props, {"role", "task"}).dump();
        }
        {
            Json props = Json::object();
            props["situation"] = prop_str("Triggering situation, failure mode, or domain pattern (1 concise line).");
            props["lesson"]    = prop_str("Actionable rule or workaround to prevent recurrence (1-2 concise lines).");
            props["evidence"]  = prop_str("Optional file path, command, or metric backing the lesson.");
            sorted["record_lesson"] = make_tool_schema(
                "record_lesson",
                "Persist a reusable Harness² situational lesson into .mako/harness/EXPERIENCE.md for automatic future retrieval.",
                props, {"situation", "lesson"}).dump();
        }
    }

    for (const auto& [srv, client] : mcp_clients_) {
        (void)srv;
        if (!client) continue;
        for (const auto& [tname, summary] : client->compact_tool_summaries()) {
            (void)summary;
            if (client->is_schema_loaded(tname)) {
                std::string schema;
                if (client->get_tool_schema(tname, schema)) {
                    sorted[tname] = std::move(schema);
                }
            }
        }
    }

    if (mcp_manager_) {
        std::set<std::string> promoted_copy;
        {
            std::lock_guard<std::mutex> lk(promoted_mcp_mu_);
            promoted_copy = promoted_mcp_tools_;
        }
        if (!promoted_copy.empty()) {
            for (const auto& t : mcp_manager_->all_discovered_tools()) {
                if (promoted_copy.count(t.qualified_name) > 0) {
                    sorted[t.qualified_name] = make_mcp_tool_schema_json(t).dump();
                }
            }
        }
    }

    {
        std::set<std::string> promoted_lsp_copy;
        {
            std::lock_guard<std::mutex> lk(promoted_lsp_mu_);
            promoted_lsp_copy = promoted_lsp_tools_;
        }
        if (!promoted_lsp_copy.empty()) {
            auto lsp_schemas = build_deferred_lsp_tool_schemas();
            for (const auto& lname : promoted_lsp_copy) {
                auto it = lsp_schemas.find(lname);
                if (it != lsp_schemas.end()) {
                    sorted[lname] = it->second.dump();
                }
            }
        }
    }

    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(sorted.size());
    for (auto& [k, v] : sorted) out.emplace_back(k, std::move(v));
    return out;
}

std::vector<std::pair<std::string, std::string>> ToolRegistry::get_compact_tool_index(bool include_extended) const {
    std::map<std::string, std::string> idx;
    idx["edit_file"]   = "Replace exact text block in file and return unified diff";
    idx["grep_search"] = "Search files in workspace by regex or literal substring";
    idx["list_files"]  = "List files recursively inside workspace directory";
    idx["read_file"]   = "Read numbered line slice from workspace file";
    idx["run_command"] = "Execute shell command in workspace (logs >80L auto-compressed)";

    if (include_extended) {
        idx["edit_file_hashline"] = "Atomic LINE#HH anchor edits (replace_range/insert_after/delete_range)";
        idx["invoke_subagent"]    = "Delegate focused subtask to an isolated specialist subagent (research/architect/verifier/coder/studio3d/warpgrid/letsmarketing)";
        idx["load_skill"]         = "Search or load full instructions of any installed skill/plugin/workflow";
        idx["lsp_definition"]     = "Go to symbol definition at 1-based line/col via LSP (use tool_search)";
        idx["lsp_diagnostics"]    = "Get compiler/type diagnostics for a file via LSP (use tool_search)";
        idx["lsp_symbols"]        = "List document symbols or search workspace symbols via LSP (use tool_search)";
        idx["read_artifact"]      = "Read line slice from offloaded [artifact:<sha12>] file";
        idx["read_file_hashline"] = "Read file annotated as LINE#HH|content for Hashline editing";
        idx["record_lesson"]      = "Persist reusable Harness² situational lesson into .mako/harness/EXPERIENCE.md";
        idx["tool_search"]        = "Load full JSON schemas on demand for built-in/MCP/LSP tools";
        idx["update_steps"]       = "Update the live STEPS checklist in the MAKO sidebar";
        idx["write_file"]         = "Create or overwrite a workspace file atomically with diff preview";
    }

    for (const auto& [tname, summary] : get_mcp_compact_index()) {
        idx[tname] = summary;
    }

    if (mcp_manager_) {
        std::set<std::string> servers_with_tools;
        for (const auto& t : mcp_manager_->all_discovered_tools()) {
            servers_with_tools.insert(t.server);
        }
        std::vector<std::string> pending;
        for (const auto& srv : mcp_manager_->servers()) {
            if (!srv.trusted) continue;
            if (servers_with_tools.count(srv.name) > 0) continue;
            pending.push_back(srv.name);
        }
        if (!pending.empty()) {
            if (include_extended) {
                for (const auto& sname : pending) {
                    idx["mcp__" + sname + "__*"] =
                        "MCP server '" + sname + "' (use tool_search)";
                }
            } else {
                idx["mcp__*"] = std::to_string(pending.size()) +
                                " MCP servers installed (use tool_search)";
            }
        }
    }

    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(idx.size());
    for (auto& [k, v] : idx) out.emplace_back(k, std::move(v));
    return out;
}

std::vector<std::pair<std::string, std::string>> ToolRegistry::get_mcp_compact_index() const {
    std::map<std::string, std::string> idx;
    for (const auto& [srv, client] : mcp_clients_) {
        (void)srv;
        if (!client) continue;
        for (const auto& [tname, summary] : client->compact_tool_summaries()) {
            idx[tname] = summary;
        }
    }
    if (mcp_manager_) {
        for (const auto& t : mcp_manager_->all_discovered_tools()) {
            idx[t.qualified_name] = one_line_summary(t.description);
        }
    }
    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(idx.size());
    for (auto& [k, v] : idx) out.emplace_back(k, std::move(v));
    return out;
}

std::string ToolRegistry::deferred_tool_index() const {
    std::map<std::string, std::string> idx;
    idx["edit_file_hashline"] = "Atomic LINE#HH anchor edits (replace_range/insert_after/delete_range)";
    idx["invoke_subagent"]    = "Delegate focused subtask to an isolated specialist subagent (research/architect/verifier/coder/studio3d/warpgrid/letsmarketing)";
    idx["load_skill"]         = "Search or load full instructions of any installed skill/plugin/workflow";
    idx["lsp_definition"]     = "Go to symbol definition at 1-based line/col via LSP (use tool_search)";
    idx["lsp_diagnostics"]    = "Get compiler/type diagnostics for a file via LSP (use tool_search)";
    idx["lsp_symbols"]        = "List document symbols or search workspace symbols via LSP (use tool_search)";
    idx["read_artifact"]      = "Read line slice from offloaded [artifact:<sha12>] file";
    idx["read_file_hashline"] = "Read file annotated as LINE#HH|content for Hashline editing";
    idx["record_lesson"]      = "Persist reusable Harness² situational lesson into .mako/harness/EXPERIENCE.md";
    idx["tool_search"]        = "Load full JSON schemas on demand for built-in/MCP/LSP tools";
    idx["update_steps"]       = "Update the live STEPS checklist in the MAKO sidebar";
    idx["write_file"]         = "Create or overwrite a workspace file atomically with diff preview";

    for (const auto& [tname, summary] : get_mcp_compact_index()) {
        idx[tname] = summary;
    }

    // Also advertise discovered trusted (not-yet-connected) MCP servers in a single ultra-compact
    // line so the LLM knows every available external tool suite without bloating Zone 1 prefill.
    if (mcp_manager_) {
        std::vector<std::string> pending_srvs;
        for (const auto& srv : mcp_manager_->servers()) {
            if (!srv.trusted || mcp_manager_->is_connected(srv.name)) continue;
            pending_srvs.push_back(srv.name);
        }
        if (!pending_srvs.empty()) {
            std::string list;
            for (size_t i = 0; i < pending_srvs.size(); ++i) {
                if (i > 0) list += ", ";
                list += pending_srvs[i];
            }
            idx["mcp__*"] = std::to_string(pending_srvs.size()) +
                            " installed servers (" + list + ") — call tool_search(\"<name>\")";
        }
    }

    std::ostringstream oss;
    for (const auto& [name, desc] : idx) {
        oss << name;
        if (!desc.empty()) {
            oss << ": " << desc;
        }
        oss << "\n";
    }
    return oss.str();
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
    std::ifstream in(full);
    if (!in) {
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
    std::ifstream in(full, std::ios::binary);
    if (!in) {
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

ToolResult ToolRegistry::tool_search(const std::string& query) const {
    ToolResult tr;
    tr.name = "tool_search";
    tr.command_hint = "tool_search " + query;

    std::string q = query;
    for (char& c : q) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    auto matches = [&](const std::string& name, const std::string& desc) {
        if (q.empty() || q == "*") return true;
        std::string nl = name, dl = desc;
        for (char& c : nl) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (char& c : dl) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return nl.find(q) != std::string::npos || dl.find(q) != std::string::npos;
    };

    Json out_arr = Json::array();
    std::set<std::string> seen_names;
    // 1. Built-in + extended schemas
    for (const auto& [name, schema_str] : get_tool_schemas(/*include_extended=*/true)) {
        if (matches(name, schema_str)) {
            Json parsed;
            if (Json::try_parse(schema_str, parsed)) {
                seen_names.insert(name);
                out_arr.push(std::move(parsed));
            }
        }
    }
    // 2. Lazily discover & load matching legacy MCP tools on demand
    for (const auto& [srv, client] : mcp_clients_) {
        (void)srv;
        if (!client) continue;
        for (const auto& [tname, summary] : client->compact_tool_summaries()) {
            if (seen_names.count(tname) > 0 || client->is_schema_loaded(tname)) continue;
            if (matches(tname, summary)) {
                std::string schema_str;
                if (client->get_tool_schema(tname, schema_str)) {
                    Json parsed;
                    if (Json::try_parse(schema_str, parsed)) {
                        seen_names.insert(tname);
                        out_arr.push(std::move(parsed));
                    }
                }
            }
        }
    }
    // 3. Deferred LSP tools (cheap in-memory check before lazily connecting MCP servers)
    for (auto& [lname, lschema] : build_deferred_lsp_tool_schemas()) {
        const std::string dump_str = lschema.dump();
        if (matches(lname, dump_str)) {
            promote_lsp_tool(lname);
            if (seen_names.count(lname) == 0) {
                seen_names.insert(lname);
                out_arr.push(std::move(lschema));
            }
        }
    }
    // 4. Attached McpRuntimeManager deferred tools (auto-promote matched tools into get_tool_schemas())
    if (mcp_manager_) {
        // Step 4a: Connect any trusted MCP server whose name matches the query directly or as substring
        if (!q.empty() && q != "*") {
            for (const auto& srv : mcp_manager_->servers()) {
                if (!srv.trusted || mcp_manager_->is_connected(srv.name)) continue;
                std::string sl = srv.name;
                for (char& c : sl) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                const std::string pfx = "mcp__" + sl;
                if (q == sl || q == pfx || q == (pfx + "__*") ||
                    q.rfind(pfx + "__", 0) == 0 || sl.find(q) != std::string::npos ||
                    q.find(sl) != std::string::npos) {
                    (void)mcp_manager_->connect_server(srv.name, 4000);
                }
            }
        }
        auto matched_mcp = mcp_manager_->search_tools(query);
        // Step 4b: If NOTHING matched yet (neither built-in, LSP, legacy MCP, nor connected MCP)
        // and the query is an external capability keyword (e.g. "browser", "docs", "card", "terraform"),
        // lazily connect remaining trusted MCP servers (bounded 3s each) so the agent finds ALL machine tools!
        if (out_arr.as_arr().empty() && matched_mcp.empty() && !q.empty() && q != "*") {
            bool connected_any = false;
            for (const auto& srv : mcp_manager_->servers()) {
                if (!srv.trusted || mcp_manager_->is_connected(srv.name)) continue;
                if (mcp_manager_->connect_server(srv.name, 3000)) {
                    connected_any = true;
                }
            }
            if (connected_any) {
                matched_mcp = mcp_manager_->search_tools(query);
            }
        }
        for (const auto& t : matched_mcp) {
            promote_mcp_tool(t.qualified_name);
            if (seen_names.count(t.qualified_name) > 0) continue;
            seen_names.insert(t.qualified_name);
            out_arr.push(make_mcp_tool_schema_json(t));
        }
    }

    tr.exit_code = 0;
    tr.output = out_arr.dump();
    return tr;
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

ToolResult ToolRegistry::load_skill(const std::string& name_or_query) const {
    ToolResult tr;
    tr.name = "load_skill";
    tr.command_hint = "load_skill " + name_or_query;

    std::vector<SkillMeta> skills_copy;
    {
        std::lock_guard<std::mutex> lk(skills_mu_);
        skills_copy = discovered_skills_;
    }
    if (skills_copy.empty()) {
        skills_copy = discover_skills(workspace_dir_, home_directory());
    }

    std::string q = name_or_query;
    while (!q.empty() && std::isspace(static_cast<unsigned char>(q.front()))) q.erase(q.begin());
    while (!q.empty() && std::isspace(static_cast<unsigned char>(q.back()))) q.pop_back();

    auto lower_s = [](const std::string& s) {
        std::string r = s;
        for (char& c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return r;
    };
    const std::string qlow = lower_s(q);

    // 1. Exact name match -> load full body immediately
    if (!qlow.empty()) {
        for (const auto& sk : skills_copy) {
            if (lower_s(sk.name) == qlow) {
                const std::string body = load_skill_body(sk, 12288);
                tr.exit_code = 0;
                tr.output = "[skill: " + sk.name + " | source: " + sk.source + " | path: " + sk.path + "]\n\n" + body;
                return tr;
            }
        }
    }

    // 2. Substring search across name, description, source
    std::vector<const SkillMeta*> matches;
    for (const auto& sk : skills_copy) {
        if (qlow.empty() || qlow == "*" ||
            lower_s(sk.name).find(qlow) != std::string::npos ||
            lower_s(sk.description).find(qlow) != std::string::npos ||
            lower_s(sk.source).find(qlow) != std::string::npos) {
            matches.push_back(&sk);
        }
    }

    if (matches.size() == 1 && !qlow.empty()) {
        const SkillMeta* sk = matches.front();
        const std::string body = load_skill_body(*sk, 12288);
        tr.exit_code = 0;
        tr.output = "[skill: " + sk->name + " | source: " + sk->source + " | path: " + sk->path + "]\n\n" + body;
        return tr;
    }

    if (matches.empty()) {
        tr.exit_code = 1;
        tr.output = "No skill or plugin matched '" + q + "' (" + std::to_string(skills_copy.size()) + " installed).";
        return tr;
    }

    std::ostringstream oss;
    oss << "Matching skills/plugins (" << matches.size() << " of " << skills_copy.size()
        << " installed — call load_skill(name=\"<exact_name>\") to load full instructions):\n";
    const size_t cap = std::min<size_t>(matches.size(), 40);
    for (size_t i = 0; i < cap; ++i) {
        const auto* sk = matches[i];
        std::string desc = sk->description;
        if (desc.size() > 140) desc = desc.substr(0, 137) + "...";
        oss << "- " << sk->name << " [" << sk->source << "]: " << desc << "\n";
    }
    if (matches.size() > cap) {
        oss << "... (+" << (matches.size() - cap) << " more; refine query)\n";
    }
    tr.exit_code = 0;
    tr.output = oss.str();
    return tr;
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

ToolResult ToolRegistry::run_command(const std::string& cmd, int timeout_ms) const {
    ToolResult tr;
    tr.name = "run_command";
    tr.command_hint = cmd;

    if (cmd.empty()) {
        tr.exit_code = 1;
        tr.output = "Error: empty command";
        return tr;
    }

    const bool use_sandbox = sandbox_enabled_ || (security_mode_ != SecurityMode::Standard);

    if (use_sandbox) {
#if defined(__linux__)
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path raw_ws(workspace_dir_.empty() ? "." : workspace_dir_);
        fs::path canon_ws_path = fs::weakly_canonical(fs::absolute(raw_ws, ec), ec);
        const std::string ws_canon = (!ec && !canon_ws_path.empty()) ? canon_ws_path.string() : raw_ws.string();

        // Scoped private per-run temp dir (0700) so compilers/tools (g++, python3, mktemp)
        // have a writable TMPDIR while the rest of /tmp remains strictly blocked by Landlock.
        struct ScopedSandboxTmp {
            std::string dir;
            ~ScopedSandboxTmp() {
                if (!dir.empty()) {
                    std::error_code rm_ec;
                    std::filesystem::remove_all(dir, rm_ec);
                }
            }
        } scoped_tmp;

        {
            static std::atomic<uint64_t> s_tmp_seq{0};
            std::error_code tmp_ec;
            fs::path tmp_base = fs::temp_directory_path(tmp_ec);
            if (!tmp_ec && !tmp_base.empty()) {
                tmp_base = fs::weakly_canonical(tmp_base, tmp_ec);
                const auto pid = static_cast<unsigned long>(::getpid());
                for (int attempt = 0; attempt < 32; ++attempt) {
                    const uint64_t seq = s_tmp_seq.fetch_add(1, std::memory_order_relaxed) + 1;
                    std::string cand = (tmp_base / ("mako_sb_" + std::to_string(pid) + "_" + std::to_string(seq))).string();
                    if (::mkdir(cand.c_str(), 0700) == 0) {
                        scoped_tmp.dir = std::move(cand);
                        break;
                    }
                    if (errno != EEXIST) break;
                }
            }
        }

        KernelSandboxConfig kcfg;
        kcfg.enable_landlock                     = true;
        kcfg.enable_seccomp                      = true;
        kcfg.allow_unsupported_kernel_fallback   = (security_mode_ == SecurityMode::Standard);
        kcfg.landlock.workspace_dir              = ws_canon;
        kcfg.landlock.allow_default_system_ro    = true;
        kcfg.landlock.allow_execute_in_workspace = true;
        if (!scoped_tmp.dir.empty()) {
            kcfg.landlock.rw_paths.push_back(scoped_tmp.dir);
            kcfg.env_overrides.emplace_back("TMPDIR", scoped_tmp.dir);
            kcfg.env_overrides.emplace_back("TEMP", scoped_tmp.dir);
            kcfg.env_overrides.emplace_back("TMP", scoped_tmp.dir);
        }

        auto sres = run_sandboxed_exec(kcfg, {"/bin/sh", "-c", cmd}, ws_canon, timeout_ms);
        if (sres.fallback_used && !sres.warning.empty()) {
            static std::once_flag s_warn_once;
            const std::string warn_line = sres.warning + "\n";
            std::call_once(s_warn_once, [&warn_line]() {
                const ssize_t written = ::write(STDERR_FILENO, warn_line.data(), warn_line.size());
                (void)written;
            });
        }
        if (!sres.error.empty() && !sres.sandbox_applied && !sres.fallback_used) {
            tr.exit_code = (sres.exit_code > 0) ? sres.exit_code : 126;
            tr.output = "Error (sandboxed): " + sres.error;
            return tr;
        }
        if (!sres.error.empty() && sres.exit_code < 0) {
            tr.exit_code = 127;
            tr.output = "Error (sandboxed): " + sres.error;
            return tr;
        }
        tr.exit_code = sres.exit_code;
        tr.output = std::move(sres.stdout_output);
        if (!sres.error.empty()) {
            if (!tr.output.empty() && tr.output.back() != '\n') tr.output.push_back('\n');
            tr.output += "[" + sres.error + "]";
        }
#elif defined(_WIN32)
        if (security_mode_ != SecurityMode::Standard) {
            tr.exit_code = 126;
            tr.output = "Error (sandboxed): Kernel sandbox requires Linux";
            return tr;
        }
        auto pres = run_process_isolated("cmd.exe", {"/C", cmd}, workspace_dir_, {}, {}, "", nullptr, timeout_ms);
        if (pres.spawn_failed) {
            tr.exit_code = 127;
            tr.output = "Error: " + pres.error;
            return tr;
        }
        tr.exit_code = pres.exit_code;
        tr.output = pres.stdout_data;
        if (!pres.stderr_data.empty()) {
            if (!tr.output.empty() && tr.output.back() != '\n') tr.output.push_back('\n');
            tr.output += pres.stderr_data;
        }
        if (pres.timed_out) tr.output += "\n[timed out]";
#else
        if (security_mode_ != SecurityMode::Standard) {
            tr.exit_code = 126;
            tr.output = "Error (sandboxed): Kernel sandbox requires Linux";
            return tr;
        }
        static std::once_flag s_nonlinux_warn_once;
        std::call_once(s_nonlinux_warn_once, []() {
            const char msg[] = "[sandbox] Landlock unavailable on this kernel; running with Seccomp-BPF / fallback\n";
            const ssize_t written = ::write(STDERR_FILENO, msg, sizeof(msg) - 1);
            (void)written;
        });
        auto res = detail::run_process_with_stdin({"/bin/sh", "-c", cmd}, "", timeout_ms, workspace_dir_);
        if (!res.spawn_error.empty()) {
            tr.exit_code = 127;
            tr.output = "Error: " + res.spawn_error;
            return tr;
        }
        tr.exit_code = res.exit_code;
        tr.output = std::move(res.output);
        if (res.timed_out) {
            tr.output += "\n[timed out]";
        }
#endif
    } else {
#ifdef _WIN32
        auto pres = run_process_isolated("cmd.exe", {"/C", cmd}, workspace_dir_, {}, {}, "", nullptr, timeout_ms);
        if (pres.spawn_failed) {
            tr.exit_code = 127;
            tr.output = "Error: " + pres.error;
            return tr;
        }
        tr.exit_code = pres.exit_code;
        tr.output = pres.stdout_data;
        if (!pres.stderr_data.empty()) {
            if (!tr.output.empty() && tr.output.back() != '\n') tr.output.push_back('\n');
            tr.output += pres.stderr_data;
        }
        if (pres.timed_out) tr.output += "\n[timed out]";
#else
        auto res = detail::run_process_with_stdin({"/bin/sh", "-c", cmd}, "", timeout_ms, workspace_dir_);
        if (!res.spawn_error.empty()) {
            tr.exit_code = 127;
            tr.output = "Error: " + res.spawn_error;
            return tr;
        }
        tr.exit_code = res.exit_code;
        tr.output = std::move(res.output);
        if (res.timed_out) {
            tr.output += "\n[timed out]";
        }
#endif
    }

    // Ingestion-time log compression: build/test logs >80 lines offload raw output to
    // .mako/artifacts/<sha12>.txt and keep PASS/FAIL summary + error hunks + tail + [artifact:<sha12>].
    size_t line_count = 0;
    for (char c : tr.output) {
        if (c == '\n') ++line_count;
    }
    if (!tr.output.empty() && tr.output.back() != '\n') ++line_count;
    if (line_count > 80) {
        const std::string sha12 = Sha256::hash_hex(tr.output, 12);
        const std::filesystem::path ws(workspace_dir_.empty() ? "." : workspace_dir_);
        if (ensure_private_artifact_dir_nosymlink(ws)) {
            std::filesystem::path ws_canon, rel_parent;
            std::string art_leaf;
            if (split_workspace_rel_path(ws.string(), ".mako/artifacts/" + sha12 + ".txt",
                                         ws_canon, rel_parent, art_leaf, nullptr)) {
                ScopedFd art_dirfd(open_dir_beneath_no_follow(ws_canon, rel_parent, /*create_missing=*/false));
                if (art_dirfd.valid() &&
                    atomic_write_at_cas(art_dirfd.fd, art_leaf, tr.output, "", false, nullptr, 0600)) {
                    auto lc = compress_log_for_ingestion(
                        tr.output, sha12, ".mako/artifacts/" + sha12 + ".txt", 80);
                    if (lc.compressed) {
                        tr.output      = std::move(lc.text);
                        tr.artifact_id = sha12;
                        tr.pruned      = true;
                    }
                }
            }
        }
    }
    return tr;
}

ToolResult ToolRegistry::execute(const ToolCall& call,
                                 const SafetyPolicy* policy,
                                 const HookRunner* hooks,
                                 bool preview_edits,
                                 FileDiff* out_diff,
                                 const ApprovalFn* approval_fn,
                                 std::set<std::string>* session_approved_tools,
                                 AgentExecutionMode exec_mode) const {
    ToolResult tr;
    tr.call_id = call.id;
    tr.name = call.name;

    Json args = Json::object();
    if (!call.arguments_json.empty()) {
        if (call.arguments_json.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0 ||
            !Json::try_parse(call.arguments_json, args) || !args.is_object()) {
            tr.exit_code = 1;
            tr.output = "Error: Invalid/truncated tool arguments JSON. Tool call arguments for '" +
                        call.name +
                        "' were truncated or invalid JSON (increase conciseness or split edits into smaller chunks). Please retry.";
            return tr;
        }
    }

    // Extract canonical path & command target with LLM parameter alias resilience.
    std::string target_path;
    std::string cmd_arg;
    if (args.is_object()) {
        if (call.name == "list_files" || call.name == "grep_search") {
            target_path = pick_nonempty_str_arg(args, {"dir", "path"});
        } else if (call.name == "run_command") {
            cmd_arg = pick_nonempty_str_arg(args, {"cmd", "command"});
        } else {
            target_path = pick_nonempty_str_arg(args, {"path", "file_path", "file", "dir"});
        }
    }
    const std::string target_summary =
        (call.name == "run_command") ? cmd_arg : (target_path.empty() ? call.name : target_path);

    const bool has_approval_fn     = (approval_fn != nullptr && static_cast<bool>(*approval_fn));
    const bool is_lsp_tool         = is_lsp_read_only_tool(call.name);
    const bool is_read_only        = SecurityModePolicy::is_read_only_tool(call.name) || is_lsp_tool;
    const bool is_mutating_or_exec = !is_read_only;
    auto is_session_approved = [&]() -> bool {
        return session_approved_tools != nullptr && session_approved_tools->count(call.name) > 0;
    };

    // Hard security boundary: mutating/exec and LSP tools escaping workspace are NEVER bypassable.
    if ((is_mutating_or_exec || is_lsp_tool) && !target_path.empty() &&
        !SafetyPolicy::is_path_within_workspace(workspace_dir_, target_path)) {
        tr.exit_code = 2;
        tr.output = "Blocked: path escapes workspace: " + target_path;
        return tr;
    }

    bool user_approved_this_call = false;
    auto ask_interactive = [&](const std::string& reason,
                               const std::string& mode_label,
                               bool allow_session_skip,
                               bool force_prompt = false) -> bool {
        if (!force_prompt && user_approved_this_call) return true;
        if (!force_prompt && allow_session_skip && is_session_approved()) {
            user_approved_this_call = true;
            return true;
        }
        if (!has_approval_fn) return false;
        ApprovalRequest req;
        req.tool_name      = call.name;
        req.target         = target_summary;
        req.arguments_json = call.arguments_json;
        req.reason         = reason;
        req.mode_label     = mode_label;
        req.tool_call_id   = call.id;
        const ApprovalDecision dec = (*approval_fn)(req);
        if (dec == ApprovalDecision::AllowSessionTool) {
            if (session_approved_tools != nullptr) {
                session_approved_tools->insert(call.name);
            }
            user_approved_this_call = true;
            return true;
        }
        if (dec == ApprovalDecision::AllowOnce) {
            user_approved_this_call = true;
            return true;
        }
        return false;
    };

    // C1 & P2-C2: Enforce --restricted / --safe-mode SecurityModePolicy BEFORE running any tool.
    if (security_mode_ != SecurityMode::Standard) {
        if (is_lsp_tool) {
            const std::string lsp_lang_hint =
                (call.name == "lsp_symbols") ? pick_nonempty_str_arg(args, {"language", "language_id"})
                                             : std::string{};
            const bool lsp_already_running =
                (lsp_manager_ != nullptr &&
                 lsp_manager_->is_server_running_for_path(target_path, lsp_lang_hint));
            if (!lsp_already_running) {
                tr.exit_code = 2;
                tr.output = "Blocked in safe/restricted security mode (" +
                            std::string(security_mode_name(security_mode_)) +
                            "): spawning external LSP server is not permitted";
                return tr;
            }
        }
        const std::string sec_tool_name = is_lsp_tool ? std::string("read_file") : call.name;
        HookOutcome sec_out = SecurityModePolicy::evaluate_tool(
            security_mode_, sec_tool_name, target_path, workspace_dir_);
        if (sec_out.action == HookDecision::Block) {
            tr.exit_code = sec_out.exit_code ? sec_out.exit_code : 2;
            tr.output = "Blocked by security mode (" + std::string(security_mode_name(security_mode_)) +
                        "): " + sec_out.reason;
            return tr;
        }
        if (sec_out.action == HookDecision::Defer || sec_out.action == HookDecision::Ask) {
            if (has_approval_fn) {
                if (!ask_interactive(sec_out.reason, "SAFE-MODE", /*allow_session_skip=*/false)) {
                    tr.exit_code = 3;
                    tr.output = "Denied by user: " + sec_out.reason;
                    return tr;
                }
            } else {
                tr.exit_code = 3;
                tr.output = "Deferred (explicit approval required" +
                            (sec_out.ask_id.empty() ? std::string{} : (", ask_id=" + sec_out.ask_id)) +
                            "): " + sec_out.reason;
                return tr;
            }
        }
    }

    // P2-C2: Gate first LSP server spawn per workspace in Plan or ReadOnly mode.
    if (is_lsp_tool &&
        (exec_mode == AgentExecutionMode::Plan ||
         (policy != nullptr && policy->mode() == SafetyMode::ReadOnly))) {
        const std::string lsp_lang_hint =
            (call.name == "lsp_symbols") ? pick_nonempty_str_arg(args, {"language", "language_id"})
                                         : std::string{};
        const bool lsp_approved =
            (lsp_manager_ != nullptr &&
             (lsp_manager_->is_workspace_approved() ||
              lsp_manager_->is_server_running_for_path(target_path, lsp_lang_hint)));
        if (!lsp_approved) {
            const std::string reason = "Start sandboxed LSP server for workspace";
            const std::string mode_label =
                (exec_mode == AgentExecutionMode::Plan) ? "PLAN" : "READ-ONLY";
            if (has_approval_fn) {
                if (!ask_interactive(reason, mode_label, /*allow_session_skip=*/false,
                                     /*force_prompt=*/true)) {
                    tr.exit_code = 3;
                    tr.output = "Denied by user: " + reason;
                    return tr;
                }
                if (lsp_manager_) {
                    lsp_manager_->set_workspace_approved(true);
                }
            } else {
                tr.exit_code = 3;
                tr.output = "Approval required: " + reason;
                return tr;
            }
        }
    }

    // Execution Mode Gate (PLAN / MANUAL / AUTO).
    if (is_mutating_or_exec) {
        if (exec_mode == AgentExecutionMode::Plan) {
            const std::string reason = "Plan mode (read-only) requires approval for tool: " + call.name;
            if (has_approval_fn) {
                if (!ask_interactive(reason, "PLAN", /*allow_session_skip=*/false)) {
                    tr.exit_code = 3;
                    tr.output = "Denied by user: " + reason;
                    return tr;
                }
            } else {
                tr.exit_code = 3;
                tr.output = "Blocked in PLAN mode (read-only): " + call.name;
                return tr;
            }
        } else if (exec_mode == AgentExecutionMode::Manual) {
            if (has_approval_fn) {
                const std::string reason = "Manual mode requires approval for tool: " + call.name;
                if (!ask_interactive(reason, "MANUAL", /*allow_session_skip=*/true)) {
                    tr.exit_code = 3;
                    tr.output = "Denied by user: " + reason;
                    return tr;
                }
            }
        } else if (exec_mode == AgentExecutionMode::Auto) {
            if (call.name == "run_command" && is_dangerous_shell_cmd(cmd_arg) && has_approval_fn) {
                const std::string reason = "Dangerous shell command requires approval in AUTO mode: " + cmd_arg;
                if (!ask_interactive(reason, "AUTO", /*allow_session_skip=*/false)) {
                    tr.exit_code = 3;
                    tr.output = "Denied by user: " + reason;
                    return tr;
                }
            }
        }
    }

    if (policy) {
        // Map extended tools to their canonical safety classes without altering hooks.cpp.
        std::string policy_tool = call.name;
        if (policy_tool == "read_file_hashline" || policy_tool == "tool_search" ||
            policy_tool == "load_skill" || is_lsp_tool) {
            policy_tool = "read_file";
        } else if (policy_tool == "edit_file_hashline" || policy_tool == "write_file") {
            policy_tool = "edit_file";
        }
        HookOutcome po = policy->check_tool(policy_tool, target_path);
        if (po.action != HookAction::Allow) {
            const bool is_hard_path_block =
                (po.action == HookAction::Block &&
                 po.reason.find("Path outside allowed workspace") != std::string::npos);
            if (is_hard_path_block) {
                tr.exit_code = 2;
                tr.output = "Blocked: " + po.reason;
                return tr;
            }

            const bool safe_auto_allowed =
                (exec_mode == AgentExecutionMode::Auto &&
                 po.action == HookAction::Ask &&
                 (SecurityModePolicy::is_workspace_edit_tool(call.name) ||
                  (call.name == "run_command" && !is_dangerous_shell_cmd(cmd_arg))));

            if (!safe_auto_allowed && !user_approved_this_call) {
                if (has_approval_fn) {
                    const bool allow_sess = (exec_mode == AgentExecutionMode::Manual);
                    if (!ask_interactive(po.reason, execution_mode_name(exec_mode), allow_sess)) {
                        tr.exit_code = 3;
                        tr.output = "Denied by user: " + po.reason;
                        return tr;
                    }
                } else {
                    tr.exit_code = (po.action == HookAction::Block) ? 2 : 3;
                    tr.output = (po.action == HookAction::Ask ? "Needs approval: " : "Blocked: ") + po.reason;
                    return tr;
                }
            }
        }
    }

    if (hooks) {
        HookOutcome pre = hooks->run_pre_tool(call.name, args);
        if (pre.action != HookAction::Allow) {
            if ((pre.action == HookAction::Defer || pre.action == HookAction::Ask) && has_approval_fn) {
                const std::string reason =
                    pre.reason.empty() ? ("PreToolUse hook requires approval for: " + call.name) : pre.reason;
                if (!ask_interactive(reason, execution_mode_name(exec_mode), /*allow_session_skip=*/false,
                                     /*force_prompt=*/true)) {
                    tr.exit_code = 3;
                    tr.output = "Denied by user: " + reason;
                    return tr;
                }
            } else {
                tr.exit_code = pre.exit_code ? pre.exit_code : 2;
                tr.output = "Blocked by pre_tool hook: " + pre.reason;
                return tr;
            }
        }
    }

    if (call.name == "read_file") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        tr = read_file(fpath,
                       static_cast<int>(args.get("start_line").as_int(1)),
                       static_cast<int>(args.get("end_line").as_int(-1)));
    } else if (call.name == "read_file_hashline") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        tr = read_file_hashline(fpath,
                                static_cast<int>(args.get("start_line").as_int(1)),
                                static_cast<int>(args.get("end_line").as_int(-1)));
    } else if (call.name == "write_file") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        tr.name = "write_file";
        tr.command_hint = "write_file " + fpath;
        std::string content;
        if (!try_pick_str_arg(args, {"content", "contents", "text"}, content)) {
            tr.exit_code = 1;
            tr.output = "Error: write_file requires string parameter 'content'";
        } else {
            auto er = write_file(fpath, content, preview_edits);
            if (!er.ok) {
                tr.exit_code = 1;
                tr.output = "Error: " + er.error;
            } else {
                if (out_diff) *out_diff = er.diff;
                tr.exit_code = 0;
                std::ostringstream oss;
                oss << (er.applied ? "Wrote" : "Preview write for") << " " << er.diff.path
                    << " (+" << er.diff.added << " -" << er.diff.removed << ", "
                    << er.diff.hunks.size() << " hunks)\n";
                for (const auto& h : er.diff.hunks) {
                    oss << h.header << "\n";
                    for (const auto& l : h.lines) oss << l << "\n";
                }
                tr.output = oss.str();
            }
        }
    } else if (call.name == "edit_file_hashline") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        tr.name = "edit_file_hashline";
        tr.command_hint = "edit_file_hashline " + fpath;
        std::vector<HashlineEditOp> ops;
        std::string parse_err;
        if (args.has("edits") && args.get("edits").is_array()) {
            for (const auto& je : args.get("edits").as_arr()) {
                if (!je.is_object()) {
                    parse_err = "edit_file_hashline edit entry must be a JSON object";
                    break;
                }
                HashlineEditOp op;
                std::string kind_s = "replace_range";
                if (je.has("op")) {
                    if (!je.get("op").is_string()) {
                        parse_err = "edit_file_hashline 'op' must be a string (replace, replace_range, insert_after, delete_range)";
                        break;
                    }
                    kind_s = je.get("op").as_str();
                }
                if (kind_s == "replace" || kind_s == "replace_range") {
                    op.kind = HashlineOpKind::ReplaceRange;
                } else if (kind_s == "insert_after") {
                    op.kind = HashlineOpKind::InsertAfter;
                } else if (kind_s == "delete_range") {
                    op.kind = HashlineOpKind::DeleteRange;
                } else {
                    parse_err = "edit_file_hashline unknown op '" + kind_s +
                                "' (allowed: replace, replace_range, insert_after, delete_range)";
                    break;
                }

                op.start_ref = je.get("start").as_str();
                if (op.start_ref.empty()) op.start_ref = je.get("start_ref").as_str();
                if (op.start_ref.empty()) op.start_ref = je.get("anchor").as_str();

                op.end_ref = je.get("end").as_str();
                if (op.end_ref.empty()) op.end_ref = je.get("end_ref").as_str();

                if (op.kind == HashlineOpKind::ReplaceRange || op.kind == HashlineOpKind::InsertAfter) {
                    if (!try_pick_str_arg(je, {"content", "new_text"}, op.new_text)) {
                        parse_err = "edit_file_hashline requires string parameter 'content' for op '" + kind_s + "'";
                        break;
                    }
                } else {
                    (void)try_pick_str_arg(je, {"content", "new_text"}, op.new_text);
                }

                op.expected_range_sha12 = je.get("range_sha12").as_str();
                if (op.expected_range_sha12.empty()) {
                    op.expected_range_sha12 = je.get("expected_range_sha12").as_str();
                }
                ops.push_back(std::move(op));
            }
        }
        if (!parse_err.empty()) {
            tr.exit_code = 1;
            tr.output = "Error: " + parse_err;
        } else {
            std::string exp_sha12 = args.get("expected_sha12").as_str();
            if (exp_sha12.empty()) exp_sha12 = args.get("expected_file_sha12").as_str();
            if (exp_sha12.empty()) exp_sha12 = args.get("sha12").as_str();
            auto er = edit_file_hashline(fpath, ops, preview_edits, exp_sha12);
            if (!er.ok) {
                tr.exit_code = 1;
                tr.output = "Error: " + er.error;
            } else {
                if (out_diff) *out_diff = er.diff;
                tr.exit_code = 0;
                std::ostringstream oss;
                oss << (er.applied ? "Applied" : "Preview") << " hashline diff for " << er.diff.path
                    << " (+" << er.diff.added << " -" << er.diff.removed << ", "
                    << er.diff.hunks.size() << " hunks)\n";
                for (const auto& h : er.diff.hunks) {
                    oss << h.header << "\n";
                    for (const auto& l : h.lines) oss << l << "\n";
                }
                tr.output = oss.str();
            }
        }
    } else if (call.name == "tool_search") {
        tr = tool_search(pick_nonempty_str_arg(args, {"query", "pattern"}));
    } else if (call.name == "load_skill") {
        tr = load_skill(pick_nonempty_str_arg(args, {"name", "skill", "query"}));
    } else if (call.name == "edit_file") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        tr.name = "edit_file";
        tr.command_hint = "edit_file " + fpath;
        std::string tgt;
        const bool has_tgt = try_pick_str_arg(args, {"target", "old_text", "old_string", "old_str"}, tgt);
        std::string repl;
        const bool has_repl = try_pick_str_arg(args, {"replacement", "new_text", "new_string", "new_str"}, repl);
        if (!has_tgt || tgt.empty()) {
            tr.exit_code = 1;
            tr.output = "Error: edit_file requires non-empty string parameter 'target'";
        } else if (!has_repl) {
            tr.exit_code = 1;
            tr.output = "Error: edit_file requires string parameter 'replacement'";
        } else {
            auto er = edit_file(fpath, tgt, repl, preview_edits);
            if (!er.ok) {
                tr.exit_code = 1;
                tr.output = "Error: " + er.error;
            } else {
                if (out_diff) *out_diff = er.diff;
                tr.exit_code = 0;
                std::ostringstream oss;
                oss << (er.applied ? "Applied" : "Preview") << " diff for " << er.diff.path
                    << " (+" << er.diff.added << " -" << er.diff.removed << ", "
                    << er.diff.hunks.size() << " hunks)\n";
                for (const auto& h : er.diff.hunks) {
                    oss << h.header << "\n";
                    for (const auto& l : h.lines) oss << l << "\n";
                }
                tr.output = oss.str();
            }
        }
    } else if (call.name == "list_files") {
        const std::string dir = pick_nonempty_str_arg(args, {"dir", "path"}, ".");
        tr = list_files(dir, static_cast<int>(args.get("max_entries").as_int(200)));
    } else if (call.name == "grep_search") {
        const std::string pat = pick_nonempty_str_arg(args, {"pattern", "query"});
        const std::string dir = pick_nonempty_str_arg(args, {"dir", "path"}, ".");
        tr = grep_search(pat, dir);
    } else if (call.name == "run_command") {
        const std::string cmd = pick_nonempty_str_arg(args, {"cmd", "command"});
        tr = run_command(cmd, static_cast<int>(args.get("timeout_ms").as_int(30000)));
    } else if (call.name == "lsp_diagnostics") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        tr.command_hint = "lsp_diagnostics " + fpath;
        if (fpath.empty()) {
            tr.exit_code = 1;
            tr.output = "Error: lsp_diagnostics requires 'path'";
        } else if (!SafetyPolicy::is_path_within_workspace(workspace_dir_, fpath)) {
            tr.exit_code = 2;
            tr.output = "Error: path escapes workspace: " + fpath;
        } else if (!lsp_manager_) {
            tr.exit_code = 1;
            tr.output = "Error: LSP manager is not attached";
        } else {
            std::vector<LspDiagnostic> diags;
            std::string lerr;
            const int raw_tmo = args.has("timeout_ms") && args.get("timeout_ms").is_number()
                                    ? static_cast<int>(args.get("timeout_ms").as_int(3000))
                                    : 3000;
            const int tmo = std::clamp(raw_tmo, 500, 60000);
            if (!lsp_manager_->get_diagnostics(fpath, diags, tmo, &lerr)) {
                tr.exit_code = 1;
                tr.output = "LSP error: " + lerr;
            } else {
                tr.exit_code = 0;
                if (diags.empty()) {
                    if (!lerr.empty()) {
                        tr.output = lerr + "\n";
                    } else {
                        tr.output = "No diagnostics for " + fpath + ".\n";
                    }
                } else {
                    std::ostringstream oss;
                    constexpr size_t kMaxDiagItems = 100u;
                    constexpr size_t kMaxOutBytes  = 16384u;
                    size_t shown = 0;
                    for (const auto& d : diags) {
                        if (shown >= kMaxDiagItems || oss.str().size() >= kMaxOutBytes) {
                            oss << "... (" << (diags.size() - shown) << " more diagnostics)\n";
                            break;
                        }
                        oss << d.rel_path << ":" << d.line << ":" << d.col
                            << " [" << lsp_severity_label(d.severity) << "]";
                        if (!d.source.empty()) oss << " (" << d.source << ")";
                        oss << ": " << one_line_summary(d.message, 240) << "\n";
                        ++shown;
                    }
                    tr.output = oss.str();
                }
            }
        }
    } else if (call.name == "lsp_definition") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        const int line = static_cast<int>(args.get("line").as_int(0));
        const int col  = static_cast<int>(args.get("col").as_int(
                             args.has("column") ? args.get("column").as_int(0) : 0));
        tr.command_hint = "lsp_definition " + fpath + ":" + std::to_string(line) + ":" + std::to_string(col);
        if (fpath.empty() || line < 1 || col < 1) {
            tr.exit_code = 1;
            tr.output = "Error: lsp_definition requires 'path', 1-based 'line' (>=1), and 1-based 'col' (>=1)";
        } else if (!SafetyPolicy::is_path_within_workspace(workspace_dir_, fpath)) {
            tr.exit_code = 2;
            tr.output = "Error: path escapes workspace: " + fpath;
        } else if (!lsp_manager_) {
            tr.exit_code = 1;
            tr.output = "Error: LSP manager is not attached";
        } else {
            std::vector<LspLocation> locs;
            std::string lerr;
            const int raw_tmo = args.has("timeout_ms") && args.get("timeout_ms").is_number()
                                    ? static_cast<int>(args.get("timeout_ms").as_int(3000))
                                    : 3000;
            const int tmo = std::clamp(raw_tmo, 500, 60000);
            if (!lsp_manager_->goto_definition(fpath, line, col, locs, tmo, &lerr)) {
                tr.exit_code = 1;
                tr.output = "LSP error: " + lerr;
            } else {
                tr.exit_code = 0;
                if (locs.empty()) {
                    tr.output = "No definition found at " + fpath + ":" +
                                std::to_string(line) + ":" + std::to_string(col) + ".\n";
                } else {
                    std::ostringstream oss;
                    constexpr size_t kMaxLocs = 50u;
                    size_t shown = 0;
                    for (const auto& loc : locs) {
                        if (shown >= kMaxLocs) {
                            oss << "... (" << (locs.size() - shown) << " more locations)\n";
                            break;
                        }
                        oss << loc.rel_path << ":" << loc.line << ":" << loc.col << "\n";
                        ++shown;
                    }
                    tr.output = oss.str();
                }
            }
        }
    } else if (call.name == "lsp_symbols") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        const std::string query = pick_nonempty_str_arg(args, {"query", "pattern"});
        const std::string lang  = pick_nonempty_str_arg(args, {"language", "language_id"});
        tr.command_hint = fpath.empty() ? ("lsp_symbols " + query) : ("lsp_symbols " + fpath);
        if (!fpath.empty() && !SafetyPolicy::is_path_within_workspace(workspace_dir_, fpath)) {
            tr.exit_code = 2;
            tr.output = "Error: path escapes workspace: " + fpath;
        } else if (!lsp_manager_) {
            tr.exit_code = 1;
            tr.output = "Error: LSP manager is not attached";
        } else {
            std::vector<LspSymbol> syms;
            std::string lerr;
            const int raw_tmo = args.has("timeout_ms") && args.get("timeout_ms").is_number()
                                    ? static_cast<int>(args.get("timeout_ms").as_int(3000))
                                    : 3000;
            const int tmo = std::clamp(raw_tmo, 500, 60000);
            const bool ok = !fpath.empty()
                                ? lsp_manager_->document_symbols(fpath, syms, tmo, &lerr)
                                : lsp_manager_->workspace_symbols(query, syms, lang, tmo, &lerr);
            if (!ok) {
                tr.exit_code = 1;
                tr.output = "LSP error: " + lerr;
            } else {
                tr.exit_code = 0;
                if (syms.empty()) {
                    tr.output = "No symbols found.\n";
                } else {
                    std::ostringstream oss;
                    constexpr size_t kMaxSyms     = 150u;
                    constexpr size_t kMaxOutBytes = 16384u;
                    size_t shown = 0;
                    for (const auto& s : syms) {
                        if (shown >= kMaxSyms || oss.str().size() >= kMaxOutBytes) {
                            oss << "... (" << (syms.size() - shown) << " more symbols)\n";
                            break;
                        }
                        oss << "[" << s.kind << "] " << s.name;
                        if (!s.rel_path.empty()) {
                            oss << " — " << s.rel_path << ":" << s.line << ":" << s.col;
                        } else if (s.line > 0) {
                            oss << " — :" << s.line << ":" << s.col;
                        }
                        oss << "\n";
                        ++shown;
                    }
                    tr.output = oss.str();
                }
            }
        }
    } else {
        bool dispatched = false;
        if (mcp_manager_ && call.name.rfind("mcp__", 0) == 0) {
            std::string mcp_out, mcp_err;
            bool is_err = false;
            const bool ok = mcp_manager_->invoke(call.name, args, mcp_out, is_err, 30000, &mcp_err);
            tr.command_hint = call.name;
            tr.exit_code    = (ok && !is_err) ? 0 : 1;
            tr.output       = ok ? mcp_out : ("MCP error: " + mcp_err);
            dispatched      = true;
        }
        if (!dispatched) {
            for (const auto& [srv, client] : mcp_clients_) {
                (void)srv;
                if (client && client->has_tool(call.name)) {
                    std::string mcp_out, mcp_err;
                    bool is_err = false;
                    bool ok = client->call_tool(call.name, args, mcp_out, is_err, mcp_err);
                    tr.exit_code = (ok && !is_err) ? 0 : 1;
                    tr.output = ok ? mcp_out : ("MCP error: " + mcp_err);
                    dispatched = true;
                    break;
                }
            }
        }
        if (!dispatched) {
            tr.exit_code = 1;
            tr.output = "Error: unknown tool: " + call.name;
        }
    }

    tr.call_id = call.id;
    if (hooks) {
        (void)hooks->run_post_tool(call.name, tr);
    }
    return tr;
}

} // namespace wh
