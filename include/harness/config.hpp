#pragma once
// Minimal, zero-dependency TOML subset parser for warp-harness.toml.

#include "types.hpp"
#include <string>

namespace wh {

std::string trim_ws(const std::string& s);
std::string strip_toml_comment(const std::string& line);
std::string unquote_toml(const std::string& v);
HarnessConfig parse_harness_toml(const std::string& text);
HarnessConfig load_harness_config_file(const std::string& path, bool from_repo = true);
std::string serialize_layout_toml(const std::string& theme, const LayoutConfig& l);

} // namespace wh
