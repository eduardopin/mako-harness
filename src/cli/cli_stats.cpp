#include "cli_internal.hpp"
#include "harness/harness_compare.hpp"
#include "harness/goal_runner.hpp"
#include "harness/cli_providers.hpp"
#include "harness/platform.hpp"
#include "harness/provider_failover.hpp"
#include "storage/mako_store.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>

namespace wh::cli {

std::string resolve_session_db_path(const CliOptions& opts, const std::string& workspace) {
    if (!opts.db_path.empty()) {
        return wh::expand_user_path(opts.db_path);
    }
    if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg && *xdg) {
        return (std::filesystem::path(xdg) / "mako" / "mako.db").string();
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return (std::filesystem::path(home) / ".local" / "state" / "mako" / "mako.db").string();
    }
    return (std::filesystem::path(workspace.empty() ? "." : workspace) / ".mako" / "mako.db").string();
}

void record_headless_costs(storage::MakoStore& store, const std::string& session_id,
                           const HarnessConfig& cfg, bool mock, const std::vector<UsageStats>& rounds) {
    const bool base_local = mock || is_loopback_endpoint_url(cfg.endpoint);
    const std::string base_provider = mock ? "mock" : cfg.provider;
    for (const auto& u : rounds) {
        const bool eff_local = u.failover_used
            ? is_local_endpoint_url(u.provider_endpoint)
            : base_local;
        const std::string eff_provider = u.failover_used
            ? failover_provider_label(u.provider_endpoint)
            : base_provider;
        if (!store.record_turn_cost(session_id, eff_provider, cfg.model_name, u, eff_local))
            std::cerr << "[session] Failed to record turn cost\n";
    }
}

namespace {
int error(const std::string& message) {
    std::cerr << "[mako] " << message << '\n';
    return 1;
}

void print_totals(const storage::CostTotals& row, bool json) {
    if (json) {
        // Use round-trip precision for USD. Json::dump uses six significant digits.
        std::cout << std::setprecision(std::numeric_limits<double>::max_digits10)
                  << "\"measured_usd\":" << row.measured_usd
                  << ",\"estimated_usd\":" << row.estimated_usd
                  << ",\"unknown_cost_tokens\":" << row.unknown_cost_tokens;
    } else {
        std::cout << std::setprecision(10) << "measured $" << row.measured_usd
                  << "  estimated $" << row.estimated_usd
                  << "  unknown cost " << row.unknown_cost_tokens << " tokens\n";
    }
}

int stats(storage::MakoStore& store, bool json) {
    std::string err;
    const auto summary = store.summarize_costs({}, &err);
    if (!err.empty()) return error(err);
    std::cout << (json ? "{" : "Total  ");
    print_totals(summary, json);
    if (json) std::cout << ",\"per_model\":[";
    bool first = true;
    for (const auto& row : summary.per_model) {
        if (json) {
            if (!first) std::cout << ',';
            std::cout << "{\"provider_id\":" << Json::escape(row.provider_id)
                      << ",\"model\":" << Json::escape(row.model) << ',';
        } else {
            std::cout << row.provider_id << '/' << row.model << "  ";
        }
        print_totals(row, json);
        if (json) std::cout << '}';
        first = false;
    }
    if (json) std::cout << "]}\n";
    return 0;
}

Json metrics(const HarnessRunMetrics& m) {
    Json j = Json::object();
    j["ok"] = m.ok;
    j["rounds"] = m.rounds;
    j["uncached_tokens"] = m.uncached_tokens;
    j["cached_tokens"] = m.cached_tokens;
    j["wall_ms"] = m.wall_ms;
    j["supervisor_alerts"] = m.supervisor_alerts;
    j["stop_reason"] = m.stop_reason;
    return j;
}

int compare(const std::string& baseline, const std::string& candidate, const std::string& prompt,
            bool mock, bool json) {
    if (baseline.empty() || candidate.empty() || prompt.empty())
        return error("Expected --baseline <toml> --candidate <toml> --prompt <text>");
    HarnessConfig a, b;
    auto load = [mock](const std::string& file, HarnessConfig& cfg) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(file, ec) || !std::ifstream(file)) return false;
        load_cli_config_toml(file, cfg, false);
        if (mock) {
            cfg.provider = "mock";
        } else if (!cfg.profiles.empty()) {
            const ProfileManager profiles(cfg);
            const auto* profile = profiles.get(profiles.default_profile_id());
            if (!profile) return false;
            cfg = apply_profile_to_config(cfg, *profile);
        }
        return true;
    };
    if (!load(baseline, a) || !load(candidate, b)) return error("Cannot read comparison TOML");
    auto factory = [](const HarnessConfig& cfg) -> std::shared_ptr<LlmProvider> {
        if (cfg.provider == "mock") return std::make_shared<MockProvider>();
        if (!cfg.profiles.empty()) {
            const ProfileManager profiles(cfg);
            if (auto* p = profiles.get(profiles.default_profile_id())) return create_provider_for_profile(*p);
            return nullptr;
        }
        if (cfg.provider == "warpgrid") return std::make_shared<WarpGridProvider>();
        return std::make_shared<OpenAICompatProvider>();
    };
    const auto report = compare_harness_configs(a, b, prompt, factory);
    auto data = Json::object();
    data["baseline"] = metrics(report.baseline);
    data["candidate"] = metrics(report.candidate);
    data["winner"] = report.winner;
    if (json) std::cout << data.dump() << '\n';
    else std::cout << "Baseline   " << data.get("baseline").dump()
                   << "\nCandidate  " << data.get("candidate").dump()
                   << "\nWinner     " << report.winner << '\n';
    return report.baseline.ok && report.candidate.ok ? 0 : 1;
}
} // namespace

