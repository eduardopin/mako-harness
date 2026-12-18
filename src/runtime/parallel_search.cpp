#include "harness/parallel_search.hpp"
#include "harness/platform.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <utility>
#ifndef _WIN32
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace wh {

namespace {

namespace fs = std::filesystem;

constexpr int kRgReadTimeoutMs = 15000;

int64_t steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

#ifndef _WIN32
// Verifies every directory component from `canon_dir` up to `/` is a real directory,
// not world-writable (rejects /tmp, /var/tmp, chmod 0777 dirs), and owned by root or my_uid.
bool is_trusted_dir_chain(const fs::path& canon_dir, uid_t my_uid) {
    if (canon_dir.empty() || !canon_dir.is_absolute()) return false;
    fs::path cur = canon_dir;
    while (true) {
        struct stat st{};
        if (::lstat(cur.c_str(), &st) != 0) return false;
        if (!S_ISDIR(st.st_mode)) return false;
        if ((st.st_mode & S_IWOTH) != 0) return false;
        if (st.st_uid != 0 && st.st_uid != my_uid) return false;
        fs::path parent = cur.parent_path();
        if (parent == cur) break;
        cur = std::move(parent);
    }
    return true;
}

std::string check_trusted_binary_in_dir(const std::string& dir_str,
                                        const std::string& name,
                                        uid_t my_uid) {
    if (dir_str.empty() || dir_str.front() != '/') return {};
    // Reject lexical ".." traversal segments
    {
        fs::path dp(dir_str);
        for (const auto& part : dp) {
            if (part == "..") return {};
        }
    }

    struct stat dir_st{};
    if (::stat(dir_str.c_str(), &dir_st) != 0 || !S_ISDIR(dir_st.st_mode)) return {};
    if ((dir_st.st_mode & S_IWOTH) != 0) return {};
    if (dir_st.st_uid != 0 && dir_st.st_uid != my_uid) return {};

    char real_dir_buf[PATH_MAX];
    if (::realpath(dir_str.c_str(), real_dir_buf) == nullptr) return {};
    const fs::path real_dir(real_dir_buf);
    if (!is_trusted_dir_chain(real_dir, my_uid)) return {};

    const fs::path cand = real_dir / name;
    struct stat cand_st{};
    if (::stat(cand.c_str(), &cand_st) != 0 || !S_ISREG(cand_st.st_mode)) return {};
    if ((cand_st.st_mode & S_IWOTH) != 0) return {};
    if (cand_st.st_uid != 0 && cand_st.st_uid != my_uid) return {};
    if (::access(cand.c_str(), X_OK) != 0) return {};

    // Resolve any symlink on the binary itself and verify the target & its directory chain
    char real_bin_buf[PATH_MAX];
    if (::realpath(cand.c_str(), real_bin_buf) == nullptr) return {};
    const fs::path real_bin(real_bin_buf);
    struct stat real_st{};
    if (::lstat(real_bin.c_str(), &real_st) != 0 || !S_ISREG(real_st.st_mode)) return {};
    if ((real_st.st_mode & S_IWOTH) != 0) return {};
    if (real_st.st_uid != 0 && real_st.st_uid != my_uid) return {};
    if (!is_trusted_dir_chain(real_bin.parent_path(), my_uid)) return {};

    return real_bin.string();
}
#endif

// O(P * S) memoized glob matcher supporting `*` (no '/'), `?` (no '/'), `**` (crosses '/'),
// `**/` (zero or more directory segments), and `[abc]`/`[a-z]`/`[!a-z]`.
bool glob_match_dp(const std::string& pat, size_t pi,
                   const std::string& str, size_t si,
                   std::vector<uint8_t>& failed_memo,
                   size_t stride) {
    const size_t key = pi * stride + si;
    if (failed_memo[key] != 0) return false;

    if (pi == pat.size()) {
        if (si == str.size()) return true;
        failed_memo[key] = 1;
        return false;
    }

    // Handle `**`
    if (pat[pi] == '*' && pi + 1 < pat.size() && pat[pi + 1] == '*') {
        size_t next_pi = pi + 2;
        while (next_pi < pat.size() && pat[next_pi] == '*') ++next_pi;

        // `**/` matches zero or more directory segments
        if (next_pi < pat.size() && pat[next_pi] == '/') {
            if (glob_match_dp(pat, next_pi + 1, str, si, failed_memo, stride)) {
                return true;
            }
            const size_t slash = str.find('/', si);
            if (slash != std::string::npos) {
                if (glob_match_dp(pat, pi, str, slash + 1, failed_memo, stride)) {
                    return true;
                }
            }
            failed_memo[key] = 1;
            return false;
        }

        // Trailing `**` matches everything remaining
        if (next_pi == pat.size()) return true;

        // General `**`: match 0 chars OR consume 1 char (including '/')
        if (glob_match_dp(pat, next_pi, str, si, failed_memo, stride)) return true;
        if (si < str.size() && glob_match_dp(pat, pi, str, si + 1, failed_memo, stride)) {
            return true;
        }
        failed_memo[key] = 1;
        return false;
    }

    // Handle single `*` (does not cross '/'): match 0 chars OR consume 1 non-'/' char
    if (pat[pi] == '*') {
        if (glob_match_dp(pat, pi + 1, str, si, failed_memo, stride)) return true;
        if (si < str.size() && str[si] != '/' &&
            glob_match_dp(pat, pi, str, si + 1, failed_memo, stride)) {
            return true;
        }
        failed_memo[key] = 1;
        return false;
    }

    // Handle `?` (matches any single non-'/' char)
    if (pat[pi] == '?') {
        if (si < str.size() && str[si] != '/' &&
            glob_match_dp(pat, pi + 1, str, si + 1, failed_memo, stride)) {
            return true;
        }
        failed_memo[key] = 1;
        return false;
    }

    // Handle character class `[...]`
    if (pat[pi] == '[') {
        if (si < str.size() && str[si] != '/') {
            size_t close = pi + 1;
            bool negate = false;
            if (close < pat.size() && (pat[close] == '!' || pat[close] == '^')) {
                negate = true;
                ++close;
            }
            if (close < pat.size() && pat[close] == ']') ++close;
            while (close < pat.size() && pat[close] != ']') ++close;
            if (close < pat.size() && pat[close] == ']') {
                const unsigned char ch = static_cast<unsigned char>(str[si]);
                bool matched = false;
                size_t j = pi + 1 + (negate ? 1 : 0);
                while (j < close) {
                    if (j + 2 < close && pat[j + 1] == '-') {
                        const unsigned char lo = static_cast<unsigned char>(pat[j]);
                        const unsigned char hi = static_cast<unsigned char>(pat[j + 2]);
                        if (lo <= ch && ch <= hi) matched = true;
                        j += 3;
                    } else {
                        if (static_cast<unsigned char>(pat[j]) == ch) matched = true;
                        ++j;
                    }
                }
                if (negate) matched = !matched;
                if (matched && glob_match_dp(pat, close + 1, str, si + 1, failed_memo, stride)) {
                    return true;
                }
                failed_memo[key] = 1;
                return false;
            }
        }
    }

    // Handle backslash escape
    size_t lit_pi = pi;
    if (pat[lit_pi] == '\\' && lit_pi + 1 < pat.size()) {
        ++lit_pi;
    }

    if (si < str.size() && pat[lit_pi] == str[si] &&
        glob_match_dp(pat, lit_pi + 1, str, si + 1, failed_memo, stride)) {
        return true;
    }

    failed_memo[key] = 1;
    return false;
}

std::string truncate_match_snippet(std::string_view line, size_t match_col_zero_based) {
    if (line.size() <= kMaxSearchSnippetBytes) {
        return std::string(line);
    }
    const size_t col = std::min(match_col_zero_based, line.size());
    size_t start = (col > kMaxSearchSnippetBytes / 2u) ? (col - kMaxSearchSnippetBytes / 2u) : 0u;
    if (start + kMaxSearchSnippetBytes > line.size()) {
        start = line.size() - kMaxSearchSnippetBytes;
    }
    const bool left_ellipsis  = (start > 0u);
    const bool right_ellipsis = (start + kMaxSearchSnippetBytes < line.size());
    const size_t markers = (left_ellipsis ? 3u : 0u) + (right_ellipsis ? 3u : 0u);
    const size_t avail   = kMaxSearchSnippetBytes - markers;
    if (left_ellipsis) {
        start = std::min(start + 3u, line.size() - avail);
    }
    const size_t len = std::min(avail, line.size() - start);

    std::string out;
    out.reserve(kMaxSearchSnippetBytes);
    if (left_ellipsis) out += "...";
    out.append(line.data() + start, len);
    if (right_ellipsis) out += "...";
    return out;
}

size_t estimate_match_bytes(const SearchMatch& m) {
    return m.rel_path.size() + m.text.size() + 16u;
}

struct GitIgnoreRule {
    std::string base_rel; // "" for workspace root, "sub/dir" for nested .gitignore
    std::string pattern;
    bool        negated  = false;
    bool        dir_only = false;
    bool        anchored = false;
};

void parse_gitignore_file(const fs::path& file_path,
                          const std::string& base_rel,
                          std::vector<GitIgnoreRule>& out_rules) {
    std::ifstream in(file_path, std::ios::binary);
    if (!in) return;

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();

        // Strip trailing unescaped spaces
        while (!line.empty() && line.back() == ' ') {
            if (line.size() >= 2 && line[line.size() - 2] == '\\') {
                line.erase(line.size() - 2, 1);
                break;
            }
            line.pop_back();
        }
        if (line.empty()) continue;

        // Comment line (unescaped '#')
        if (line[0] == '#') continue;

        GitIgnoreRule rule;
        rule.base_rel = base_rel;

        size_t pos = 0;
        if (line[0] == '!') {
            rule.negated = true;
            pos = 1;
        } else if (line.size() >= 2 && line[0] == '\\' && (line[1] == '#' || line[1] == '!')) {
            pos = 1;
        }

        std::string pat = line.substr(pos);
        if (pat.empty()) continue;

        // Trailing '/' marks directory-only rule
        if (pat.back() == '/') {
            rule.dir_only = true;
            while (!pat.empty() && pat.back() == '/') pat.pop_back();
        }
        if (pat.empty()) continue;

        // Leading '/' or internal '/' anchors the pattern relative to base_rel
        if (pat.front() == '/') {
            rule.anchored = true;
            pat.erase(0, 1);
        } else if (pat.find('/') != std::string::npos) {
            rule.anchored = true;
        }
        if (pat.empty()) continue;

        rule.pattern = std::move(pat);
        out_rules.push_back(std::move(rule));
    }
}

bool rule_matches_path(const GitIgnoreRule& rule,
                       const std::string& rel_path,
                       bool is_dir) {
    if (rule.dir_only && !is_dir) return false;

    std::string sub_path;
    if (rule.base_rel.empty()) {
        sub_path = rel_path;
    } else {
        if (rel_path.size() <= rule.base_rel.size() ||
            rel_path.compare(0, rule.base_rel.size(), rule.base_rel) != 0 ||
            rel_path[rule.base_rel.size()] != '/') {
            return false;
        }
        sub_path = rel_path.substr(rule.base_rel.size() + 1);
    }

    if (rule.anchored) {
        return glob_match_path(rule.pattern, sub_path);
    }

    const size_t slash = sub_path.rfind('/');
    const std::string basename = (slash == std::string::npos) ? sub_path : sub_path.substr(slash + 1);
    if (glob_match_path(rule.pattern, basename)) return true;
    if (rule.pattern.find("**") != std::string::npos) {
        return glob_match_path(rule.pattern, sub_path);
    }
    return false;
}

bool is_ignored_by_rules(const std::vector<GitIgnoreRule>& rules,
                         const std::string& rel_path,
                         bool is_dir) {
    bool ignored = false;
    for (const auto& rule : rules) {
        if (rule_matches_path(rule, rel_path, is_dir)) {
            ignored = !rule.negated;
        }
    }
    return ignored;
}

bool is_hardcoded_skipped_dir(const std::string& name) {
    return name == ".git" || name == "build" || name == "node_modules";
}

bool matches_glob_filter(const std::string& glob_filter, const std::string& rel_path) {
    if (glob_filter.empty()) return true;
    if (glob_filter.find('/') != std::string::npos || glob_filter.find("**") != std::string::npos) {
        return glob_match_path(glob_filter, rel_path);
    }
    const size_t slash = rel_path.rfind('/');
    const std::string basename = (slash == std::string::npos) ? rel_path : rel_path.substr(slash + 1);
    return glob_match_path(glob_filter, basename);
}

struct CandidateFile {
    fs::path    abs_path;
    std::string rel_path;
};

void walk_workspace(const fs::path& dir_abs,
                    const std::string& dir_rel,
                    size_t max_file_bytes,
                    const std::string& glob_filter,
                    std::vector<GitIgnoreRule>& rules_stack,
                    std::vector<CandidateFile>& out_files) {
    const size_t saved_rules_size = rules_stack.size();

    std::error_code ec;
    const fs::path gi_path = dir_abs / ".gitignore";
    if (fs::is_regular_file(gi_path, ec)) {
        parse_gitignore_file(gi_path, dir_rel, rules_stack);
    }

    std::vector<fs::directory_entry> entries;
    fs::directory_iterator it(dir_abs, fs::directory_options::skip_permission_denied, ec);
    if (!ec) {
        for (const auto& entry : it) {
            entries.push_back(entry);
        }
    }

    for (const auto& entry : entries) {
        std::error_code eec;
        if (entry.is_symlink(eec)) continue;

        const std::string name = entry.path().filename().string();
        if (name.empty()) continue;

        const std::string child_rel = dir_rel.empty() ? name : (dir_rel + "/" + name);
        const bool is_dir = entry.is_directory(eec);
        if (eec) continue;

        if (is_dir) {
            if (is_hardcoded_skipped_dir(name)) continue;
            if (is_ignored_by_rules(rules_stack, child_rel, /*is_dir=*/true)) continue;
            walk_workspace(entry.path(), child_rel, max_file_bytes, glob_filter, rules_stack, out_files);
            continue;
        }

        if (!entry.is_regular_file(eec) || eec) continue;
        if (is_ignored_by_rules(rules_stack, child_rel, /*is_dir=*/false)) continue;
        if (!matches_glob_filter(glob_filter, child_rel)) continue;

        const uintmax_t fsize = entry.file_size(eec);
        if (eec || fsize == 0) continue;
        if (max_file_bytes > 0 && fsize > max_file_bytes) continue;

        out_files.push_back(CandidateFile{entry.path(), child_rel});
    }

    rules_stack.resize(saved_rules_size);
}

std::string to_lower_ascii(const std::string& s) {
    std::string out;
    out.resize(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
}

size_t find_case_insensitive(std::string_view haystack, const std::string& needle_lower) {
    if (needle_lower.empty()) return 0;
    if (haystack.size() < needle_lower.size()) return std::string::npos;
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle_lower.begin(), needle_lower.end(),
        [](char a, char b) {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(a))) == b;
        });
    if (it == haystack.end()) return std::string::npos;
    return static_cast<size_t>(it - haystack.begin());
}

