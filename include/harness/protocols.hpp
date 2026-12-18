#pragma once
// Open Protocols Engine for cg-har v3.0:
//   1. Self-Describing JSON Schema (draft 2020-12) & Zero-Leak Config Redaction
//   2. Internal Self-Configuring MCP Server (JSON-RPC 2.0, MCP 2025-03-26 / 2025-11-25)
//   3. ACP (Agent Client Protocol) Adapter for Zed / JetBrains / Neovim / VS Code
//   4. A2A (Agent2Agent) Agent Card (/.well-known/agent-card.json)
//   5. OpenAI Responses API (/v1/responses & /v1/responses/compact)
//      + Anthropic / OpenRouter Prompt Caching (cache_control: ephemeral)
//
// Pure C++20, zero external dependencies, zero TTY/UI dependencies.

#include "config.hpp"
#include "json.hpp"
#include "profiles.hpp"
#include "spaces.hpp"
#include "types.hpp"

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <iosfwd>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace wh {

inline constexpr const char* kCgHarVersion               = "3.0.0";
inline constexpr const char* kMcpProtocolVersion20250326 = "2025-03-26";
inline constexpr const char* kMcpProtocolVersion20251125 = "2025-11-25";
inline constexpr const char* kJsonSchemaDraft202012      = "https://json-schema.org/draft/2020-12/schema";
inline constexpr const char* kRedactedSecretSentinel     = "***set***";

// ============================================================================
// 1. Self-Describing JSON Schema & Secret-Redacted Config View
// ============================================================================

Json build_cghar_config_schema();

Json redact_config_for_agent(const HarnessConfig& cfg,
                             const std::vector<AccountProfile>& profiles);

// ============================================================================
// 2. Internal Self-Configuring MCP Server (JSON-RPC 2.0, MCP 2025-03-26 / 2025-11-25)
// ============================================================================

struct McpServerCallbacks {
    std::function<Json()>                                      get_redacted_config;
    std::function<Json()>                                      list_providers;
    std::function<Json(const Json& args)>                      add_or_update_provider;
    std::function<Json(const Json& args)>                      probe_provider_models;
    std::function<Json(const Json& args)>                      set_active_model;
    std::function<Json(const Json& args)>                      open_pane;
    std::function<Json(const Json& args)>                      compact_context;
    std::function<Json(const std::string& tool, const Json& args)> dispatch_memory_tool;
};

class CgHarMcpServer {
public:
    explicit CgHarMcpServer(McpServerCallbacks callbacks = {})
        : callbacks_(std::move(callbacks)) {}

    void set_callbacks(McpServerCallbacks callbacks) {
        callbacks_ = std::move(callbacks);
    }

    static bool is_trusted_provider_endpoint(const std::string& url);
    static Json build_capabilities_resource();

    // Stateless single-request JSON-RPC 2.0 handler.
    // Returns "" for notifications (requests without an "id" member).
    std::string handle_jsonrpc_line(const std::string& json_line);

    // Stdio JSON-RPC loop supporting BOTH newline-delimited JSON-RPC AND Content-Length framing.
    int run_stdio_loop(std::istream& in, std::ostream& out);

private:
    McpServerCallbacks callbacks_;
    bool               initialized_ = false;

    static Json make_err(int code, const std::string& msg);
    static Json make_tool_result(Json payload, bool is_error = false);
    static Json make_tool_def(const std::string& name,
                              const std::string& desc,
                              Json properties,
                              std::initializer_list<const char*> required = {});

    Json handle_initialize(const Json& params);
    Json handle_resources_list() const;
    Json handle_resources_read(const Json& params, Json& err_out) const;
    Json handle_tools_list() const;
    Json handle_provider_add_tool(const Json& args) const;
    Json handle_tools_call(const Json& params, Json& err_out) const;
    Json handle_prompts_list() const;
    Json handle_prompts_get(const Json& params, Json& err_out) const;
};

// ============================================================================
// 3. ACP — Agent Client Protocol Adapter (Zed / JetBrains JSON-RPC 2.0)
// ============================================================================

struct AcpCallbacks {
    std::function<std::string(const std::string& cwd, const std::string& model)> create_session;
    std::function<std::string(const std::string& session_id,
                              const std::string& prompt,
                              std::function<void(const std::string& delta)> on_delta)> run_prompt;
    std::function<bool(const std::string& session_id)> cancel_session;
    std::function<void(const std::string& jsonrpc_notification)> emit_notification;
};

struct AcpSessionInfo {
    std::string session_id;
    std::string cwd;
    std::string model;
    std::string status = "idle"; // idle | running | cancelled
    int64_t     created_ms = 0;
};

class CgHarAcpAdapter {
public:
    explicit CgHarAcpAdapter(AcpCallbacks callbacks = {})
        : callbacks_(std::move(callbacks)) {}

    void set_callbacks(AcpCallbacks callbacks);

    std::string handle_jsonrpc_line(const std::string& json_line,
                                    std::vector<std::string>* notifications_out = nullptr);

    int run_stdio_loop(std::istream& in, std::ostream& out);

private:
    mutable std::mutex                    mu_;
    AcpCallbacks                          callbacks_;
    std::map<std::string, AcpSessionInfo> sessions_;
    std::vector<std::string>              session_order_;
    uint64_t                              next_session_seq_ = 1;

    static Json make_err(int code, const std::string& msg);
    static std::string extract_prompt_text(const Json& params);
    static std::string build_session_update_notification(const std::string& session_id,
                                                         const std::string& delta);

    Json handle_initialize(const Json& params) const;
    Json handle_session_new(const Json& params);
    Json handle_session_list() const;
    Json handle_session_cancel(const Json& params);
    Json handle_session_prompt(const Json& params,
                               std::vector<std::string>* notifications_out,
                               Json& err_out);
};

// ============================================================================
// 4. A2A Agent Card (/.well-known/agent-card.json)
// ============================================================================

Json build_a2a_agent_card(const std::string& host_name,
                          const std::string& endpoint_url,
                          const std::vector<std::string>& available_models);

// ============================================================================
// 5. OpenAI Responses API (/v1/responses & /v1/responses/compact)
//    + Anthropic / OpenRouter Prompt Caching (cache_control: ephemeral)
// ============================================================================

std::string openai_responses_url(const std::string& endpoint);
std::string openai_compact_url(const std::string& endpoint);

Json build_openai_responses_request(const std::vector<Message>& messages,
                                    const HarnessConfig& cfg,
                                    bool enable_auto_compact = true,
                                    uint32_t compact_threshold = 0);

Json build_openai_compact_request(const std::vector<Message>& messages,
                                  const std::string& model);

bool parse_openai_compact_response(const std::string& response_json,
                                   std::string& opaque_item_out,
                                   std::string& summary_out);

Json build_anthropic_cached_chat_request(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg);

} // namespace wh
