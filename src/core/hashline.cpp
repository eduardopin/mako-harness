#include "harness/hashline.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <set>
#include <sstream>

namespace wh {

namespace {

struct LineSplit {
    std::vector<std::string> lines;
    bool                     trailing_newline = false;
};

LineSplit split_lines_preserving_nl(const std::string& text) {
    LineSplit out;
    if (text.empty()) return out;
    out.trailing_newline = (text.back() == '\n');
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) {
            out.lines.push_back(text.substr(pos));
            break;
        }
        out.lines.push_back(text.substr(pos, nl - pos));
        pos = nl + 1;
    }
    return out;
}

std::vector<std::string> split_replacement_lines(const std::string& new_text) {
    if (new_text.empty()) return {};
    std::string view = new_text;
    // Ignore one trailing newline so "int x = 2;\n" inserts 1 line, not 2.
    if (!view.empty() && view.back() == '\n') {
        view.pop_back();
    }
    std::vector<std::string> lines;
    size_t pos = 0;
    for (;;) {
        size_t nl = view.find('\n', pos);
        if (nl == std::string::npos) {
            std::string seg = view.substr(pos);
            if (!seg.empty() && seg.back() == '\r') seg.pop_back();
            lines.push_back(std::move(seg));
            break;
        }
        std::string seg = view.substr(pos, nl - pos);
        if (!seg.empty() && seg.back() == '\r') seg.pop_back();
        lines.push_back(std::move(seg));
        pos = nl + 1;
    }
    return lines;
}

std::string strip_cr(std::string_view sv) {
    if (!sv.empty() && sv.back() == '\r') {
        sv.remove_suffix(1);
    }
    return std::string(sv);
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool is_summary_line(const std::string& line) {
    const std::string low = to_lower_ascii(line);
    if (low.find("[==========]") != std::string::npos) return true;
    if (low.find("[  passed  ]") != std::string::npos) return true;
    if (low.find("[  failed  ]") != std::string::npos) return true;
    if (low.find("passed") != std::string::npos &&
        (low.find("failed") != std::string::npos || low.find("tests") != std::string::npos ||
         low.find("assertions") != std::string::npos || low.find("suite") != std::string::npos)) {
        return true;
    }
    if (low.rfind("pass", 0) == 0 || low.rfind("fail", 0) == 0 ||
        low.find(" pass:") != std::string::npos || low.find(" fail:") != std::string::npos ||
        low.find("test result:") != std::string::npos ||
        low.find("tests passed") != std::string::npos ||
        low.find("tests failed") != std::string::npos ||
        low.find("summary:") != std::string::npos) {
        return true;
    }
    return false;
}

bool is_error_line(const std::string& line) {
    const std::string low = to_lower_ascii(line);
    return low.find("error:") != std::string::npos ||
           low.find("fatal:") != std::string::npos ||
           low.find("fatal error") != std::string::npos ||
           low.find("[fail]") != std::string::npos ||
           low.find("fail ") == 0 ||
           low.find("failed:") != std::string::npos ||
           low.find("undefined reference") != std::string::npos ||
           low.find("assertion") != std::string::npos ||
           low.find("segmentation fault") != std::string::npos ||
           low.find("traceback") != std::string::npos ||
           low.find("exception:") != std::string::npos ||
           low.find("panic:") != std::string::npos ||
           low.find("check(") != std::string::npos;
}

} // namespace

std::string compute_line_hash(std::string_view line) {
    // Strip trailing '\r' and outer horizontal whitespace so indentation mistakes
    // do not break anchors while any content change changes the hash.
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
        line.remove_suffix(1);
    }
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
        line.remove_prefix(1);
    }

    // FNV-1a 32-bit + Murmur3 fmix32 finalizer folded to 8 bits (2 hex chars).
    uint32_t h = 2166136261u;
    for (unsigned char c : line) {
        h ^= static_cast<uint32_t>(c);
        h *= 16777619u;
    }
    h ^= h >> 16;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    h *= 0xc2b2ae35u;
    h ^= h >> 16;

    const uint8_t folded = static_cast<uint8_t>((h ^ (h >> 8) ^ (h >> 16) ^ (h >> 24)) & 0xFFu);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(2, '0');
    out[0] = kHex[(folded >> 4) & 0x0Fu];
    out[1] = kHex[folded & 0x0Fu];
    return out;
}

std::string compute_content_sha12(std::string_view content) {
    return Sha256::hash_hex(content.data(), content.size(), 12);
}

std::string compute_range_sha12(const std::string& content, int start_line, int end_line) {
    auto sp = split_lines_preserving_nl(content);
    const int total = static_cast<int>(sp.lines.size());
    if (total == 0 || start_line < 1 || end_line < start_line || end_line > total) {
        return {};
    }
    Sha256 h;
    for (int ln = start_line; ln <= end_line; ++ln) {
        if (ln > start_line) h.update("\n");
        h.update(sp.lines[static_cast<size_t>(ln - 1)]);
    }
    return Sha256::hex(h.finalize(), 12);
}

