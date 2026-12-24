// mako v4.4: Ultra-light Cross-Platform C++20 Agentic IDE & Token-Saving Cockpit.
// Entrypoint (src/cli/main.cpp): parses CLI options, loads config & auto-discovery,
// and dispatches to subcommands, headless modes, snapshot/demo mode, or live TUI.

#include "cli_internal.hpp"
#include "harness/platform.hpp"
#include "harness/goal_runner.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <set>
#include <filesystem>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    wh::cli::CliOptions opts;
    wh::GoalOptions goal;
    std::set<std::string> goal_flags;

    if (argc >= 2) {
        std::string first = argv[1];
        if (first == "stats" || first == "harness-compare" || first == "skill") {
            opts.subcmd = first;
            opts.subargs.assign(argv + 2, argv + argc);
            return wh::cli::run_stats_subcommand(opts);
        }
        if (first == "dashboard" || first == "dash") {
            std::vector<std::string> dargs;
            dargs.reserve(static_cast<size_t>(argc - 2));
            for (int i = 2; i < argc; ++i) {
                dargs.emplace_back(argv[i]);
            }
            return wh::cli::run_dashboard_subcommand(argv[0], dargs);
        }
        if (first == "mcp" || first == "acp" || first == "config" ||
            first == "memory" || first == "connect" || first == "status-wg" ||
            first == "collie-serve") {
            opts.subcmd = first;
            for (int i = 2; i < argc; ++i) {
                std::string a = argv[i];
                if (a == "--workspace" && i + 1 < argc) { opts.workspace = argv[++i]; opts.workspace_explicit = true; }
                else if (a == "--space" && i + 1 < argc) { opts.extra_spaces.push_back(argv[++i]); }
                else if (a == "--config" && i + 1 < argc) { opts.config_path = argv[++i]; opts.explicit_config = true; }
                else if (a == "--fallback-endpoint" && i + 1 < argc) opts.fallback_endpoints.push_back(argv[++i]);
                else if (a == "--allow-cloud-failover") opts.allow_cloud_failover = true;
                else if (a == "--speculative-reads") opts.speculative_reads = true;
                else if (a == "--endpoint" && i + 1 < argc) { opts.endpoint = argv[++i]; opts.explicit_endpoint = true; }
                else if (a == "--api-key" && i + 1 < argc) { opts.api_key = argv[++i]; opts.explicit_api_key = true; }
                else if (a == "--model" && i + 1 < argc) { opts.model_name = argv[++i]; opts.explicit_model = true; }
                else if (a == "--profile" && i + 1 < argc) { opts.profile_arg = argv[++i]; opts.explicit_profile = true; }
                else if (a == "--collie-socket" && i + 1 < argc) { opts.collie_socket = argv[++i]; }
                else if (a == "--collie-http" && i + 1 < argc) { opts.collie_http = argv[++i]; }
                else if (a == "--collie-token" && i + 1 < argc) { opts.collie_token = argv[++i]; }
                else if (a == "--host-name" && i + 1 < argc) { opts.collie_host_name = argv[++i]; }
                else if (a == "--max-tool-rounds" && i + 1 < argc) {
                    try {
                        opts.max_tool_rounds = std::clamp(std::stoi(argv[++i]), 1, 200);
                        opts.explicit_max_tool_rounds = true;
                    } catch (...) {
                        std::fprintf(stderr, "Invalid --max-tool-rounds value (expected 1..200)\n");
                        return 1;
                    }
                }
                else if (a.rfind("--max-tool-rounds=", 0) == 0) {
                    try {
                        opts.max_tool_rounds = std::clamp(std::stoi(a.substr(18)), 1, 200);
                        opts.explicit_max_tool_rounds = true;
                    } catch (...) {
                        std::fprintf(stderr, "Invalid --max-tool-rounds value (expected 1..200)\n");
                        return 1;
                    }
                }
                else if (a == "--auto-approve" || a == "--yolo") { opts.auto_approve = true; }
                else if (a == "--db" && i + 1 < argc) { opts.db_path = argv[++i]; }
                else if (a == "--trace" && i + 1 < argc) { opts.trace_path = argv[++i]; }
                else if (a == "--warpgrid-ctrl" && i + 1 < argc) opts.warpgrid_ctrl_socket = argv[++i];
                else if (a == "--restricted") opts.restricted_mode = true;
                else if (a == "--safe-mode") opts.safe_mode = true;
                else if (a == "--no-sandbox") opts.no_sandbox = true;
                else if (a == "--mock") opts.mock_mode = true;
                else opts.subargs.push_back(a);
            }
        }
    }

    for (int i = opts.subcmd.empty() ? 1 : argc; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            wh::cli::print_help(argv[0]);
            std::fprintf(stderr, "  --goal TEXT --goal-verify CMD   Run until independent verification passes\n"
                                 "    [--max-tokens N] [--max-usd X] [--max-wall-sec S] [--max-verify-retries K]\n"
                                 "    Zero disables a cap. Verification retries default to 2 (0..10).\n");
            return 0;
        }
        else if (a == "--goal" || a == "--goal-verify" || a == "--max-tokens" ||
                 a == "--max-usd" || a == "--max-wall-sec" || a == "--max-verify-retries") {
            if (!goal_flags.insert(a).second || ++i >= argc || !*argv[i]) {
                std::fprintf(stderr, "Expected one value for %s\n", a.c_str());
                return 1;
            }
            const std::string value = argv[i];
            auto number = [&](auto& out) {
                const char* end = value.data() + value.size();
                const auto parsed = std::from_chars(value.data(), end, out);
                return parsed.ec == std::errc{} && parsed.ptr == end;
            };
            bool valid = true;
            if (a == "--goal") goal.text = value;
            else if (a == "--goal-verify") goal.verify = value;
            else if (a == "--max-tokens") valid = number(goal.max_tokens) && goal.max_tokens >= 0;
            else if (a == "--max-usd")
                valid = number(goal.max_usd) && std::isfinite(goal.max_usd) && goal.max_usd >= 0;
            else if (a == "--max-wall-sec") valid = number(goal.max_wall_sec) && goal.max_wall_sec >= 0;
            else valid = number(goal.max_verify_retries);
            if (!valid) {
                std::fprintf(stderr, "Invalid value for %s\n", a.c_str());
                return 1;
            }
        }
        else if (a == "--demo") opts.demo_mode = true;
        else if (a == "--snapshot") opts.snapshot_mode = true;
        else if (a == "--plain") opts.plain_snapshot = true;
        else if (a == "--mock") opts.mock_mode = true;
        else if (a == "--split") opts.split_flag = true;
        else if (a == "--compact") opts.compact_mode = true;
        else if (a == "--insights") opts.insights_mode = true;
        else if (a == "--list-profiles") opts.list_profiles_mode = true;
        else if (a == "--setup") opts.setup_mode = true;
        else if (a == "--models") opts.models_mode = true;
        else if (a == "--mcp") opts.mcp_mode = true;
        else if (a == "--skills") opts.skills_mode = true;
        else if (a == "--map") opts.map_mode = true;
        else if (a == "--attach") opts.attach_daemon = true;
        else if (a == "--restricted") opts.restricted_mode = true;
        else if (a == "--safe-mode") opts.safe_mode = true;
        else if (a == "--no-sandbox") opts.no_sandbox = true;
        else if (a == "--auto-approve" || a == "--yolo") opts.auto_approve = true;
        else if (a == "--resume") {
            opts.has_resume = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                opts.resume_session_id = argv[++i];
            } else {
                opts.resume_session_id = "last";
            }
        }
        else if (a.rfind("--resume=", 0) == 0) {
            opts.has_resume = true;
            std::string rid = a.substr(9);
            opts.resume_session_id = rid.empty() ? "last" : rid;
        }
        else if (a == "--db" && i + 1 < argc) opts.db_path = argv[++i];
        else if (a == "--no-alt-screen") opts.no_alt_screen = true;
        else if (a == "--warpgrid-status") opts.warpgrid_status_mode = true;
        else if (a == "--daemon-socket" && i + 1 < argc) { opts.daemon_socket = argv[++i]; opts.attach_daemon = true; }
        else if (a == "--warpgrid-ctrl" && i + 1 < argc) opts.warpgrid_ctrl_socket = argv[++i];
        else if (a == "--trace" && i + 1 < argc) opts.trace_path = argv[++i];
        else if (a == "--config" && i + 1 < argc) { opts.config_path = argv[++i]; opts.explicit_config = true; }
        else if (a == "--workspace" && i + 1 < argc) { opts.workspace = argv[++i]; opts.workspace_explicit = true; }
        else if (a == "--space" && i + 1 < argc) opts.extra_spaces.push_back(argv[++i]);
        else if (a == "--profile" && i + 1 < argc) { opts.profile_arg = argv[++i]; opts.explicit_profile = true; }
        else if (a == "--briefing-llm" && i + 1 < argc) opts.briefing_llm = argv[++i];
        else if (a == "--cockpit-dock" && i + 1 < argc) opts.dock_arg = argv[++i];
        else if (a == "--collie") opts.collie_force_enable = true;
        else if (a == "--no-collie") opts.collie_force_disable = true;
        else if (a == "--collie-socket" && i + 1 < argc) opts.collie_socket = argv[++i];
        else if (a == "--collie-http" && i + 1 < argc) opts.collie_http = argv[++i];
        else if (a == "--collie-token" && i + 1 < argc) opts.collie_token = argv[++i];
        else if (a == "--fallback-endpoint" && i + 1 < argc) opts.fallback_endpoints.push_back(argv[++i]);
        else if (a == "--allow-cloud-failover") opts.allow_cloud_failover = true;
        else if (a == "--speculative-reads") opts.speculative_reads = true;
        else if (a == "--endpoint" && i + 1 < argc) { opts.endpoint = argv[++i]; opts.explicit_endpoint = true; }
        else if (a == "--api-key" && i + 1 < argc) { opts.api_key = argv[++i]; opts.explicit_api_key = true; }
        else if (a == "--model" && i + 1 < argc) { opts.model_name = argv[++i]; opts.explicit_model = true; }
        else if (a == "--gguf" && i + 1 < argc) opts.gguf_path = argv[++i];
        else if (a == "--theme" && i + 1 < argc) opts.theme = argv[++i];
        else if (a == "--prompt" && i + 1 < argc) opts.prompt = argv[++i];
        else if (a == "--hard-ctx" && i + 1 < argc) { opts.hard_ctx = static_cast<uint32_t>(std::stoul(argv[++i])); opts.explicit_hard_ctx = true; }
        else if (a == "--effective-ctx" && i + 1 < argc) { opts.eff_ctx = static_cast<uint32_t>(std::stoul(argv[++i])); opts.explicit_eff_ctx = true; }
        else if (a == "--max-tool-rounds" && i + 1 < argc) {
            try {
                opts.max_tool_rounds = std::clamp(std::stoi(argv[++i]), 1, 200);
                opts.explicit_max_tool_rounds = true;
            } catch (...) {
                std::fprintf(stderr, "Invalid --max-tool-rounds value (expected 1..200)\n");
                return 1;
            }
        }
        else if (a.rfind("--max-tool-rounds=", 0) == 0) {
            try {
                opts.max_tool_rounds = std::clamp(std::stoi(a.substr(18)), 1, 200);
                opts.explicit_max_tool_rounds = true;
            } catch (...) {
                std::fprintf(stderr, "Invalid --max-tool-rounds value (expected 1..200)\n");
                return 1;
            }
        }
        else if (a == "--width" && i + 1 < argc) opts.snap_w = std::stoi(argv[++i]);
        else if (a == "--height" && i + 1 < argc) opts.snap_h = std::stoi(argv[++i]);
        else {
            std::fprintf(stderr, "Unknown option: %s (try --help)\n", a.c_str());
            return 1;
        }
    }

    if (!goal_flags.empty() && (goal.text.empty() || goal.verify.empty() || !opts.prompt.empty())) {
        std::fprintf(stderr, "Expected --goal TEXT and --goal-verify CMD without --prompt\n");
        return 1;
    }
    if (opts.skills_mode) return wh::cli::run_skills_mode(opts.workspace);
    if (opts.map_mode)    return wh::cli::run_map_mode(opts.workspace);
    if (opts.models_mode) return wh::cli::run_models_mode();

    opts.resolved_toml = opts.config_path.empty() ? "warp-harness.toml" : opts.config_path;
    wh::HarnessConfig cfg;
    wh::cli::TomlExplicitFields toml_fields;
    if (!opts.config_path.empty()) {
        opts.explicit_config = true;
        toml_fields = wh::cli::load_cli_config_toml(opts.config_path, cfg, /*from_repo=*/false);
    } else if (std::filesystem::exists("warp-harness.toml")) {
        toml_fields = wh::cli::load_cli_config_toml("warp-harness.toml", cfg, /*from_repo=*/true);
        if (toml_fields.has_endpoint || toml_fields.has_model) {
            opts.explicit_config = true;
        }
    }
    if (toml_fields.has_ctx_hard_limit) {
        opts.toml_has_hard_ctx = true;
    }
    if (toml_fields.has_ctx_eff_limit) {
        opts.toml_has_eff_ctx = true;
    }
    cfg.workspace_dir = opts.workspace;
    if (!opts.fallback_endpoints.empty()) cfg.fallback_endpoints = opts.fallback_endpoints;
    if (opts.allow_cloud_failover) cfg.allow_cloud_failover = true;
    if (opts.speculative_reads) cfg.speculative_reads = true;
    if (opts.no_sandbox) {
        cfg.sandbox_enabled = false;
    }
    if (opts.safe_mode) {
        cfg.security_mode  = wh::SecurityMode::SafeMode;
        cfg.execution_mode = wh::AgentExecutionMode::Manual;
    } else if (opts.restricted_mode) {
        cfg.security_mode  = wh::SecurityMode::Restricted;
        cfg.execution_mode = wh::AgentExecutionMode::Plan;
    } else if (opts.auto_approve) {
        cfg.safety_mode    = wh::SafetyMode::AutoWorktree;
        cfg.execution_mode = wh::AgentExecutionMode::Auto;
    }
    if (!opts.endpoint.empty()) {
        cfg.endpoint = opts.endpoint;
        cfg.smol_endpoint = opts.endpoint;
    }
    if (opts.explicit_api_key) {
        cfg.api_key = opts.api_key;
    }
    if (!opts.model_name.empty()) cfg.model_name = opts.model_name;
    if (!opts.gguf_path.empty()) cfg.gguf_path = opts.gguf_path;
    if (!opts.theme.empty()) cfg.theme = opts.theme;
    if (opts.explicit_max_tool_rounds && opts.max_tool_rounds > 0) {
        cfg.max_tool_rounds = std::clamp(opts.max_tool_rounds, 1, 200);
    }
    if (opts.explicit_hard_ctx && opts.hard_ctx > 0) {
        cfg.ctx_hard_limit = opts.hard_ctx;
    } else if (!opts.explicit_profile && opts.toml_has_hard_ctx && cfg.ctx_hard_limit > 0) {
        opts.hard_ctx = cfg.ctx_hard_limit;
    }
    if (opts.explicit_eff_ctx && opts.eff_ctx > 0) {
        cfg.ctx_effective_limit = opts.eff_ctx;
    } else if (!opts.explicit_profile && opts.toml_has_eff_ctx && cfg.ctx_effective_limit > 0) {
        opts.eff_ctx = cfg.ctx_effective_limit;
    }
    if (cfg.ctx_effective_limit > cfg.ctx_hard_limit) cfg.ctx_effective_limit = cfg.ctx_hard_limit;
    if (opts.mock_mode) cfg.provider = "mock";
    if (!opts.dock_arg.empty()) {
        wh::CockpitDock parsed{};
        if (!wh::cli::parse_dock_arg(opts.dock_arg, parsed)) {
            std::fprintf(stderr, "Invalid --cockpit-dock value: %s (expected left-bottom|right|bottom|hidden)\n",
                         opts.dock_arg.c_str());
            return 1;
        }
        cfg.layout.cockpit_dock = parsed;
    }
    if (opts.split_flag) {
        cfg.layout.pane_split = wh::PaneSplitMode::SplitVertical;
    }
    if (opts.compact_mode) {
        cfg.layout.compact_mode = true;
    }
    if (opts.collie_force_enable) {
        cfg.collie_enabled = true;
    }
    if (!opts.collie_socket.empty()) {
        cfg.collie_enabled = true;
        cfg.collie_socket_path = opts.collie_socket;
    }
    if (!opts.collie_http.empty()) {
        cfg.collie_enabled = true;
        cfg.collie_http_bind = opts.collie_http;
    }
    if (!opts.collie_token.empty()) {
        cfg.collie_bearer_token = opts.collie_token;
    }
    if (opts.collie_force_disable) {
        cfg.collie_enabled = false;
    }

    if (opts.warpgrid_status_mode || opts.subcmd == "status-wg") {
        return wh::cli::run_warpgrid_status_mode(opts, cfg);
    }

    // Build ProfileManager & run deterministic zero-token auto-discovery (fast <= 120ms)
    wh::ProfileManager profile_mgr(cfg);
    wh::DiscoveryResult disc;
    const bool explicit_local_model =
        opts.explicit_model && !opts.explicit_profile &&
        !wh::cli::is_known_cloud_model_name(opts.model_name);
    const bool lock_local_default =
        (opts.explicit_config || opts.explicit_endpoint || explicit_local_model) && !opts.explicit_profile;
    if (!opts.demo_mode || opts.setup_mode || opts.list_profiles_mode || opts.mcp_mode) {
        auto denv = wh::make_default_discovery_env(cfg.workspace_dir);
        disc = wh::run_auto_discovery(denv);
        profile_mgr.merge_discovered_profiles(
            disc.profiles,
            lock_local_default ? std::string{} : disc.recommended_default_id,
            lock_local_default ? false : disc.single_account_auto_default);

        // Live WarpGrid auto-rebind: if WarpGrid is running locally on ANY port (e.g. 38471),
        // transparently rebind any offline WarpGrid profile (like warpgrid-qwen4 configured on 18093)
        // and default cfg.endpoint to the live WarpGrid instance so MAKO works immediately out of the box!
        if (!opts.mock_mode && !opts.explicit_endpoint) {
            const wh::LiveWarpGridInfo live_wg = wh::discover_live_warpgrid(denv);
            if (live_wg.online) {
                // A configured endpoint that answers is the user's choice: keep it (and its model),
                // even when another WarpGrid is also running on this machine.
                auto is_other_live_server = [&](const std::string& url) {
                    std::string hp = url;
                    if (size_t pos = hp.find("://"); pos != std::string::npos) hp = hp.substr(pos + 3);
                    hp = hp.substr(0, hp.find('/'));
                    const size_t col = hp.rfind(':');
                    if (col == std::string::npos) return false;
                    const int port = std::atoi(hp.substr(col + 1).c_str());
                    std::string host = hp.substr(0, col);
                    if (host.empty() || host == "localhost") host = "127.0.0.1";
                    if (port <= 0 || port > 65535) return false;
                    if (host == live_wg.host && port == live_wg.port) return false;
                    return wh::fast_tcp_probe(host, port, 80);
                };
                for (auto p : profile_mgr.list()) {
                    if (p.kind != wh::ProfileKind::WarpGrid) continue;
                    // Rebind offline WarpGrid profiles to the live port
                    if (is_other_live_server(p.endpoint)) {
                        p.detected_ready = true;
                        profile_mgr.add_or_update(std::move(p));
                        continue;
                    }
                    p.endpoint = live_wg.endpoint;
                    if (!live_wg.model.empty() && !opts.explicit_model) {
                        p.model = live_wg.model;
                    }
                    p.detected_ready = true;
                    p.status_hint    = "Ativo :" + std::to_string(live_wg.port);
                    profile_mgr.add_or_update(std::move(p));
                }
                const bool keep_cfg_endpoint = toml_fields.has_endpoint && is_other_live_server(cfg.endpoint);
                if (!keep_cfg_endpoint && (cfg.provider == "warpgrid" || cfg.provider.empty())) {
                    cfg.endpoint = live_wg.endpoint;
                    if (!live_wg.model.empty() && !opts.explicit_model) {
                        cfg.model_name = live_wg.model;
                    }
                }
            }
        }
    }
    if (!opts.profile_arg.empty()) {
        std::string resolved_pid = wh::cli::resolve_profile_alias(profile_mgr, opts.profile_arg);
        if (resolved_pid.empty() || !profile_mgr.set_default(resolved_pid)) {
            std::fprintf(stderr, "Unknown profile '%s' (use --setup or --list-profiles to inspect)\n",
                         opts.profile_arg.c_str());
            return 1;
        }
        opts.profile_arg = resolved_pid;
        if (const auto* sel = profile_mgr.get(opts.profile_arg)) {
            wh::AccountProfile overridden = *sel;
            if (opts.explicit_model && !opts.model_name.empty()) {
                overridden.model = opts.model_name;
            }
            if (opts.explicit_endpoint && !opts.endpoint.empty()) {
                if (wh::cli::is_loopback_endpoint_url(opts.endpoint) && !opts.explicit_api_key &&
                    (overridden.kind == wh::ProfileKind::OpenRouter ||
                     overridden.kind == wh::ProfileKind::DeepInfra ||
                     overridden.kind == wh::ProfileKind::GoogleAIStudio ||
                     wh::is_anthropic_native_profile(overridden) ||
                     wh::is_openai_responses_native_profile(overridden) ||
                     wh::is_vertex_gemini_native_profile(overridden) ||
                     (!overridden.endpoint.empty() && !wh::cli::is_loopback_endpoint_url(overridden.endpoint)))) {
                    overridden.api_key.clear();
                    overridden.api_key_env.clear();
                    overridden.env_overrides.erase("OPENROUTER_API_KEY");
                    overridden.env_overrides.erase("DEEPINFRA_API_KEY");
                    overridden.env_overrides.erase("GEMINI_API_KEY");
                    overridden.env_overrides.erase("GOOGLE_API_KEY");
                    overridden.env_overrides.erase("ANTHROPIC_API_KEY");
                    overridden.env_overrides.erase("OPENAI_API_KEY");
                }
                overridden.endpoint = opts.endpoint;
            }
            if (opts.explicit_api_key) {
                overridden.api_key = opts.api_key;
                overridden.api_key_env.clear();
            }
            if (opts.explicit_hard_ctx && opts.hard_ctx > 0) {
                overridden.ctx_hard_limit = opts.hard_ctx;
            }
            if (opts.explicit_eff_ctx && opts.eff_ctx > 0) {
                overridden.ctx_effective_limit = opts.eff_ctx;
            }
            profile_mgr.add_or_update(std::move(overridden));
            profile_mgr.set_default(opts.profile_arg);
        }
    }

    if (!opts.subcmd.empty()) {
        if (opts.subcmd == "collie-serve") {
            return wh::cli::run_collie_serve_subcommand(opts, cfg, profile_mgr);
        }
        return wh::cli::run_subcommand(opts, cfg, profile_mgr);
    }
    if (opts.setup_mode || opts.list_profiles_mode) {
        return wh::cli::run_setup_or_profiles_mode(cfg, profile_mgr, disc);
    }
    if (opts.mcp_mode) {
        return wh::cli::run_mcp_list_mode(cfg);
    }

    // Build ordered list of Space launch specs
    std::vector<wh::cli::SpaceLaunchSpec> launch_spaces;
    if (!opts.workspace_explicit && opts.extra_spaces.empty() && !cfg.space_bindings.empty()) {
        for (const auto& sb : cfg.space_bindings) {
            std::string p = wh::expand_user_path(sb.path.empty() ? "." : sb.path);
            launch_spaces.push_back({sb.name.empty() ? wh::cli::space_display_name(p) : sb.name,
                                     p, sb.profile_id, sb.expanded});
        }
    } else {
        std::string wpath = wh::expand_user_path(cfg.workspace_dir);
        launch_spaces.push_back({wh::cli::space_display_name(wpath), wpath, opts.profile_arg, true});
        for (const auto& raw : opts.extra_spaces) {
            if (raw.empty()) continue;
            auto [dir, pid] = wh::cli::parse_space_spec(raw);
            std::string expanded = wh::expand_user_path(dir);
            launch_spaces.push_back({wh::cli::space_display_name(expanded), expanded, pid, true});
        }
    }

    if (opts.insights_mode) {
        return wh::cli::run_insights_mode(opts, cfg, launch_spaces);
    }
    if (opts.snapshot_mode) {
        return wh::cli::run_snapshot_mode(opts, cfg, profile_mgr, disc, launch_spaces);
    }
    if (!goal_flags.empty()) return wh::cli::run_goal_mode(opts, goal, cfg, profile_mgr);
    if (!opts.prompt.empty()) {
        return wh::cli::run_headless_prompt_mode(opts, cfg, profile_mgr);
    }
    if (opts.demo_mode) {
        return wh::cli::run_demo_interactive_mode(opts, cfg);
    }
    return wh::cli::run_live_tui_mode(opts, cfg, profile_mgr, disc, launch_spaces);
}