bool match_less(const SearchMatch& a, const SearchMatch& b) {
    if (a.rel_path != b.rel_path) return a.rel_path < b.rel_path;
    if (a.line != b.line) return a.line < b.line;
    return a.col < b.col;
}

// Parse one line of `rg -n --column --with-filename` output: `path:line:col:text`
bool parse_rg_line(const std::string& raw_line, SearchMatch& out) {
    std::string_view line(raw_line);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty()) return false;

    size_t pos = 0;
    while (pos < line.size()) {
        size_t c1 = line.find(':', pos);
        if (c1 == std::string_view::npos || c1 == 0) return false;

        size_t p = c1 + 1;
        size_t l_start = p;
        while (p < line.size() && std::isdigit(static_cast<unsigned char>(line[p]))) ++p;
        if (p == l_start || p >= line.size() || line[p] != ':') {
            pos = c1 + 1;
            continue;
        }
        size_t c2 = p;
        p = c2 + 1;
        size_t col_start = p;
        while (p < line.size() && std::isdigit(static_cast<unsigned char>(line[p]))) ++p;
        if (p == col_start || p >= line.size() || line[p] != ':') {
            pos = c1 + 1;
            continue;
        }
        size_t c3 = p;

        std::string rel(line.substr(0, c1));
        if (rel.rfind("./", 0) == 0) rel.erase(0, 2);
        out.rel_path = std::move(rel);
        out.line     = std::atoi(std::string(line.substr(l_start, c2 - l_start)).c_str());
        out.col      = std::atoi(std::string(line.substr(col_start, c3 - col_start)).c_str());
        const size_t col0 = (out.col > 0) ? static_cast<size_t>(out.col - 1) : 0u;
        out.text     = truncate_match_snippet(line.substr(c3 + 1), col0);
        return true;
    }
    return false;
}

