#pragma once
// MAKO Harness v4 — Sprint P1 Track A: Live MCP Stdio Client & Runtime Manager
//
// Pure C++20, zero external dependencies, zero TTY/UI dependencies.
// Provides:
//   - McpServerSpec & McpToolInfo
//   - McpStdioClient: POSIX fork/execvp JSON-RPC 2.0 stdio transport (NDJSON +
//     defensive Content-Length LSP framing), scrubbed environment (never forwards
//     LD_PRELOAD/LD_LIBRARY_PATH), poll() timeout enforcement, and zombie-free reap.
//   - McpRuntimeManager: discovers servers from .mcp.json, .mako/mcp.json,
//     ~/.claude/settings.json, ~/.codex/config.toml (separating repo-local
//     untrusted configs from user-home trusted configs), lazy connect + tools/list
//     caching, and qualified mcp__<server>__<tool> invocation.

#include "json.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace wh {

struct McpServerSpec {
    std::string                        name;
    std::string                        command;
    std::vector<std::string>           args;
    std::map<std::string, std::string> env;
    std::string                        url;     // Optional Streamable-HTTP/HTTPS MCP endpoint
    std::map<std::string, std::string> headers; // Optional HTTP headers for URL transport
    std::string                        source;
    bool                               trusted = true;
};

struct McpToolInfo {
    std::string server;
    std::string name;
    std::string qualified_name;
    std::string description;
    Json        input_schema;
};

// Legacy summary structure kept for backward compatibility with existing tests/callers.
struct McpToolSummary {
    std::string name;
    std::string one_line_summary;
    std::string full_schema_json; // empty until lazily loaded
    bool        schema_loaded = false;
};

class McpStdioClient {
    mutable std::mutex rpc_mu_;
    std::atomic<pid_t> child_pid_{-1};
    std::atomic<bool>  stop_requested_{false};
    int                to_child_    = -1;
    int                from_child_  = -1;
    int                next_id_     = 1;
    std::string        read_buf_;
    std::string        server_name_;
    bool               initialized_ = false;

    struct CachedTool {
        std::string name;
        std::string description;
        std::string one_line_summary;
        Json        input_schema;
        std::string full_schema_json;
        bool        schema_loaded = false;
    };
    std::map<std::string, CachedTool> tools_;

    bool start_unlocked(const std::string& command,
                        const std::vector<std::string>& args,
                        const std::map<std::string, std::string>& env,
                        const std::string& server_name,
                        std::string* err_out);
    void stop_unlocked();
    bool extract_next_frame_unlocked(std::string& frame_out);
    bool write_and_read_rpc_unlocked(const std::string& payload,
                                     int expected_id,
                                     int64_t deadline_ms,
                                     Json* out_resp,
                                     std::string& err_out);
    bool rpc_call_unlocked(const std::string& method,
                           const Json& params,
                           Json& out_result,
                           std::string& err_out,
                           int timeout_ms);
    bool fetch_tools_unlocked(int timeout_ms, std::string& err_out);

public:
    McpStdioClient() = default;
    ~McpStdioClient() { stop(); }
    McpStdioClient(const McpStdioClient&) = delete;
    McpStdioClient& operator=(const McpStdioClient&) = delete;

    bool is_running() const;
    bool is_initialized() const;
    pid_t child_pid() const;
    std::string server_name() const;
    void set_server_name(std::string name);

    // P1 spec-based startup with scrubbed environment + declared spec.env.
    bool start(const McpServerSpec& spec, std::string* err = nullptr);
    bool start(const std::string& command,
               const std::vector<std::string>& args,
               const std::map<std::string, std::string>& env,
               std::string* err = nullptr);

    // Legacy startup overloads (kept for backward compatibility).
    bool start(const std::string& command, const std::vector<std::string>& args, std::string& err_out);
    bool start_shell(const std::string& shell_command, std::string& err_out);

    // Closes stdin, waits briefly (WNOHANG), sends SIGTERM then SIGKILL, and reaps child (zero zombies).
    void stop();

    // JSON-RPC 2.0 initialize handshake + notifications/initialized.
    bool initialize(int timeout_ms = 5000, std::string* err = nullptr);
    bool initialize(std::string& err_out, int timeout_ms = 5000);

