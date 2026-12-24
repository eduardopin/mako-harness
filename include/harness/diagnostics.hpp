#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace wh {

struct DiagnosticEntry {
    std::string file;
    uint32_t line = 0; // zero if the runner only identified the suite/file
    std::string message;
    uint32_t column = 0;
};

// max_bytes includes the block delimiters and newlines. Only complete entries are emitted.
std::vector<DiagnosticEntry> extract_error_diagnostics(std::string_view output,
                                                       size_t max_items = 10,
                                                       size_t max_bytes = 2048);
std::string format_error_diagnostics_block(const std::vector<DiagnosticEntry>& diags);

} // namespace wh