void enforce_result_budgets(SearchReport& report, const SearchOptions& opts) {
    std::sort(report.matches.begin(), report.matches.end(), match_less);

    // Guarantee at most 1 match per (rel_path, line)
    if (report.matches.size() > 1) {
        std::vector<SearchMatch> deduped;
        deduped.reserve(report.matches.size());
        for (auto& m : report.matches) {
            if (!deduped.empty() &&
                deduped.back().rel_path == m.rel_path &&
                deduped.back().line == m.line) {
                continue;
            }
            deduped.push_back(std::move(m));
        }
        report.matches = std::move(deduped);
    }

    if (opts.max_results > 0 && report.matches.size() > opts.max_results) {
        report.matches.resize(opts.max_results);
        report.truncated = true;
    }

    // Enforce strict 256 KiB total output byte budget
    size_t total_bytes = 0;
    size_t keep_count  = 0;
    for (const auto& m : report.matches) {
        const size_t mb = estimate_match_bytes(m);
        if (keep_count > 0 && total_bytes + mb > kMaxSearchTotalBytes) {
            report.truncated = true;
            break;
        }
        total_bytes += mb;
        ++keep_count;
    }
    if (keep_count < report.matches.size()) {
        report.matches.resize(keep_count);
    }
}

// Fast-path invocation of `rg` via fork/execv (no shell, zero injection, O_CLOEXEC pipe, poll deadline).
bool run_rg_search(const std::string& workspace_dir,
                   const SearchOptions& opts,
                   const std::string& rg_bin,
                   SearchReport& report) {
#ifdef _WIN32
    (void)workspace_dir;
    (void)opts;
    (void)rg_bin;
    (void)report;
    return false;
#else
    std::vector<std::string> argv;
    argv.push_back(rg_bin);
    argv.push_back("-n");
    argv.push_back("--column");
    argv.push_back("--with-filename");
    argv.push_back("--no-heading");
    argv.push_back("--color");
    argv.push_back("never");
    argv.push_back("--no-require-git");
    argv.push_back("--hidden");
    argv.push_back("--max-columns");
    argv.push_back(std::to_string(kMaxSearchSnippetBytes));
    argv.push_back("--max-columns-preview");
    if (opts.max_results > 0) {
        argv.push_back("--max-count");
        argv.push_back(std::to_string(opts.max_results));
    }
    if (!opts.regex) {
        argv.push_back("--fixed-strings");
    }
    if (!opts.case_sensitive) {
        argv.push_back("--ignore-case");
    }
    if (opts.max_file_bytes > 0) {
        argv.push_back("--max-filesize");
        argv.push_back(std::to_string(opts.max_file_bytes));
    }
    if (!opts.glob_filter.empty()) {
        argv.push_back("--glob");
        argv.push_back(opts.glob_filter);
    }
    // Always skip .git/, build/, node_modules/ for consistency with native fallback
    argv.push_back("--glob");
    argv.push_back("!.git");
    argv.push_back("--glob");
    argv.push_back("!.git/**");
    argv.push_back("--glob");
    argv.push_back("!build/**");
    argv.push_back("--glob");
    argv.push_back("!node_modules/**");
    if (opts.threads > 0) {
        argv.push_back("-j");
        argv.push_back(std::to_string(opts.threads));
    }
    argv.push_back("--");
    argv.push_back(opts.query);
    argv.push_back(".");

    int out_pipe[2] = {-1, -1};
    if (::pipe2(out_pipe, O_CLOEXEC) != 0) return false;

    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (auto& a : argv) cargv.push_back(a.data());
    cargv.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        return false;
    }

    if (pid == 0) {
        ::close(out_pipe[0]);
        if (!workspace_dir.empty()) {
            if (::chdir(workspace_dir.c_str()) != 0) _exit(126);
        }
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::close(out_pipe[1]);
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        ::execv(rg_bin.c_str(), cargv.data());
        _exit(127);
    }

    ::close(out_pipe[1]);
    int fd = out_pipe[0];
    (void)::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);

    std::string buf;
    char tmp[8192];
    const size_t soft_cap = (opts.max_results > 0)
                                ? std::max<size_t>(opts.max_results * 4, 1000)
                                : 0;
    const size_t soft_bytes_cap = kMaxSearchTotalBytes * 2u;
    size_t captured_bytes = 0;
    bool hit_cap   = false;
    bool timed_out = false;
    std::set<std::string> matched_files;
    std::set<std::pair<std::string, int>> seen_lines;

    auto consume_lines = [&](bool flush_tail) {
        size_t nl = buf.find('\n');
        while (nl != std::string::npos) {
            std::string line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            SearchMatch m;
            if (parse_rg_line(line, m)) {
                auto key = std::make_pair(m.rel_path, m.line);
                if (seen_lines.insert(std::move(key)).second) {
                    matched_files.insert(m.rel_path);
                    captured_bytes += estimate_match_bytes(m);
                    report.matches.push_back(std::move(m));
                    if ((soft_cap > 0 && report.matches.size() >= soft_cap) ||
                        captured_bytes >= soft_bytes_cap) {
                        hit_cap = true;
                        return;
                    }
                }
            }
            nl = buf.find('\n');
        }
        // Guard against an unbounded single line without newline
        if (buf.size() > 65536u) {
            buf.resize(4096u);
        }
        if (flush_tail && !buf.empty()) {
            SearchMatch m;
            if (parse_rg_line(buf, m)) {
                auto key = std::make_pair(m.rel_path, m.line);
                if (seen_lines.insert(std::move(key)).second) {
                    matched_files.insert(m.rel_path);
                    report.matches.push_back(std::move(m));
                }
            }
            buf.clear();
        }
    };

    const int64_t deadline = steady_now_ms() + kRgReadTimeoutMs;
    while (!hit_cap && fd >= 0) {
        const int64_t rem = deadline - steady_now_ms();
        if (rem <= 0) {
            timed_out = true;
            break;
        }
        struct pollfd pfd{};
        pfd.fd     = fd;
        pfd.events = POLLIN;
        int prc = ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 250)));
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (prc == 0) continue;

        ssize_t n = ::read(fd, tmp, sizeof(tmp));
        if (n > 0) {
            buf.append(tmp, static_cast<size_t>(n));
            consume_lines(false);
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
        break;
    }
    if (!hit_cap && !timed_out) consume_lines(true);
    if (fd >= 0) ::close(fd);

    if (hit_cap || timed_out) {
        (void)::kill(pid, SIGTERM);
        int st = 0;
        bool reaped = false;
        for (int i = 0; i < 20; ++i) {
            if (::waitpid(pid, &st, WNOHANG) == pid) {
                reaped = true;
                break;
            }
            ::usleep(5000);
        }
        if (!reaped) {
            (void)::kill(pid, SIGKILL);
            while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        }
        report.truncated = true;
    } else {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        if (WIFEXITED(status)) {
            int ec = WEXITSTATUS(status);
            // rg exit codes: 0 = matches found, 1 = no matches, 2 = error
            if (ec >= 2) {
                report.matches.clear();
                report.truncated = false;
                return false;
            }
        }
    }

    enforce_result_budgets(report, opts);
    report.files_scanned = matched_files.size();
    report.used_rg       = true;
    return true;