bool parse_hashline_anchor(const std::string& ref, HashlineAnchor& out, std::string* err_out) {
    out = HashlineAnchor{};

    // Trim surrounding whitespace and strip optional "|content" suffix if copied from slice.
    size_t start = 0;
    while (start < ref.size() && std::isspace(static_cast<unsigned char>(ref[start]))) ++start;
    size_t end = ref.find('|', start);
    if (end == std::string::npos) end = ref.size();
    while (end > start && std::isspace(static_cast<unsigned char>(ref[end - 1]))) --end;

    std::string_view tok(ref.data() + start, end - start);
    size_t hash_pos = tok.find('#');
    if (hash_pos == std::string_view::npos || hash_pos == 0) {
        if (err_out) *err_out = "invalid hashline anchor (expected LINE#HH): '" + ref + "'";
        return false;
    }

    std::string_view line_part = tok.substr(0, hash_pos);
    std::string_view hex_part  = tok.substr(hash_pos + 1);

    int line_no = 0;
    for (unsigned char c : line_part) {
        if (!std::isdigit(c)) {
            if (err_out) *err_out = "invalid line number in hashline anchor: '" + ref + "'";
            return false;
        }
        if (line_no > 100000000) {
            if (err_out) *err_out = "line number overflow in hashline anchor: '" + ref + "'";
            return false;
        }
        line_no = line_no * 10 + (c - '0');
    }
    if (line_no < 1) {
        if (err_out) *err_out = "line number must be >= 1 in hashline anchor: '" + ref + "'";
        return false;
    }

    if (hex_part.size() != 2) {
        if (err_out) *err_out = "hash must be exactly 2 hex chars in hashline anchor: '" + ref + "'";
        return false;
    }
    std::string norm_hex;
    norm_hex.reserve(2);
    for (unsigned char c : hex_part) {
        if (!std::isxdigit(c)) {
            if (err_out) *err_out = "non-hex hash in hashline anchor: '" + ref + "'";
            return false;
        }
        norm_hex.push_back(static_cast<char>(std::tolower(c)));
    }

    out.line = line_no;
    out.hash = std::move(norm_hex);
    return true;
}

std::string format_hashline_slice(const std::string& content,
                                  int start_line,
                                  int end_line,
                                  int max_lines) {
    auto sp = split_lines_preserving_nl(content);
    const int total = static_cast<int>(sp.lines.size());
    if (total == 0) return {};

    int s = std::max(1, start_line);
    if (s > total) return {};

    int e = total;
    bool truncated = false;
    if (end_line > 0) {
        e = std::min(total, end_line);
    } else if (max_lines > 0 && (total - s + 1) > max_lines) {
        e = s + max_lines - 1;
        truncated = true;
    }
    if (e < s) return {};

    std::ostringstream oss;
    for (int ln = s; ln <= e; ++ln) {
        const std::string clean = strip_cr(sp.lines[static_cast<size_t>(ln - 1)]);
        oss << ln << '#' << compute_line_hash(clean) << '|' << clean << '\n';
    }
    if (truncated) {
        oss << "# [showing lines " << s << "-" << e << " of " << total
            << " total; pass start_line/end_line for more]\n";
    }
    return oss.str();
}

