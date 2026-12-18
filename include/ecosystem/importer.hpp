#pragma once
// MAKO Harness v4 — Phase 5A: Zero-Lock-In Cross-Harness Importer & Progressive Loaders
//
// Pure C++20, zero external dependencies, zero TTY/UI dependencies.
// Provides:
//   1. Progressive SKILL.md Indexer (AGY/Codex pattern):
//      - Scans .mako/skills/, .agents/skills/, .claude/skills/, .codex/skills/
//      - Rejects symlinks via lstat + O_NOFOLLOW and enforces strict workspace containment
//      - Parses ONLY YAML frontmatter (name, description) at boot
//      - Strictly caps boot index to <= 2% of ctx_effective_limit tokens
//      - Loads full SKILL.md body lazily ONLY on explicit load_skill_body(name)
//   2. Deferred MCP Tool Search Indexer (Claude Code / AGY pattern):
//      - Imports .mako/mcp.json, .claude/settings.json, .codex/config.toml (safe subset parser)
//      - Maintains names-only deferred index (server_name, tool_name, one_line_desc)
//      - Keeps full JSON Schemas out of Zone 1 until search_deferred_tools(query) is called
//      - Strictly redacts credentials in headers, CLI flags (-H, --header=), env, and URLs
//   3. Safe hooks.json Importer:
//      - Imports .mako/hooks.json and .claude/settings.json hooks
//      - Sets trusted_hash_verified = false by default (requires explicit SHA-256 pinning
//        via wh::TrustedHookStore before execution)
//   4. Layered config export / import with Guaranteed Secret Sanitization:
//      - Exports User -> Project -> Profile layers + merged effective view
//      - Replaces every secret key/value and inline credential with "<REDACTED>"

#include "harness/hooks.hpp"
#include "harness/json.hpp"
#include "harness/tokenizer.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace wh::ecosystem {

inline constexpr const char* kRedactedPlaceholder          = "<REDACTED>";
inline constexpr uint32_t    kSkillBootIndexMaxPercent     = 2;
inline constexpr size_t      kSkillFrontmatterReadCapBytes = 8192;
inline constexpr size_t      kSkillBodyMaxBytes            = 65536;

// ============================================================================
// Workspace Containment & Symlink Rejection Helpers (POSIX lstat)
// ============================================================================

// Verifies that `target_path` is strictly inside `workspace_root`, contains NO
// symlink at any component inside `workspace_root` (verified via lstat), and
// has the expected file type (regular file or directory).
bool is_safe_workspace_path(const std::string& workspace_root,
                            const std::string& target_path,
                            bool expect_directory,
                            std::string* reject_reason = nullptr);

bool is_safe_workspace_regular_file(const std::string& workspace_root,
                                    const std::string& file_path,
                                    std::string* reject_reason = nullptr);

bool is_safe_workspace_dir(const std::string& workspace_root,
                           const std::string& dir_path,
                           std::string* reject_reason = nullptr);

// ============================================================================
// 1. Progressive SKILL.md Indexer (AGY / Codex Pattern)
// ============================================================================

struct SkillFrontmatter {
    std::string name;
    std::string description;
    bool        has_yaml_frontmatter = false;
};

struct SkillIndexEntry {
    std::string name;
    std::string description;
    std::string file_path;
    std::string source_harness; // "mako", "agents", "claude", "codex"
    uint32_t    index_tokens = 0;
    bool        body_loaded  = false;
};

struct SkillBootIndexReport {
    uint32_t                 ctx_effective_limit        = 0;
    uint32_t                 max_index_tokens           = 0;
    uint32_t                 total_index_tokens         = 0;
    size_t                   discovered_files           = 0;
    size_t                   indexed_count              = 0;
    size_t                   truncated_by_budget        = 0;
    size_t                   rejected_symlinks          = 0;
    size_t                   rejected_outside_workspace = 0;
    size_t                   boot_bytes_read            = 0;
    std::vector<std::string> warnings;
};

class ProgressiveSkillIndexer {
public:
    explicit ProgressiveSkillIndexer(std::string workspace_root,
                                     uint32_t ctx_effective_limit = 65536);

    // Strictly <= 2% of ctx_effective_limit (integer floor).
    static uint32_t compute_max_index_tokens(uint32_t ctx_effective_limit) noexcept;

    // Parses ONLY YAML frontmatter (name, description) from a prefix buffer.
    static SkillFrontmatter parse_frontmatter_only(const std::string& raw_prefix,
                                                   const std::string& fallback_name = "");

    // Scans .mako/skills/, .agents/skills/, .claude/skills/, .codex/skills/
    // safely (lstat symlink rejection + workspace containment) and builds the
    // frontmatter-only boot index strictly within <= 2% of ctx_effective_limit.
    SkillBootIndexReport build_boot_index();

