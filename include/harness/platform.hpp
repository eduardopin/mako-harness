#pragma once
// Cross-platform OS abstraction layer for warp-harness (Linux, WSL, macOS, Windows).
// Pure C++20, zero external dependencies, zero UI/TTY dependencies.

#include "types.hpp"

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace wh {

PlatformKind classify_platform_from_proc_version(const std::string& proc_version);
PlatformKind detect_platform();

struct PlatformCapabilities {
    PlatformKind os               = PlatformKind::Linux;
    bool         has_unix_sockets = false;
    bool         has_vt_console   = false;
    bool         has_psi          = false;
    std::string  summary;
};

PlatformCapabilities query_platform_capabilities();

namespace platform_detail {

std::string strip_trailing_seps(const std::string& p);
std::string join_path(const std::string& base, const std::string& child);

} // namespace platform_detail

std::string home_directory();
std::string expand_user_path(const std::string& p);
std::string default_state_dir();
std::string default_collie_socket_path();
std::string find_executable_in_path(const std::string& name);
// Resolves absolute path to system `curl` from parent PATH (strictly outside CWD)
// or /usr/bin/curl / /bin/curl. NEVER honors relative paths or profile binary_path.
std::string resolve_system_curl_binary();

struct IsolatedProcessResult {
    int         exit_code    = -1;
    std::string stdout_data;
    std::string stderr_data;
    bool        timed_out    = false;
    bool        spawn_failed = false;
    std::string error;
};

IsolatedProcessResult run_process_isolated(
    const std::string& executable,
    const std::vector<std::string>& args,
    const std::string& cwd,
    const std::map<std::string, std::string>& env_overrides,
    const std::vector<std::string>& env_unset,
    const std::string& stdin_data,
    std::function<void(const std::string& line)> on_stdout_line = nullptr,
    int timeout_ms = 60000);

} // namespace wh
