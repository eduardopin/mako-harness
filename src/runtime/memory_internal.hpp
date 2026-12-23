#pragma once
#include "harness/memory.hpp"

namespace wh::memory_detail {

std::string trim(const std::string& s);
std::string to_lower_ascii(const std::string& s);
std::string sanitize_single_line(const std::string& s);
std::string truncate_utf8(const std::string& s, size_t max_bytes);
Json entry_to_json(const MemoryEntry& e);

} // namespace wh::memory_detail