    const std::vector<SkillIndexEntry>& entries() const { return entries_; }
    const SkillBootIndexReport& last_report() const { return last_report_; }
    uint32_t ctx_effective_limit() const { return ctx_effective_limit_; }
    uint32_t max_index_tokens() const { return max_index_tokens_; }

    // Renders compact Zone 1 frontmatter-only index (token count <= max_index_tokens).
    std::string render_boot_index() const;

    // Lazily loads the full markdown body (without YAML frontmatter) ONLY when
    // explicitly invoked for an indexed skill. Re-validates lstat + O_NOFOLLOW.
    bool load_skill_body(const std::string& name,
                         std::string& out_body,
                         std::string* err = nullptr);

    bool is_body_loaded(const std::string& name) const;
    size_t lazy_load_count() const { return lazy_load_count_; }

private:
    std::string                  workspace_root_;
    uint32_t                     ctx_effective_limit_ = 65536;
    uint32_t                     max_index_tokens_    = 0;
    wh::FastTokenizer            tokenizer_;
    std::vector<SkillIndexEntry> entries_;
    std::string                  rendered_index_;
    SkillBootIndexReport         last_report_;
    size_t                       lazy_load_count_ = 0;
};

// ============================================================================
// 2. Deferred MCP Tool Search Indexer & Credential Redaction
// ============================================================================

struct McpServerConfig {
    std::string                        server_name;
    std::string                        source_harness; // "mako", "claude", "codex"
    std::string                        transport = "stdio"; // "stdio" | "http"
    std::string                        command;
    std::vector<std::string>           args;
    std::string                        url;
    std::map<std::string, std::string> env;
    std::map<std::string, std::string> headers;
    bool                               enabled = true;
};

struct DeferredMcpTool {
    std::string server_name;
    std::string tool_name;
    std::string one_line_desc;
    std::string source_harness;
    bool        schema_loaded = false;
};

struct McpToolSearchResult {
    DeferredMcpTool tool;
    wh::Json        full_schema;
    double          score = 0.0;
};

// Credential detection & redaction primitives (shared with config export).
bool is_secret_key(std::string_view key);
bool is_secret_header_name(std::string_view header_name);
std::string redact_url_credentials(const std::string& url, size_t* redacted_count = nullptr);
std::string redact_mcp_arg(const std::string& arg, size_t* redacted_count = nullptr);
std::vector<std::string> redact_mcp_args(const std::vector<std::string>& args,
                                         size_t* redacted_count = nullptr);
std::string redact_mcp_command_line(const std::string& cmd, size_t* redacted_count = nullptr);
McpServerConfig redact_mcp_server(const McpServerConfig& cfg, size_t* redacted_count = nullptr);

class DeferredMcpIndexer {
public:
    struct ImportReport {
        size_t                   servers_imported     = 0;
        size_t                   tools_indexed        = 0;
        size_t                   files_scanned        = 0;
        size_t                   rejected_symlinks    = 0;
        size_t                   credentials_redacted = 0;
        std::vector<std::string> warnings;
    };

    // Imports .mako/mcp.json, .claude/settings.json, and .codex/config.toml safely.
    ImportReport import_workspace(const std::string& workspace_root);

    bool import_mako_mcp_json(const std::string& json_text,
                              ImportReport* report = nullptr,
                              std::string* err = nullptr);
    bool import_claude_settings_json(const std::string& json_text,
                                     ImportReport* report = nullptr,
                                     std::string* err = nullptr);
    bool import_codex_config_toml(const std::string& toml_text,
                                  ImportReport* report = nullptr,
                                  std::string* err = nullptr);

    void register_deferred_tool(const std::string& server_name,
                                const std::string& tool_name,
                                const std::string& one_line_desc,
                                const wh::Json& full_schema,
                                const std::string& source_harness = "mako");

    const std::vector<DeferredMcpTool>& deferred_tools() const { return tools_; }
    const std::vector<McpServerConfig>& redacted_servers() const { return servers_; }

    // Renders names-only Zone 1 index (server_name, tool_name, one_line_desc).
    // Full JSON Schemas are NEVER included in this output.
    std::string render_zone1_names_index() const;

    // On-demand search returning matching tools WITH their full JSON Schemas.
    std::vector<McpToolSearchResult> search_deferred_tools(const std::string& query,
                                                           size_t max_results = 10);

    // Exports all imported MCP server configs with every credential redacted.
    wh::Json export_redacted_servers_json() const;

    void clear();

private:
    std::vector<McpServerConfig>             servers_;
    std::vector<DeferredMcpTool>             tools_;
    std::unordered_map<std::string, wh::Json> deferred_schemas_; // "server::tool" -> schema

    void add_redacted_server(const McpServerConfig& raw_cfg, ImportReport* report);
    bool import_mcp_servers_object(const wh::Json& servers_obj,
                                   const std::string& source_harness,
                                   ImportReport* report);
};

// ============================================================================
// 3. Safe hooks.json Importer (Default Unpinned -> TrustedHookStore Required)
// ============================================================================

