#pragma once
// MAKO Harness v4 — Wave 7: Zero-Dependency Terminal TUI Dashboard (`mako dashboard`).
// Acts as both a first-class TUI command and automatic headless fallback for `mako-dash`.
// Zero external dependencies (pure C++20 + POSIX sockets/termios/poll + WarpGridTelemetryClient).

#include "warpgrid/telemetry_client.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace wh::cli {

struct DashboardOptions {
    std::string endpoint      = "http://127.0.0.1:38471";
    int         interval_ms   = 500;
    bool        once          = false;
    bool        plain         = false;
    int         width         = 80;
    int         height        = 24;
    std::string daemon_socket;
    std::string collie_socket;
};

// Default runtime socket paths ($XDG_RUNTIME_DIR or /run/user/<uid>).
std::string default_daemon_socket_path();
std::string default_collie_socket_path();

// Lightweight non-blocking AF_UNIX connect() probe (never hangs).
bool probe_unix_socket_online(const std::string& path, int timeout_ms = 120);

// True when both DISPLAY and WAYLAND_DISPLAY are unset or empty.
bool is_headless_env();

// Build web dashboard URL (<endpoint>/dashboard) and SSH port-forward hint.
std::string dashboard_web_url(const std::string& endpoint);
std::string ssh_tunnel_hint(const std::string& endpoint);

// Render a Unicode block sparkline (▁▂▃▄▅▆▇█) of up to max_samples values.
std::string render_sparkline(const std::vector<double>& tps_history, size_t max_samples = 48);

// Render a single high-density terminal dashboard frame (ANSI colors unless opts.plain=true).
std::string render_dashboard_frame(const wh::WarpGridSnapshot& snap,
                                   const wh::AdvisorActions& adv,
                                   const std::vector<double>& tps_history,
                                   const DashboardOptions& opts,
                                   bool daemon_online,
                                   bool collie_online,
                                   bool is_headless);

// Run the dashboard TUI (one-shot if opts.once, interactive poll loop otherwise).
int run_dashboard_tui(const DashboardOptions& opts);

// Parse `mako dashboard` / `mako dash` CLI args and invoke run_dashboard_tui().
int run_dashboard_subcommand(const char* argv0, const std::vector<std::string>& args);

// Print help text for `mako dashboard`.
void print_dashboard_help(const char* argv0);

} // namespace wh::cli
