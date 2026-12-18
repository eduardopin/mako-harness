#pragma once
// Context Mode: Smart Output Compressor (LeanREA evidence-first) &
// Ultra-Compact Semantic Repo Map (Repomix + Serena inspired).
// Pure C++20, zero external dependencies.

#include "types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wh {

struct CompressedOutput {
    std::string text;
    size_t      raw_bytes     = 0;
    size_t      out_bytes     = 0;
    uint32_t    raw_lines     = 0;
    uint32_t    kept_lines    = 0;
    uint32_t    omitted_lines = 0;
    float       savings_pct   = 0.0f;
};

struct RepoMapSymbol {
    std::string file;
    int         line = 0;
    std::string kind;
    std::string signature;
};

struct RepoMapResult {
    std::string text;
    uint32_t    files_scanned     = 0;
    uint32_t    symbols_extracted = 0;
    uint32_t    est_tokens        = 0;
};

CompressedOutput compress_tool_output(
    const std::string& raw,
    size_t max_chars = 3600,
    uint32_t head_lines = 25,
    uint32_t tail_lines = 35);

std::vector<RepoMapSymbol> extract_file_symbols(const std::string& rel_path,
                                                const std::string& content);

RepoMapResult build_compact_repo_map(
    const std::string& workspace_dir,
    size_t max_files = 80,
    size_t max_chars = 6000);

} // namespace wh
