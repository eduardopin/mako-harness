#pragma once
#include "harness/tools.hpp"

namespace wh::tools_detail {

std::string one_line_summary(const std::string& text, size_t max_chars = 120);
bool is_lsp_read_only_tool(const std::string& name);
bool store_command_artifact(const std::string& workspace_dir, const std::string& sha12,
                            const std::string& output);

} // namespace wh::tools_detail