HashlineApplyResult apply_hashline_edits(const std::string& original,
                                         const std::vector<HashlineEditOp>& edits,
                                         const std::string& expected_file_sha12) {
    HashlineApplyResult res;
    if (edits.empty()) {
        res.error = "no hashline edits provided";
        return res;
    }

    if (!expected_file_sha12.empty()) {
        const std::string norm_expected = to_lower_ascii(expected_file_sha12);
        const std::string actual_file   = compute_content_sha12(original);
        if (norm_expected != actual_file) {
            res.ok            = false;
            res.expected_hash = norm_expected;
            res.actual_hash   = actual_file;
            res.error = "hashline_file_sha12_mismatch: expected \"" + norm_expected +
                        "\", actual \"" + actual_file +
                        "\" (file modified externally; re-read with read_file_hashline)";
            return res;
        }
    }

    auto sp = split_lines_preserving_nl(original);
    const int total = static_cast<int>(sp.lines.size());

    struct ValidatedOp {
        HashlineOpKind kind = HashlineOpKind::ReplaceRange;
        int            start_line = 0; // 1-based inclusive
        int            end_line   = 0; // 1-based inclusive
        std::string    new_text;
        size_t         orig_order = 0;
    };

    std::vector<ValidatedOp> ops;
    ops.reserve(edits.size());

    auto make_mismatch = [&](int line, const std::string& expected, const std::string& actual) {
        HashlineApplyResult err;
        err.ok              = false;
        err.mismatched_line = line;
        err.expected_hash   = expected;
        err.actual_hash     = actual;
        err.mismatch_context = format_hashline_slice(
            original, std::max(1, line - 2), std::min(total, line + 2), 0);
        std::ostringstream oss;
        oss << "hashline_mismatch: line " << line
            << " expected \"" << expected << "\", actual \"" << actual << "\"";
        if (!err.mismatch_context.empty()) {
            oss << "\nCurrent context:\n" << err.mismatch_context;
        }
        err.error = oss.str();
        return err;
    };

    // Phase 1: Parse & verify EVERY anchor BEFORE mutating anything (atomic!).
    for (size_t idx = 0; idx < edits.size(); ++idx) {
        const auto& ed = edits[idx];
        HashlineAnchor sa;
        std::string parse_err;
        if (!parse_hashline_anchor(ed.start_ref, sa, &parse_err)) {
            res.error = "edit[" + std::to_string(idx) + "] start_ref: " + parse_err;
            return res;
        }
        if (sa.line < 1 || sa.line > total) {
            res.error = "hashline_out_of_range: line " + std::to_string(sa.line) +
                        " outside [1.." + std::to_string(total) + "]";
            return res;
        }
        const std::string actual_start = compute_line_hash(sp.lines[static_cast<size_t>(sa.line - 1)]);
        if (actual_start != sa.hash) {
            return make_mismatch(sa.line, sa.hash, actual_start);
        }

        HashlineAnchor ea = sa;
        if (ed.kind != HashlineOpKind::InsertAfter && !ed.end_ref.empty()) {
            if (!parse_hashline_anchor(ed.end_ref, ea, &parse_err)) {
                res.error = "edit[" + std::to_string(idx) + "] end_ref: " + parse_err;
                return res;
            }
            if (ea.line < 1 || ea.line > total) {
                res.error = "hashline_out_of_range: end line " + std::to_string(ea.line) +
                            " outside [1.." + std::to_string(total) + "]";
                return res;
            }
            if (ea.line < sa.line) {
                res.error = "hashline_invalid_range: end line " + std::to_string(ea.line) +
                            " < start line " + std::to_string(sa.line);
                return res;
            }
            const std::string actual_end = compute_line_hash(sp.lines[static_cast<size_t>(ea.line - 1)]);
            if (actual_end != ea.hash) {
                return make_mismatch(ea.line, ea.hash, actual_end);
            }
        }

        if (ed.kind != HashlineOpKind::InsertAfter && !ed.expected_range_sha12.empty()) {
            const std::string norm_exp_range = to_lower_ascii(ed.expected_range_sha12);
            const std::string actual_range   = compute_range_sha12(original, sa.line, ea.line);
            if (norm_exp_range != actual_range) {
                HashlineApplyResult err;
                err.ok               = false;
                err.mismatched_line  = sa.line;
                err.expected_hash    = norm_exp_range;
                err.actual_hash      = actual_range;
                err.mismatch_context = format_hashline_slice(original, sa.line, ea.line, 0);
                std::ostringstream oss;
                oss << "hashline_range_sha12_mismatch: lines " << sa.line << ".." << ea.line
                    << " expected \"" << norm_exp_range << "\", actual \"" << actual_range
                    << "\" (mid-range content modified externally)";
                if (!err.mismatch_context.empty()) {
                    oss << "\nCurrent context:\n" << err.mismatch_context;
                }
                err.error = oss.str();
                return err;
            }
        }

        ValidatedOp v;
        v.kind       = ed.kind;
        v.start_line = sa.line;
        v.end_line   = (ed.kind == HashlineOpKind::InsertAfter) ? sa.line : ea.line;
        v.new_text   = ed.new_text;
        v.orig_order = idx;
        ops.push_back(std::move(v));
    }

    // Phase 2: Sort ascending to detect any overlapping ranges cleanly.
    std::sort(ops.begin(), ops.end(), [](const ValidatedOp& a, const ValidatedOp& b) {
        if (a.start_line != b.start_line) return a.start_line < b.start_line;
        if (a.end_line != b.end_line)     return a.end_line < b.end_line;
        return a.orig_order < b.orig_order;
    });

    for (size_t i = 1; i < ops.size(); ++i) {
        const auto& prev = ops[i - 1];
        const auto& cur  = ops[i];
        bool overlaps = false;
        if (prev.kind == HashlineOpKind::InsertAfter && cur.kind == HashlineOpKind::InsertAfter) {
            overlaps = (prev.start_line == cur.start_line);
        } else if (prev.kind == HashlineOpKind::InsertAfter) {
            overlaps = (cur.start_line <= prev.start_line);
        } else if (cur.kind == HashlineOpKind::InsertAfter) {
            overlaps = (cur.start_line <= prev.end_line);
        } else {
            overlaps = (cur.start_line <= prev.end_line);
        }
        if (overlaps) {
            res.error = "hashline_overlap: edits overlap around lines " +
                        std::to_string(prev.start_line) + "-" + std::to_string(prev.end_line) +
                        " and " + std::to_string(cur.start_line) + "-" + std::to_string(cur.end_line);
            return res;
        }
    }

    // Phase 3: Apply bottom-up (descending line order) so upper line numbers never shift!
    std::vector<std::string> lines = std::move(sp.lines);
    for (size_t i = ops.size(); i > 0; --i) {
        const auto& op = ops[i - 1];
        const size_t s0 = static_cast<size_t>(op.start_line - 1);
        const size_t e0 = static_cast<size_t>(op.end_line - 1);

        if (op.kind == HashlineOpKind::DeleteRange) {
            lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(s0),
                        lines.begin() + static_cast<std::ptrdiff_t>(e0 + 1));
        } else if (op.kind == HashlineOpKind::InsertAfter) {
            auto ins = split_replacement_lines(op.new_text);
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(s0 + 1),
                         std::make_move_iterator(ins.begin()),
                         std::make_move_iterator(ins.end()));
        } else {
            // ReplaceRange
            auto repl = split_replacement_lines(op.new_text);
            lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(s0),
                        lines.begin() + static_cast<std::ptrdiff_t>(e0 + 1));
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(s0),
                         std::make_move_iterator(repl.begin()),
                         std::make_move_iterator(repl.end()));
        }
    }

    std::string rebuilt;
    rebuilt.reserve(original.size() + 64);
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) rebuilt.push_back('\n');
        rebuilt += lines[i];
    }
    if (!lines.empty() && sp.trailing_newline) {
        rebuilt.push_back('\n');
    }

    res.ok          = true;
    res.content     = std::move(rebuilt);
    res.ops_applied = ops.size();
    return res;
}