int run_goal_mode(const CliOptions& opts, const GoalOptions& goal, const HarnessConfig& cfg,
                  const ProfileManager& profiles) {
    auto target = resolve_cli_execution_target(opts, cfg, profiles);
    auto& active = target.cfg;
    if (opts.mock_mode) {
        active.provider = "mock";
        target.provider = std::make_shared<MockProvider>();
    }
    if (active.security_mode == SecurityMode::Standard && active.safety_mode != SafetyMode::ReadOnly)
        active.execution_mode = AgentExecutionMode::Auto;
    storage::MakoStore store;
    std::string err;
    if (!store.open(resolve_session_db_path(opts, active.workspace_dir), &err)) {
        std::cerr << "[goal] status=FAILED reason=DbError opening goal store: " << err << '\n';
        return 1;
    }
    TrustedHookStore trusted(TrustedHookStore::default_store_path());
    (void)trusted.load();
    AgentEngine engine(active, target.provider);
    engine.hooks().set_trust_store(&trusted);
    engine.apply_model_token_budget(target.hard_ctx_override, target.eff_ctx_override);
    if (!opts.trace_path.empty() && !engine.trace_exporter().enable_checked(opts.trace_path, err))
        return error(err);
    const auto result = run_goal(engine, store, goal, opts.mock_mode || is_loopback_endpoint_url(active.endpoint));
    const char* status = result.passed() ? "PASSED" :
        result.stop_reason == TurnStopReason::BudgetExceeded ? "BUDGET_EXCEEDED" : "FAILED";
    std::cout << "[goal] status=" << status << " stop_reason=" << turn_stop_reason_name(result.stop_reason)
              << " tokens=" << result.tokens << " usd=" << std::setprecision(10) << result.usd
              << (result.unknown_cost ? " cost=unknown" : "") << " wall_ms=" << result.wall_ms
              << " verify_attempts=" << result.verify_attempts;
    if (!result.reason.empty()) std::cout << " reason=" << result.reason;
    std::cout << '\n';
    return result.passed() ? 0 : 1;
}

int run_stats_subcommand(const CliOptions& opts) {
    const auto& args = opts.subargs;
    const bool comparison = opts.subcmd == "harness-compare";
    const bool draft = opts.subcmd == "skill";
    if (draft && (args.empty() || args.front() != "crystallize"))
        return error("Expected skill crystallize --name <slug>");
    std::map<std::string, std::string> values;
    bool json = false, mock = false;
    for (size_t i = draft ? 1 : 0; i < args.size(); ++i) {
        const auto& flag = args[i];
        if (flag == "--json" && !draft) json = true;
        else if (flag == "--mock" && comparison) mock = true;
        else if ((comparison && (flag == "--baseline" || flag == "--candidate" || flag == "--prompt")) ||
                 (draft && (flag == "--name" || flag == "--session" || flag == "--out")) ||
                 (!comparison && flag == "--db")) {
            if (++i == args.size() || args[i].empty() || args[i].starts_with("--") || values.contains(flag))
                return error("Expected one value for " + flag);
            values[flag] = args[i];
        } else return error("Unknown option " + flag);
    }
    if (comparison) return compare(values["--baseline"], values["--candidate"], values["--prompt"], mock, json);
    if (draft && !values.contains("--name")) return error("Expected --name <slug>");

    auto db_opts = opts;
    db_opts.db_path = values["--db"];
    storage::MakoStore store;
    std::string err;
    if (!store.open(resolve_session_db_path(db_opts, opts.workspace), &err)) return error(err);
    if (!draft) return stats(store, json);

    auto session = values["--session"];
    if (session.empty()) {
        if (db_opts.db_path.empty()) session = latest_workspace_session(store);
        else if (auto latest = store.list_sessions(1); !latest.empty()) session = latest.front().session_id;
    }
    if (session.empty()) return error("No session found. Specify --session <id>");
    const auto out = values.contains("--out") ? values["--out"] : ".mako/skills-drafts";
    auto result = crystallize_session_draft(store, session, values["--name"], out);
    if (!result.ok) return error(result.error);
    std::cout << "Draft saved for review at " << result.path.string() << '\n';
    return 0;
}

} // namespace wh::cli