struct ImportedHook {
    wh::HookDefinition definition;
    std::string        source_harness; // "mako", "claude"
    std::string        source_file;
    std::string        matcher;
    std::string        computed_sha256;
    bool               trusted_hash_verified = false; // ALWAYS false by default on import!
};

struct HookImportReport {
    std::vector<ImportedHook> hooks;
    size_t                    files_scanned     = 0;
    size_t                    rejected_symlinks = 0;
    std::vector<std::string>  warnings;
};

class SafeHookImporter {
public:
    static std::string normalize_hook_event(std::string_view raw_event);

    // Imports .mako/hooks.json and .claude/settings.json safely.
    // Every imported hook has origin = HookOrigin::RepoLocal and trusted_hash_verified = false.
    static HookImportReport import_workspace(const std::string& workspace_root);

    static bool import_mako_hooks_json(const std::string& json_text,
                                       const std::string& workspace_root,
                                       const std::string& source_file,
                                       std::vector<ImportedHook>& out,
                                       std::string* err = nullptr);

    static bool import_claude_hooks_json(const std::string& json_text,
                                         const std::string& workspace_root,
                                         const std::string& source_file,
                                         std::vector<ImportedHook>& out,
                                         std::string* err = nullptr);

    // Evaluates imported hooks against TrustedHookStore (strictly requiring pin for RepoLocal).
    // Returns count of verified hooks.
    static size_t verify_against_trust_store(std::vector<ImportedHook>& hooks,
                                             const wh::TrustedHookStore& store);

    // Explicit user action: pins the hook's SHA-256 in TrustedHookStore and verifies it.
    static std::string pin_hook(ImportedHook& hook, wh::TrustedHookStore& store);

    // Execution gate: returns true ONLY if trusted_hash_verified == true AND
    // TrustedHookStore::verify_hook succeeds against current on-disk contents.
    static bool can_execute(const ImportedHook& hook,
                            const wh::TrustedHookStore& store,
                            wh::HookTrustResult* out_result = nullptr);
};

// ============================================================================
// 4. Layered Config Export / Import with Guaranteed Secret Sanitization
// ============================================================================

struct LayeredConfigBundle {
    std::string schema_version = "mako.config.v4";
    wh::Json    user_layer     = wh::Json::object();
    wh::Json    project_layer  = wh::Json::object();
    wh::Json    profile_layer  = wh::Json::object();
};

wh::Json merge_json_layers(const wh::Json& base, const wh::Json& overlay);
wh::Json merge_layered_config(const LayeredConfigBundle& bundle);

// Recursively replaces every secret key/value and inline credential with "<REDACTED>".
wh::Json sanitize_json_secrets(const wh::Json& value, size_t* redacted_count = nullptr);

wh::Json export_layered_config_object(const LayeredConfigBundle& bundle,
                                      size_t* redacted_count = nullptr);

std::string export_layered_config_json(const LayeredConfigBundle& bundle,
                                       size_t* redacted_count = nullptr);

bool import_layered_config_json(const std::string& json_text,
                                LayeredConfigBundle& out,
                                std::string* err = nullptr);

bool export_layered_config_file(const std::string& file_path,
                                const LayeredConfigBundle& bundle,
                                size_t* redacted_count = nullptr,
                                std::string* err = nullptr);

bool import_layered_config_file(const std::string& file_path,
                                LayeredConfigBundle& out,
                                std::string* err = nullptr);

} // namespace wh::ecosystem

namespace wh {
using ecosystem::kRedactedPlaceholder;
using ecosystem::is_safe_workspace_path;
using ecosystem::is_safe_workspace_regular_file;
using ecosystem::is_safe_workspace_dir;
using ecosystem::SkillFrontmatter;
using ecosystem::SkillIndexEntry;
using ecosystem::SkillBootIndexReport;
using ecosystem::ProgressiveSkillIndexer;
using ecosystem::McpServerConfig;
using ecosystem::DeferredMcpTool;
using ecosystem::McpToolSearchResult;
using ecosystem::is_secret_key;
using ecosystem::is_secret_header_name;
using ecosystem::redact_url_credentials;
using ecosystem::redact_mcp_arg;
using ecosystem::redact_mcp_args;
using ecosystem::redact_mcp_command_line;
using ecosystem::redact_mcp_server;
using ecosystem::DeferredMcpIndexer;
using ecosystem::ImportedHook;
using ecosystem::HookImportReport;
using ecosystem::SafeHookImporter;
using ecosystem::LayeredConfigBundle;
using ecosystem::merge_json_layers;
using ecosystem::merge_layered_config;
using ecosystem::sanitize_json_secrets;
using ecosystem::export_layered_config_object;
using ecosystem::export_layered_config_json;
using ecosystem::import_layered_config_json;
using ecosystem::export_layered_config_file;
using ecosystem::import_layered_config_file;
} // namespace wh