    // Sends tools/list and parses result.tools[].
    bool list_tools(std::vector<McpToolInfo>& out, int timeout_ms = 5000, std::string* err = nullptr);
    bool list_tools(std::vector<McpToolSummary>& out_summaries, std::string& err_out, int timeout_ms = 5000);

    std::vector<std::pair<std::string, std::string>> compact_tool_summaries() const;
    bool is_schema_loaded(const std::string& name) const;
    bool get_tool_schema(const std::string& name, std::string& schema_json_out);
    bool has_tool(const std::string& name) const;

    // Sends tools/call, matches exact JSON-RPC id, extracts result.content[] text blocks & result.isError.
    bool call_tool(const std::string& tool_name,
                   const Json& arguments,
                   std::string& output_out,
                   bool& is_error_out,
                   int timeout_ms = 30000,
                   std::string* err = nullptr);
    bool call_tool(const std::string& name,
                   const Json& arguments,
                   std::string& result_out,
                   bool& is_error_out,
                   std::string& err_out,
                   int timeout_ms = 30000);
};

class McpHttpClient;

class McpRuntimeManager {
    mutable std::mutex                                      mu_;
    std::map<std::string, McpServerSpec>                    servers_;
    std::map<std::string, std::shared_ptr<McpStdioClient>>  clients_;
    std::map<std::string, std::shared_ptr<McpHttpClient>>   http_clients_;
    std::map<std::string, std::vector<McpToolInfo>>         cached_tools_;

    size_t import_json_config_file(const std::string& file_path,
                                   bool trusted,
                                   bool reject_symlinks);
    size_t import_codex_toml_file(const std::string& file_path,
                                  bool trusted,
                                  bool reject_symlinks);
    bool register_server_if_absent(const McpServerSpec& spec);

public:
    McpRuntimeManager() = default;
    ~McpRuntimeManager() { stop_all(); }
    McpRuntimeManager(const McpRuntimeManager&) = delete;
    McpRuntimeManager& operator=(const McpRuntimeManager&) = delete;

    static std::string make_qualified_name(const std::string& server, const std::string& tool);
    static bool parse_qualified_name(const std::string& qualified_name,
                                     std::string& server_out,
                                     std::string& tool_out);

    // Discovers MCP servers from:
    //   - <home>/.claude.json          (trusted = true)
    //   - <home>/.claude/settings.json (trusted = true)
    //   - <home>/.codex/config.toml    (trusted = true)
    //   - <ws>/.mako/mcp.json          (trusted = false)
    //   - <ws>/.mcp.json               (trusted = false)
    // Deduplicates by server name (user-home configs take precedence over repo-local).
    // Returns number of newly registered servers.
    size_t discover_servers(const std::string& workspace_dir, const std::string& home_dir = "");

    // Manual registration (defaults to spec.trusted = true).
    bool register_server(const McpServerSpec& spec);

    bool set_server_trusted(const std::string& name, bool trusted = true);
    bool is_server_trusted(const std::string& name) const;
    bool has_server(const std::string& name) const;
    bool is_connected(const std::string& name) const;
    pid_t server_pid(const std::string& name) const;

    // Lazily starts & initializes the server, fetches tools/list, caches McpToolInfo.
    // Refuses to spawn untrusted repo-local servers until explicitly trusted via set_server_trusted().
    bool connect_server(const std::string& name, int timeout_ms = 5000, std::string* err = nullptr);

    void disconnect_server(const std::string& name);
    void stop_all();

    std::vector<McpToolInfo> all_discovered_tools() const;
    std::vector<McpServerSpec> servers() const;
    bool find_tool(const std::string& qualified_name, McpToolInfo& out) const;
    std::vector<McpToolInfo> search_tools(const std::string& query) const;

    // Resolves mcp__<server>__<tool>, lazily connects server if needed, and invokes tools/call.
    bool invoke(const std::string& qualified_name,
                const Json& args,
                std::string& out,
                bool& is_err,
                int timeout_ms = 30000,
                std::string* err = nullptr);
};

} // namespace wh
