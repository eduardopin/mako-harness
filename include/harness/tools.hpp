#pragma once
// Unified diff + hunk-selective applier, built-in tools with deterministic sorted schemas,
// and lazy-loaded JSON-RPC 2.0 MCP stdio client.
// Pure C++20, zero external dependencies, zero TTY/UI dependencies.

#include "hashline.hpp"
#include "hooks.hpp"
#include "policy_rules.hpp"
#include <chrono>
#include "json.hpp"
#include "lsp_client.hpp"
#include "mcp_runtime.hpp"
#include "skills_agents.hpp"
#include "types.hpp"

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace wh {

// Create a new private file under a pinned, no-follow directory. Refuse existing files.
bool create_private_file(const std::filesystem::path& path, const std::string& content,
                         std::string* err_out = nullptr);

FileDiff compute_file_diff(const std::string& path,
                           const std::string& before,
                           const std::string& after,
                           int context_lines = 3);

std::string apply_accepted_hunks(const FileDiff& diff);

// ============================================================================
// ToolRegistry — Built-in workspace tools + Lazy MCP integration
// ============================================================================

struct EditFileResult {
    bool        ok = false;
    FileDiff    diff;
    std::string error;
    bool        applied = false;
};

class ToolRegistry {
    std::string  workspace_dir_   = ".";
    SecurityMode security_mode_   = SecurityMode::Standard;
    bool         sandbox_enabled_ = true;
    PolicyRulesEngine policy_rules_;
    std::map<std::string, std::shared_ptr<McpStdioClient>> mcp_clients_;
    std::shared_ptr<McpRuntimeManager>                     mcp_manager_;
    mutable std::mutex                                     promoted_mcp_mu_;
    mutable std::set<std::string>                          promoted_mcp_tools_;
    std::shared_ptr<LspManager>                            lsp_manager_;
    mutable std::mutex                                     promoted_lsp_mu_;
    mutable std::set<std::string>                          promoted_lsp_tools_;
    mutable std::mutex                                     skills_mu_;
    std::vector<SkillMeta>                                 discovered_skills_;

    static Json make_tool_schema(const std::string& name,
                                 const std::string& description,
                                 const Json& properties,
                                 const std::vector<std::string>& required);
    static Json prop_str(const std::string& desc);
    static Json prop_int(const std::string& desc);

public:
    explicit ToolRegistry(std::string workspace_dir = ".",
                          SecurityMode security_mode = SecurityMode::Standard,
                          bool sandbox_enabled = true)
        : workspace_dir_(workspace_dir.empty() ? "." : std::move(workspace_dir)),
          security_mode_(security_mode),
          sandbox_enabled_(sandbox_enabled) {}

    explicit ToolRegistry(const HarnessConfig& cfg)
        : workspace_dir_(cfg.workspace_dir.empty() ? "." : cfg.workspace_dir),
          security_mode_(cfg.security_mode),
          sandbox_enabled_(cfg.sandbox_enabled), policy_rules_(cfg) {}

    const std::string& workspace_dir() const { return workspace_dir_; }
    bool has_path_ask() const { return policy_rules_.has_path_ask(); }
    void set_workspace_dir(std::string dir) {
        workspace_dir_ = dir.empty() ? "." : std::move(dir);
        policy_rules_.set_workspace_dir(workspace_dir_);
        if (lsp_manager_) lsp_manager_->set_workspace_dir(workspace_dir_);
    }

    SecurityMode security_mode() const { return security_mode_; }
    void set_security_mode(SecurityMode mode) { security_mode_ = mode; }

    bool sandbox_enabled() const { return sandbox_enabled_; }
    void set_sandbox_enabled(bool enabled) { sandbox_enabled_ = enabled; }

    void register_mcp_client(const std::string& server_name, std::shared_ptr<McpStdioClient> client) {
        if (client) mcp_clients_[server_name] = std::move(client);
    }

    void attach_mcp_manager(std::shared_ptr<McpRuntimeManager> mgr) {
        mcp_manager_ = std::move(mgr);
        std::lock_guard<std::mutex> lk(promoted_mcp_mu_);
        promoted_mcp_tools_.clear();
    }
    McpRuntimeManager* mcp_manager() const { return mcp_manager_.get(); }

    void attach_lsp_manager(std::shared_ptr<LspManager> mgr) {
        lsp_manager_ = std::move(mgr);
        std::lock_guard<std::mutex> lk(promoted_lsp_mu_);
        promoted_lsp_tools_.clear();
    }
    LspManager* lsp_manager() const { return lsp_manager_.get(); }

    void promote_lsp_tool(const std::string& tool_name) const;
    bool is_lsp_tool_promoted(const std::string& tool_name) const;
    void clear_promoted_lsp_tools() const;

    void promote_mcp_tool(const std::string& qualified_name) const;
    void promote_mcp_server_tools(const std::string& server_name) const;
    bool is_mcp_tool_promoted(const std::string& qualified_name) const;
    void clear_promoted_mcp_tools() const;

    void set_discovered_skills(std::vector<SkillMeta> skills) {
        std::lock_guard<std::mutex> lk(skills_mu_);
        discovered_skills_ = std::move(skills);
    }

    size_t mcp_server_count() const {
        return mcp_clients_.size() + (mcp_manager_ ? mcp_manager_->servers().size() : 0);
    }

    std::vector<std::pair<std::string, std::string>> get_tool_schemas(bool include_extended = false) const;
    std::vector<std::pair<std::string, std::string>> get_compact_tool_index(bool include_extended = true) const;
    std::vector<std::pair<std::string, std::string>> get_mcp_compact_index() const;
    std::string deferred_tool_index() const;

    ToolResult read_file(const std::string& path, int start_line = 1, int end_line = -1) const;
    ToolResult read_file_hashline(const std::string& path, int start_line = 1, int end_line = -1) const;

    EditFileResult edit_file(const std::string& path,
                             const std::string& target,
                             const std::string& replacement,
                             bool preview_only = false) const;

    EditFileResult write_file(const std::string& path,
                              const std::string& content,
                              bool preview_only = false) const;

    EditFileResult edit_file_hashline(const std::string& path,
                                      const std::vector<HashlineEditOp>& edits,
                                      bool preview_only = false,
                                      const std::string& expected_sha12 = "") const;

    // Atomically apply a FileDiff to disk (re-verifying before_sha256 against current disk state).
    // If all hunks are Pending or Accepted (or hunks is empty), writes diff.after_content;
    // if a subset of hunks is Accepted, writes apply_accepted_hunks(diff);
    // if all decided hunks are Rejected and none Accepted, fails cleanly without modifying disk.
    bool apply_diff(const FileDiff& diff, std::string* err_out = nullptr) const;

    ToolResult tool_search(const std::string& query) const;
    ToolResult load_skill(const std::string& name_or_query) const;
    ToolResult list_files(const std::string& dir = ".", int max_entries = 200) const;
    ToolResult grep_search(const std::string& pattern, const std::string& dir = ".") const;
    ToolResult run_command(const std::string& cmd, int timeout_ms = 30000) const;

    using ApprovalFn = std::function<ApprovalDecision(const ApprovalRequest&)>;

    ToolResult execute(const ToolCall& call,
                       const SafetyPolicy* policy = nullptr,
                       const HookRunner* hooks = nullptr,
                       bool preview_edits = false,
                       FileDiff* out_diff = nullptr,
                       const ApprovalFn* approval_fn = nullptr,
                       std::set<std::string>* session_approved_tools = nullptr,
                       AgentExecutionMode exec_mode = AgentExecutionMode::Auto,
                       std::chrono::steady_clock::time_point deadline =
                           std::chrono::steady_clock::time_point::max()) const;
};

} // namespace wh