#endif
}

void scan_single_file(const CandidateFile& cf,
                      const SearchOptions& opts,
                      const std::string& needle_lower,
                      const std::regex* re,
                      std::vector<SearchMatch>& local_matches,
                      std::atomic<size_t>& global_matches,
                      std::atomic<size_t>& global_bytes,
                      size_t global_soft_cap,
                      std::atomic<bool>& any_truncated,
                      std::atomic<size_t>& files_scanned) {
    std::ifstream in(cf.abs_path, std::ios::binary);
    if (!in) return;

    // Read first 4 KiB to detect binary NUL bytes
    char probe[4096];
    in.read(probe, sizeof(probe));
    const std::streamsize probe_len = in.gcount();
    if (probe_len <= 0) return;
    if (std::memchr(probe, '\0', static_cast<size_t>(probe_len)) != nullptr) {
        return; // Binary file — skip
    }

    files_scanned.fetch_add(1, std::memory_order_relaxed);

    std::string content;
    content.assign(probe, static_cast<size_t>(probe_len));
    if (!in.eof()) {
        char chunk[16384];
        while (in) {
            in.read(chunk, sizeof(chunk));
            std::streamsize n = in.gcount();
            if (n > 0) content.append(chunk, static_cast<size_t>(n));
            if (opts.max_file_bytes > 0 && content.size() > opts.max_file_bytes) {
                return;
            }
        }
    }

    constexpr size_t kGlobalBytesSoftCap = kMaxSearchTotalBytes * 2u;
    int line_no = 0;
    size_t line_start = 0;
    while (line_start < content.size()) {
        ++line_no;
        size_t nl = content.find('\n', line_start);
        size_t line_end = (nl == std::string::npos) ? content.size() : nl;
        size_t clean_end = line_end;
        if (clean_end > line_start && content[clean_end - 1] == '\r') {
            --clean_end;
        }
        const std::string_view line_sv(content.data() + line_start, clean_end - line_start);
        const size_t cur_line_start = line_start;
        line_start = (nl == std::string::npos) ? content.size() : (nl + 1);

        if ((global_soft_cap > 0 &&
             global_matches.load(std::memory_order_relaxed) >= global_soft_cap) ||
            global_bytes.load(std::memory_order_relaxed) >= kGlobalBytesSoftCap) {
            any_truncated.store(true, std::memory_order_relaxed);
            return;
        }

        // Emit AT MOST 1 match per line (prevents minified-line OOM amplification)
        bool found_on_line = false;
        size_t match_col0  = 0;

        if (opts.regex && re != nullptr) {
            try {
                std::smatch sm;
                const auto b = content.cbegin() + static_cast<std::ptrdiff_t>(cur_line_start);
                const auto e = content.cbegin() + static_cast<std::ptrdiff_t>(clean_end);
                if (std::regex_search(b, e, sm, *re)) {
                    found_on_line = true;
                    match_col0    = static_cast<size_t>(sm.position());
                }
            } catch (const std::regex_error&) {
                return;
            }
        } else if (opts.case_sensitive) {
            const size_t found = line_sv.find(opts.query);
            if (found != std::string_view::npos) {
                found_on_line = true;
                match_col0    = found;
            }
        } else {
            const size_t found = find_case_insensitive(line_sv, needle_lower);
            if (found != std::string::npos) {
                found_on_line = true;
                match_col0    = found;
            }
        }

        if (found_on_line) {
            SearchMatch m;
            m.rel_path = cf.rel_path;
            m.line     = line_no;
            m.col      = static_cast<int>(match_col0) + 1;
            m.text     = truncate_match_snippet(line_sv, match_col0);
            const size_t mb = estimate_match_bytes(m);
            local_matches.push_back(std::move(m));

            const size_t new_cnt   = global_matches.fetch_add(1, std::memory_order_relaxed) + 1;
            const size_t new_bytes = global_bytes.fetch_add(mb, std::memory_order_relaxed) + mb;
            if ((global_soft_cap > 0 && new_cnt >= global_soft_cap) ||
                new_bytes >= kGlobalBytesSoftCap) {
                any_truncated.store(true, std::memory_order_relaxed);
                return;
            }
        }
    }
}

} // namespace

