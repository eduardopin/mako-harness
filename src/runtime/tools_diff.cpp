#include "harness/tools.hpp"
#include "harness/sha256.hpp"

#include <algorithm>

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

} // namespace wh
