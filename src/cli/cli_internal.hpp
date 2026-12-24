#pragma once
// Internal declarations shared across src/cli/*.cpp translation units.

#include "harness/auto_discover.hpp"
#include "harness/config.hpp"
#include "harness/profiles.hpp"
#include "harness/provider.hpp"
#include "harness/shell_safety.hpp"
#include "harness/types.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace wh::storage { class MakoStore; }
namespace wh { struct GoalOptions; }

namespace wh::cli {

struct SpaceLaunchSpec {
    std::string name;
    std::string path;
    std::string profile_id;
    bool        expanded = true;
};

struct CliOptions {
    std::string config_path;
    std::string resolved_toml = "warp-harness.toml";
    std::string workspace = ".";
    bool        workspace_explicit = false;
    std::vector<std::string> extra_spaces;
    std::string profile_arg;
    std::string briefing_llm;
    std::string endpoint;
    std::vector<std::string> fallback_endpoints;
    bool allow_cloud_failover = false;
    bool speculative_reads = false;
    std::string api_key;
    std::string model_name;
    std::string gguf_path;
    std::string theme;
    std::string prompt;
    std::string dock_arg;
    std::string collie_socket;
    std::string collie_http;
    std::string collie_token;
    std::string collie_host_name;
    std::string trace_path;
    std::string daemon_socket;
    std::string warpgrid_ctrl_socket;
    uint32_t    hard_ctx = 0;
    uint32_t    eff_ctx = 0;
    int         max_tool_rounds = 0;
    bool        explicit_config = false;
    bool        explicit_endpoint = false;
    bool        explicit_api_key = false;
    bool        explicit_model = false;
    bool        explicit_profile = false;
    bool        explicit_hard_ctx = false;
    bool        explicit_eff_ctx = false;
    bool        explicit_max_tool_rounds = false;
    bool        toml_has_hard_ctx = false;
    bool        toml_has_eff_ctx = false;
    bool        auto_approve = false;
    bool        has_resume = false;
    std::string resume_session_id;
    std::string db_path;
    bool        demo_mode = false;
    bool        snapshot_mode = false;
    bool        plain_snapshot = false;
    bool        mock_mode = false;
    bool        split_flag = false;
    bool        compact_mode = false;
    bool        insights_mode = false;
    bool        list_profiles_mode = false;
    bool        setup_mode = false;
    bool        models_mode = false;
    bool        mcp_mode = false;
    bool        skills_mode = false;
    bool        map_mode = false;
    bool        attach_daemon = false;
    bool        restricted_mode = false;
    bool        safe_mode = false;
    bool        no_sandbox = false;
    bool        no_alt_screen = false;
    bool        warpgrid_status_mode = false;
    bool        collie_force_enable = false;
    bool        collie_force_disable = false;
    int         snap_w = 120;
    int         snap_h = 36;
    std::string subcmd;
    std::vector<std::string> subargs;
};

// Shared CLI helpers (implemented in cli_subcommands.cpp)
void print_help(const char* argv0);
bool parse_dock_arg(const std::string& s, wh::CockpitDock& out);
bool parse_host_port(const std::string& spec, std::string& host, int& port);
std::pair<std::string, std::string> parse_space_spec(const std::string& spec);
std::string make_server_slug(const std::string& raw_url);
std::string space_display_name(const std::string& dir);
bool save_layout_preserving_toml(const std::string& toml_path,
                                 const std::string& theme,
                                 const wh::LayoutConfig& layout);
bool save_default_profile_preserving_toml(const std::string& toml_path,
                                          const wh::AccountProfile& prof);
int64_t steady_now_ms();
std::string format_security_mode_badge(const CliOptions& opts);
std::string format_git_remote_url(const std::string& raw_url);
std::string detect_git_remote_label(const std::string& dir);
bool is_local_warpgrid_endpoint(const std::string& endpoint, wh::ProfileKind kind);
bool is_loopback_endpoint_url(const std::string& endpoint);
bool is_known_cloud_model_name(const std::string& model);
std::string resolve_profile_alias(const wh::ProfileManager& profile_mgr, const std::string& raw_profile);

struct TomlExplicitFields {
    bool        has_endpoint       = false;
    bool        has_model          = false;
    bool        has_ctx_hard_limit = false;
    bool        has_ctx_eff_limit  = false;
    bool        has_profiles       = false;
    std::string model_alias;
};

TomlExplicitFields load_cli_config_toml(const std::string& path,
                                        wh::HarnessConfig& cfg,
                                        bool from_repo = true);

struct ResolvedCliTarget {
    wh::HarnessConfig                cfg;
    std::shared_ptr<wh::LlmProvider> provider;
    std::string                      profile_id;
    std::string                      profile_label;
    uint32_t                         hard_ctx_override = 0;
    uint32_t                         eff_ctx_override  = 0;
    bool                             used_profile      = false;
};

ResolvedCliTarget resolve_cli_execution_target(const CliOptions& opts,
                                               const wh::HarnessConfig& base_cfg,
                                               const wh::ProfileManager& profile_mgr,
                                               const std::string& model_override = "");

enum class DirectShellAction : uint8_t {
    RunImmediate     = 0, // Safe read-only command: execute immediately (0 LLM tokens)
    RequireApproval  = 1, // Destructive or mutating in Plan/Manual/SafeMode: pop ApprovalModal
    RunAsyncNoPrompt = 2, // Non-destructive mutating in Auto + Standard: run async without modal
    Blocked          = 3  // Blocked by Restricted security mode
};

struct DirectShellPlan {
    DirectShellAction action         = DirectShellAction::RequireApproval;
    std::string       command;
    bool              is_destructive = false;
    bool              is_readonly    = false;
    std::string       reason;
};

// Shared with the agent's run_command gate (harness/shell_safety.hpp)
using wh::is_destructive_shell_command;
using wh::is_readonly_shell_command;
DirectShellPlan classify_direct_shell_command(const std::string& raw_cmd,
                                              wh::AgentExecutionMode exec_mode,
                                              wh::SecurityMode security_mode,
                                              bool terminal_input = false);

// Quick / Subcommand / Headless modes (implemented in cli_subcommands.cpp)
std::string resolve_session_db_path(const CliOptions& opts, const std::string& workspace);
std::string latest_workspace_session(const storage::MakoStore& store);
void record_headless_costs(storage::MakoStore& store, const std::string& session_id,
                           const HarnessConfig& cfg, bool mock, const std::vector<UsageStats>& rounds);
int run_stats_subcommand(const CliOptions& opts);
int run_goal_mode(const CliOptions& opts, const GoalOptions& goal, const HarnessConfig& cfg,
                  const ProfileManager& profiles);
int run_skills_mode(const std::string& workspace);
int run_map_mode(const std::string& workspace);
int run_models_mode();
int run_warpgrid_status_mode(const CliOptions& opts,
                             const wh::HarnessConfig& cfg);
int run_subcommand(const CliOptions& opts,
                   const wh::HarnessConfig& cfg,
                   wh::ProfileManager& profile_mgr);
int run_setup_or_profiles_mode(const wh::HarnessConfig& cfg,
                               const wh::ProfileManager& profile_mgr,
                               const wh::DiscoveryResult& disc);
int run_mcp_list_mode(const wh::HarnessConfig& cfg);
int run_insights_mode(const CliOptions& opts,
                      const wh::HarnessConfig& cfg,
                      const std::vector<SpaceLaunchSpec>& launch_spaces);
int run_headless_prompt_mode(const CliOptions& opts,
                             const wh::HarnessConfig& cfg,
                             wh::ProfileManager& profile_mgr);

// Snapshot & Demo TUI modes (implemented in demo_mode.cpp)
int run_snapshot_mode(const CliOptions& opts,
                      const wh::HarnessConfig& cfg,
                      wh::ProfileManager& profile_mgr,
                      const wh::DiscoveryResult& disc,
                      const std::vector<SpaceLaunchSpec>& launch_spaces);
int run_demo_interactive_mode(const CliOptions& opts,
                              const wh::HarnessConfig& cfg);

// Headless Always-On Collie Durable Server (implemented in collie_serve.cpp)
int run_collie_serve_subcommand(const CliOptions& opts,
                                const wh::HarnessConfig& base_cfg,
                                wh::ProfileManager& profile_mgr);

// Live Dashboard TUI subcommand (implemented in dashboard_tui.cpp)
int run_dashboard_subcommand(const char* argv0, const std::vector<std::string>& args);

// Live Interactive Multi-Space TUI (implemented in tui_wiring.cpp)
int run_live_tui_mode(const CliOptions& opts,
                      const wh::HarnessConfig& cfg,
                      wh::ProfileManager& profile_mgr,
                      wh::DiscoveryResult& disc,
                      const std::vector<SpaceLaunchSpec>& launch_spaces);

} // namespace wh::cli