std::string resolve_trusted_system_binary(const char* name) {
    if (!name || !*name) return {};
    const std::string bin_name(name);
    if (bin_name == "." || bin_name == ".." || bin_name.find('/') != std::string::npos ||
        bin_name.find('\\') != std::string::npos) {
        return {};
    }
#ifdef _WIN32
    return find_executable_in_path(bin_name);
#else
    const uid_t my_uid = ::geteuid();

    // 1. Prefer trusted standard system directories first
    static constexpr const char* kTrustedSystemDirs[] = {
        "/usr/bin",
        "/bin",
        "/usr/local/bin",
    };
    for (const char* sys_dir : kTrustedSystemDirs) {
        std::string found = check_trusted_binary_in_dir(sys_dir, bin_name, my_uid);
        if (!found.empty()) return found;
    }

    // 2. Fallback: scan PATH rejecting empty, relative, world-writable, or foreign-owned dirs
    const char* path_env = std::getenv("PATH");
    if (!path_env || !*path_env) return {};
    const std::string path_str(path_env);
    size_t start = 0;
    while (start <= path_str.size()) {
        const size_t colon = path_str.find(':', start);
        const std::string dir = (colon == std::string::npos)
                                    ? path_str.substr(start)
                                    : path_str.substr(start, colon - start);
        if (!dir.empty() && dir.front() == '/') {
            std::string found = check_trusted_binary_in_dir(dir, bin_name, my_uid);
            if (!found.empty()) return found;
        }
        if (colon == std::string::npos) break;
        start = colon + 1;
    }
    return {};
#endif
}

