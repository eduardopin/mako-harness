#include "harness/harness_compare.hpp"
#include "harness/agent_loop.hpp"

#include <algorithm>
#include <chrono>
#include <random>
#include <tuple>

namespace wh {
namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

struct Scratch {
    fs::path root;
    ~Scratch() {
        std::error_code ec;
        if (!root.empty()) fs::remove_all(root, ec);
    }

    bool create() {
        std::error_code ec;
        const auto tmp = fs::temp_directory_path(ec);
        if (ec) return false;
        std::random_device rand;
        for (int attempt = 0; attempt < 8; ++attempt) {
            auto dir = tmp / ("mako-compare-" + std::to_string(rand()));
            if (fs::create_directory(dir, ec)) {
                root = dir;
                return true;
            }
            if (ec) return false;
        }
        return false;
    }
};

HarnessRunMetrics run(HarnessConfig cfg, const std::string& prompt, const ProviderFactory& factory) {
    HarnessRunMetrics m;
    Scratch scratch;
    if (!factory || !scratch.create()) return m;
    auto provider = factory(cfg);
    if (!provider) return m;
    cfg.workspace_dir = scratch.root.string();
    cfg.harness_dir = ".harness";
    cfg.allowed_read_roots = {cfg.workspace_dir};
    cfg.resume_session_id.clear();
    cfg.execution_mode = AgentExecutionMode::Plan;
    cfg.safety_mode = SafetyMode::ReadOnly;
    cfg.security_mode = SecurityMode::SafeMode;
    AgentEngine engine(cfg, std::move(provider));
    engine.hooks().set_block_all_repo_hooks(true);
    engine.harness2().configure(cfg.workspace_dir, cfg.workspace_dir);
    if (!engine.memory().open(cfg.workspace_dir, (scratch.root / "global").string())) return m;

    const auto start = Clock::now();
    const auto result = engine.run_turn(prompt);
    m.wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    m.ok = result.ok;
    m.stop_reason = turn_stop_reason_name(result.stop_reason);
    m.rounds = static_cast<uint32_t>(result.round_usage.size());
    for (const auto& u : result.round_usage) {
        const auto cached = std::min(u.prompt_tokens, u.cached_tokens);
        m.cached_tokens += cached;
        m.uncached_tokens += static_cast<uint64_t>(u.prompt_tokens - cached) + u.completion_tokens;
    }
    const auto& alerts = result.mid_turn_supervisor_alerts;
    m.supervisor_alerts = static_cast<uint32_t>(alerts.size());
    if (!result.supervisor_alert.empty() && (alerts.empty() || result.supervisor_alert != alerts.back()))
        ++m.supervisor_alerts;
    return m;
}

auto rank(const HarnessRunMetrics& m) {
    return std::tuple{!m.ok, m.stop_reason != turn_stop_reason_name(TurnStopReason::Completed),
                      m.supervisor_alerts, m.uncached_tokens, m.rounds, m.cached_tokens};
}
} // namespace

HarnessCompareReport compare_harness_configs(const HarnessConfig& baseline, const HarnessConfig& candidate,
                                             const std::string& prompt, ProviderFactory factory) {
    HarnessCompareReport report;
    report.baseline = run(baseline, prompt, factory);
    report.candidate = run(candidate, prompt, factory);
    const auto a = rank(report.baseline), b = rank(report.candidate);
    if (a != b) report.winner = a < b ? "baseline" : "candidate";
    return report;
}
} // namespace wh