LogCompressionResult compress_log_for_ingestion(const std::string& raw,
                                                const std::string& artifact_id,
                                                const std::string& artifact_rel_path,
                                                size_t line_threshold) {
    LogCompressionResult res;
    auto sp = split_lines_preserving_nl(raw);
    res.raw_lines = sp.lines.size();

    if (sp.lines.size() <= line_threshold) {
        res.compressed = false;
        res.text       = raw;
        res.kept_lines = sp.lines.size();
        return res;
    }

    const size_t n = sp.lines.size();
    std::set<size_t> keep_indices;

    // 1. Keep first 5 header lines for build/test invocation context.
    for (size_t i = 0; i < std::min<size_t>(5, n); ++i) {
        keep_indices.insert(i);
    }

    // 2. Keep PASS/FAIL summary lines and error hunks (with +/-1 line context).
    constexpr size_t kMaxErrorHunks   = 12;
    constexpr size_t kMaxSummaryLines = 16;
    size_t last_err_end = 0;
    for (size_t i = 0; i < n; ++i) {
        const std::string& ln = sp.lines[i];
        if (is_summary_line(ln) && res.summary_lines < kMaxSummaryLines) {
            keep_indices.insert(i);
            ++res.summary_lines;
        }
        if (is_error_line(ln) && res.error_hunks < kMaxErrorHunks) {
            if (i >= last_err_end) {
                ++res.error_hunks;
            }
            if (i > 0) keep_indices.insert(i - 1);
            keep_indices.insert(i);
            if (i + 1 < n) keep_indices.insert(i + 1);
            last_err_end = i + 2;
        }
    }

    // 3. Keep last 15 tail lines.
    const size_t tail_start = (n > 15) ? (n - 15) : 0;
    for (size_t i = tail_start; i < n; ++i) {
        keep_indices.insert(i);
    }

    std::ostringstream oss;
    oss << "[log-compressed | " << n << " lines -> " << keep_indices.size()
        << " kept | summary=" << res.summary_lines
        << " error_hunks=" << res.error_hunks
        << " | [artifact:" << artifact_id << "]]\n";

    size_t prev_idx = 0;
    bool first = true;
    for (size_t idx : keep_indices) {
        if (!first && idx > prev_idx + 1) {
            oss << "... (" << (idx - prev_idx - 1) << " lines omitted) ...\n";
        }
        oss << "L" << (idx + 1) << ": " << strip_cr(sp.lines[idx]) << '\n';
        prev_idx = idx;
        first = false;
    }

    oss << "[artifact:" << artifact_id << " -> " << artifact_rel_path
        << " | use read_artifact(\"" << artifact_id << "\", start_line, end_line)]\n";

    res.compressed = true;
    res.kept_lines = keep_indices.size();
    res.text       = oss.str();
    return res;
}

} // namespace wh