bool is_rg_available() {
    return !resolve_trusted_system_binary("rg").empty();
}

bool glob_match_path(const std::string& pattern, const std::string& path) {
    // Collapse redundant runs of 3+ '*' to '**' to keep state space compact
    std::string norm_pat;
    norm_pat.reserve(pattern.size());
    size_t star_run = 0;
    for (char c : pattern) {
        if (c == '*') {
            ++star_run;
            if (star_run <= 2) norm_pat.push_back(c);
        } else {
            star_run = 0;
            norm_pat.push_back(c);
        }
    }

    const size_t p_len = norm_pat.size();
    const size_t s_len = path.size();
    const size_t stride = s_len + 1u;
    // Guard against absurdly huge DP table allocation
    if (p_len > 4096u || s_len > 16384u) return false;

    std::vector<uint8_t> failed_memo((p_len + 1u) * stride, 0u);
    return glob_match_dp(norm_pat, 0, path, 0, failed_memo, stride);
}

SearchReport parallel_search(const std::string& workspace_dir, const SearchOptions& opts) {
    const auto t0 = std::chrono::steady_clock::now();
    SearchReport report;

    auto finish = [&]() -> SearchReport {
        const auto t1 = std::chrono::steady_clock::now();
        report.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        return report;
    };

    if (opts.query.empty()) {
        return finish();
    }

    std::error_code ec;
    const fs::path root = workspace_dir.empty() ? fs::current_path(ec) : fs::path(workspace_dir);
    if (ec || !fs::exists(root, ec) || !fs::is_directory(root, ec)) {
        return finish();
    }

    // Fast-path: ripgrep (`rg`) when requested and resolved from a trusted directory
    if (opts.prefer_rg) {
        const std::string rg_bin = resolve_trusted_system_binary("rg");
        if (!rg_bin.empty()) {
            if (run_rg_search(root.string(), opts, rg_bin, report)) {
                return finish();
            }
            report = SearchReport{};
        }
    }

    // Native C++20 multithreaded fallback
    if (opts.regex) {
        try {
            auto flags = std::regex::ECMAScript |
                         (opts.case_sensitive ? std::regex::flag_type{} : std::regex::icase);
            std::regex test_re(opts.query, flags);
            (void)test_re;
        } catch (const std::regex_error&) {
            return finish();
        }
    }

    std::vector<GitIgnoreRule> rules_stack;
    std::vector<CandidateFile> candidates;
    walk_workspace(root, "", opts.max_file_bytes, opts.glob_filter, rules_stack, candidates);

    if (candidates.empty()) {
        return finish();
    }

    std::sort(candidates.begin(), candidates.end(),
              [](const CandidateFile& a, const CandidateFile& b) {
                  return a.rel_path < b.rel_path;
              });

    const unsigned int hw = std::max(1u, std::thread::hardware_concurrency());
    int requested_threads = (opts.threads > 0)
                                ? opts.threads
                                : static_cast<int>(std::min<unsigned int>(hw, 8u));
    const size_t worker_count = std::max<size_t>(
        1, std::min<size_t>(static_cast<size_t>(requested_threads), candidates.size()));

    const std::string needle_lower = opts.case_sensitive ? std::string{} : to_lower_ascii(opts.query);
    const size_t global_soft_cap =
        (opts.max_results > 0) ? std::max<size_t>(opts.max_results * 8, 2000) : 0;

    std::atomic<size_t> next_file{0};
    std::atomic<size_t> global_matches{0};
    std::atomic<size_t> global_bytes{0};
    std::atomic<size_t> files_scanned{0};
    std::atomic<bool>   any_truncated{false};
    std::vector<std::vector<SearchMatch>> per_worker_matches(worker_count);

    auto worker_fn = [&](size_t worker_id) {
        std::regex compiled_re;
        const std::regex* re_ptr = nullptr;
        if (opts.regex) {
            auto flags = std::regex::ECMAScript |
                         (opts.case_sensitive ? std::regex::flag_type{} : std::regex::icase);
            compiled_re = std::regex(opts.query, flags);
            re_ptr = &compiled_re;
        }
        auto& local = per_worker_matches[worker_id];
        while (true) {
            const size_t idx = next_file.fetch_add(1, std::memory_order_relaxed);
            if (idx >= candidates.size()) break;
            if ((global_soft_cap > 0 &&
                 global_matches.load(std::memory_order_relaxed) >= global_soft_cap) ||
                global_bytes.load(std::memory_order_relaxed) >= kMaxSearchTotalBytes * 2u) {
                any_truncated.store(true, std::memory_order_relaxed);
                break;
            }
            scan_single_file(candidates[idx], opts, needle_lower, re_ptr,
                             local, global_matches, global_bytes, global_soft_cap,
                             any_truncated, files_scanned);
        }
    };

    if (worker_count == 1) {
        worker_fn(0);
    } else {
        std::vector<std::thread> workers;
        workers.reserve(worker_count);
        for (size_t w = 0; w < worker_count; ++w) {
            workers.emplace_back(worker_fn, w);
        }
        for (auto& t : workers) t.join();
    }

    size_t total_found = 0;
    for (const auto& v : per_worker_matches) total_found += v.size();
    report.matches.reserve(total_found);
    for (auto& v : per_worker_matches) {
        for (auto& m : v) report.matches.push_back(std::move(m));
    }

    enforce_result_budgets(report, opts);
    if (any_truncated.load(std::memory_order_relaxed)) {
        report.truncated = true;
    }

    report.files_scanned = files_scanned.load(std::memory_order_relaxed);
    report.used_rg       = false;
    return finish();
}

} // namespace wh
