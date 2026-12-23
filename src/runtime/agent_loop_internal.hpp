#pragma once
#include "harness/agent_loop.hpp"

namespace wh::agent_detail {

std::string canonicalize_tool_name(const std::string& raw);
void extract_xml_tool_calls(std::string& content,
                            std::vector<ToolCall>& out_calls,
                            uint32_t turn_index,
                            int round);
bool prompt_requires_tool_action(const std::string& prompt, AgentExecutionMode mode);
bool assistant_claimed_action_without_tools(const std::string& content);
std::string summarize_tool_target(const ToolCall& tc);
bool is_parallel_read_only_tool(const std::string& name);
void record_supervisor_result(supervisor::SupervisorTurnEvent& event, const ToolCall& tc,
                              const ToolResult& tr, const FileDiff& diff, bool preview_edits);

inline thread_local int g_mako_subagent_depth = 0;
std::string truncate_bounded(const std::string& s, size_t max_bytes);
bool is_live_local_warpgrid(const HarnessConfig& cfg, const std::shared_ptr<LlmProvider>& prov);

} // namespace wh::agent_detail
