#pragma once
// Deterministic zero-token Auto-Discovery Engine for accounts, CLIs, cloud APIs,
// local inference servers (WarpGrid/Ollama), MCP servers, Collie, and Git.
// Pure C++20, zero external dependencies, zero secret leakage.

#include "json.hpp"
#include "model_catalog.hpp"
#include "multimodal.hpp"
#include "platform.hpp"
#include "profiles.hpp"
#include "types.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace wh {

inline constexpr const char* kDefaultOllamaEndpoint =
    "http://127.0.0.1:11434/v1/chat/completions";
inline constexpr const char* kDefaultAIStudioEndpoint =
    kDefaultGoogleAIStudioEndpoint;

struct DiscoveryEnv {
    std::function<std::string(const std::string& var)>     get_env;
    std::function<std::string(const std::string& bin)>     find_bin;
    std::function<bool(const std::string& path)>           path_exists;
    std::function<std::string(const std::string& path)>    read_file;
    std::function<bool(const std::string& host, int port)> tcp_probe;
    std::string home_dir;
    std::string workspace_dir;
};

struct DiscoveryResult {
    std::vector<AccountProfile>   profiles;
    std::string                   recommended_default_id;
    uint32_t                      ready_count                 = 0;
    bool                          single_account_auto_default = false;
    std::string                   summary;
    std::vector<IntegrationEntry> integrations;
};

struct LiveWarpGridInfo {
    bool        online   = false;
    std::string host     = "127.0.0.1";
    int         port     = 38471;
    std::string endpoint = "http://127.0.0.1:38471";
    std::string model;
};

// Fast non-blocking local TCP probe bounded to <= timeout_ms (default 120ms).
bool fast_tcp_probe(const std::string& host, int port, int timeout_ms = 120);

DiscoveryEnv make_default_discovery_env(const std::string& workspace = "");

// Detects a live local WarpGrid instance across WARPGRID_ENDPOINT/WARPGRID_PORT,
// running warpgrid process --port flags (/proc), official default 38471, and legacy 18093/8080.
LiveWarpGridInfo discover_live_warpgrid(const DiscoveryEnv& env = make_default_discovery_env());

std::vector<IntegrationEntry> discover_integrations(
    const DiscoveryEnv& env = make_default_discovery_env(),
    bool collie_running = false,
    const std::string& collie_target = "");

DiscoveryResult run_auto_discovery(const DiscoveryEnv& env = make_default_discovery_env());

} // namespace wh
