#pragma once
#include "harness/cli_providers.hpp"

namespace wh::cloud_detail {

struct NormalizedToolDef {
    std::string name;
    std::string description;
    Json        parameters;
};

bool ends_with_str(const std::string& s, const std::string& suffix);
std::string to_lower_str(std::string s);
bool is_valid_streamed_tool_call(const ToolCall& tc);
void tag_truncated_tool_call(ToolCall& tc);
Json sanitize_tool_args_object_for_wire(const std::string& raw_args);
std::vector<NormalizedToolDef> normalize_sorted_tools(
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json);

bool execute_native_sse_request(
    const AccountProfile& profile,
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& json_body,
    const std::function<bool(const std::string& event_name, const std::string& data_line)>& on_event,
    std::string& err_out,
    int timeout_ms = 120000);

bool execute_native_json_request(
    const AccountProfile& profile,
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& json_body,
    std::string& body_out,
    std::string& err_out,
    int timeout_ms = 60000);

} // namespace wh::cloud_detail
