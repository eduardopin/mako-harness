#pragma once
// Internal TUI helper declarations shared between demo_mode.cpp and tui_wiring.cpp.

#include "cli_internal.hpp"
#include "harness/ledger.hpp"
#include "harness/provider.hpp"
#include "harness/spaces.hpp"
#include "tui/app.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace wh::cli {

std::vector<wh::tui::ExplorerEntry> scan_workspace_explorer(const std::string& workspace,
                                                            const wh::GitState& gs,
                                                            size_t max_entries = 160);

std::vector<wh::tui::SpaceView> build_space_views(const wh::SpaceManager& mgr);

int run_interactive_app(wh::tui::TuiApp& app, bool no_alt_screen);

// RAII live TUI controller (used by run_live_tui_mode and testable headlessly without TTY)
struct LiveTuiRuntime {
    struct Impl;
    std::unique_ptr<Impl> impl;

    LiveTuiRuntime(wh::tui::TuiApp& app,
                   const CliOptions& opts,
                   const wh::HarnessConfig& cfg,
                   wh::ProfileManager& profile_mgr,
                   wh::DiscoveryResult& disc,
                   const std::vector<SpaceLaunchSpec>& launch_spaces);
    ~LiveTuiRuntime();

    LiveTuiRuntime(const LiveTuiRuntime&)            = delete;
    LiveTuiRuntime& operator=(const LiveTuiRuntime&) = delete;

    void set_active_provider_for_test(std::shared_ptr<wh::LlmProvider> prov);
    bool is_turn_running() const;
    bool is_collie_running() const;
    std::string collie_bound_address() const;
    std::string active_pane_id() const;
};

} // namespace wh::cli
