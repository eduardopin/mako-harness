#pragma once
// Oh My Pi (omp) Hashline Edit Protocol + Evidence-First Log Ingestion Compressor.
// Pure C++20, zero external dependencies, zero POSIX TTY / UI dependencies.
//
// Format:
//   Each line is annotated with a canonical 2-hex-char content hash:
//     12#a4|int x = 1;
//   Edits reference anchors by "LINE#HH" (replace_range, insert_after, delete_range),
//   eliminating verbatim old-code repetition (40-61% output token savings) and
//   atomically rejecting stale/drifted lines with surgical updated LINE#HH| context.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace wh {

struct HashlineAnchor {
    int         line = 0; // 1-based line number
    std::string hash;     // 2 lowercase hex chars

    bool valid() const { return line >= 1 && hash.size() == 2; }
};

enum class HashlineOpKind : uint8_t {
    ReplaceRange = 0, // replace [start_ref .. end_ref] inclusive with new_text
    InsertAfter  = 1, // insert new_text immediately after start_ref
    DeleteRange  = 2  // delete [start_ref .. end_ref] inclusive
};

struct HashlineEditOp {
    HashlineOpKind kind = HashlineOpKind::ReplaceRange;
    std::string    start_ref;            // "LINE#HH" (anchor for InsertAfter)
    std::string    end_ref;              // "LINE#HH" (defaults to start_ref when empty for ReplaceRange/DeleteRange)
    std::string    new_text;             // replacement or inserted text
    std::string    expected_range_sha12; // optional 12-hex SHA-256 of [start..end] lines (catches mid-range drift)

    HashlineEditOp() = default;
    HashlineEditOp(HashlineOpKind k,
                   std::string start,
                   std::string end = "",
                   std::string text = "",
                   std::string range_sha12 = "")
        : kind(k),
          start_ref(std::move(start)),
          end_ref(std::move(end)),
          new_text(std::move(text)),
          expected_range_sha12(std::move(range_sha12)) {}
};

struct HashlineApplyResult {
    bool        ok              = false;
    std::string content;          // resulting full content when ok == true
    std::string error;            // surgical error diagnostic when ok == false
    std::string mismatch_context; // current LINE#HH| context window around mismatched line
    int         mismatched_line = 0;
    std::string expected_hash;
    std::string actual_hash;
    size_t      ops_applied     = 0;
};

struct LogCompressionResult {
    bool        compressed    = false;
    std::string text;
    size_t      raw_lines     = 0;
    size_t      kept_lines    = 0;
    size_t      error_hunks   = 0;
    size_t      summary_lines = 0;
};

// Compute canonical 2-hex-char content hash over a trimmed line (ignores '\r' and outer indentation/spaces
// so indentation mistakes do not break anchors while any content drift is caught immediately).
std::string compute_line_hash(std::string_view line);

// Compute 12-hex-char SHA-256 digest of full file content (or an exact 1-based inclusive line range)
// for end-to-end drift verification (catches edits strictly inside multi-line ranges).
std::string compute_content_sha12(std::string_view content);
std::string compute_range_sha12(const std::string& content, int start_line, int end_line);

// Parse "12#a4" (or "12#a4|...") into a validated 1-based HashlineAnchor.
bool parse_hashline_anchor(const std::string& ref, HashlineAnchor& out, std::string* err_out = nullptr);

// Format lines [start_line .. end_line] (1-based inclusive) as "LINE#HH|content\n".
// When end_line <= 0 and max_lines > 0, caps the slice at max_lines and notes total line count if truncated.
std::string format_hashline_slice(const std::string& content,
                                  int start_line = 1,
                                  int end_line = -1,
                                  int max_lines = 300);

// Atomically validate ALL anchors (and optional expected_file_sha12 / per-op expected_range_sha12)
// and apply multi-hunk Hashline edits bottom-up.
// Zero mutation occurs if any anchor or digest mismatches, is out of range, or overlaps another edit.
HashlineApplyResult apply_hashline_edits(const std::string& original,
                                         const std::vector<HashlineEditOp>& edits,
                                         const std::string& expected_file_sha12 = "");

// Evidence-first build/test log compressor for ingestion (>80 lines):
// Keeps PASS/FAIL summary lines + error hunks (with context) + tail + [artifact:<sha12>] reference.
LogCompressionResult compress_log_for_ingestion(const std::string& raw,
                                                const std::string& artifact_id,
                                                const std::string& artifact_rel_path,
                                                size_t line_threshold = 80);

} // namespace wh
