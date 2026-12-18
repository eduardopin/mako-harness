#pragma once
// Parallel .gitignore-aware workspace search:
//   - Fast-path: ripgrep (`rg --vimgrep --no-heading --color never`) via fork/execvp (zero shell injection)
//   - Native C++20 multithreaded fallback: root + nested .gitignore parser, binary/size filtering,
//     dynamic work-stealing across up to min(hardware_concurrency, 8) threads, deterministic sorting.
// Pure C++20, zero external dependencies.

#include <cstddef>
#include <string>
#include <vector>

namespace wh {

struct SearchOptions {
    std::string query;
    bool        regex          = false;
    bool        case_sensitive = true;
    std::string glob_filter;
    size_t      max_results    = 200;
    size_t      max_file_bytes = 2 * 1024 * 1024;
    int         threads        = 0;
    bool        prefer_rg      = true;
};

struct SearchMatch {
    std::string rel_path;
    int         line = 0;
    int         col  = 0;
    std::string text;
};

struct SearchReport {
    std::vector<SearchMatch> matches;
    size_t                   files_scanned = 0;
    bool                     used_rg       = false;
    bool                     truncated     = false;
    double                   elapsed_ms    = 0.0;
};

// Returns a validated canonical absolute path to a trusted system binary (e.g. "rg", "git"),
// preferring standard system directories (/usr/bin, /bin, /usr/local/bin) and rejecting
// empty/relative PATH segments, non-existent dirs, world-writable dirs/binaries (S_IWOTH),
// or binaries/dirs owned by neither root nor the current effective UID.
// Returns empty string if no trusted executable is found.
std::string resolve_trusted_system_binary(const char* name);

// Returns true if a trusted executable `rg` binary is discoverable.
bool is_rg_available();

// Maximum bytes kept per match text snippet and across an entire SearchReport.
inline constexpr size_t kMaxSearchSnippetBytes = 500u;
inline constexpr size_t kMaxSearchTotalBytes   = 256u * 1024u;

// Glob wildcard matcher supporting `*` (non-'/'), `?` (non-'/'), `**` (any including '/'),
// and character classes `[a-z]` / `[!a-z]`. Exposed for deterministic unit testing.
bool glob_match_path(const std::string& pattern, const std::string& path);

// Runs parallel .gitignore-aware search across `workspace_dir`.
// Results are always sorted deterministically by (rel_path, line, col).
SearchReport parallel_search(const std::string& workspace_dir, const SearchOptions& opts);

} // namespace wh
