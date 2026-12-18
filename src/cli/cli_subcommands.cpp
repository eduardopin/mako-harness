#include "cli_internal.hpp"

#include "harness/agent_loop.hpp"
#include "harness/cli_providers.hpp"
#include "harness/context_mode.hpp"
#include "harness/insights.hpp"
#include "harness/ledger.hpp"
#include "harness/machine_monitor.hpp"
#include "harness/memory.hpp"
#include "harness/model_catalog.hpp"
#include "harness/multimodal.hpp"
#include "harness/platform.hpp"
#include "harness/protocols.hpp"
#include "harness/sha256.hpp"
#include "harness/skills_agents.hpp"
#include "harness/spaces.hpp"
#include "storage/mako_store.hpp"
#include "warpgrid/telemetry_client.hpp"

#include <cstring>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>

namespace wh::cli {

void print_help(const char* argv0) {
    std::printf(
        "mako v4.4 (Cross-Platform C++20 Agentic IDE · Multimodal · Sovereign Memory · Open Protocols MCP/ACP)\n"
        "Platform: %s\n"
        "Usage: %s [subcommand | options]\n\n"
        "Subcommands (Open Protocols & Self-Configuration):\n"
        "  mcp                              Run internal MCP Server over stdio (JSON-RPC 2.0, self-config + memory)\n"
        "  acp                              Run Agent Client Protocol (ACP) stdio bridge for Zed/JetBrains/editors\n"
        "  config schema | show             Print mako JSON Schema or redacted current config JSON\n"
        "  memory list|search|add|consolidate  Inspect or update Sovereign 4-Layer Memory (Global + Project)\n"
        "  connect <url> [--name ID] [--api-key KEY]  Connect DGX Spark / vLLM / Ollama / OpenRouter & probe /v1/models\n"
        "  status-wg [--endpoint <url>]     Probe live WarpGrid telemetry (/status) + WarpGridAdvisor JSON\n"
        "  dashboard | dash [options]       Launch zero-dependency WarpGrid + MAKO terminal TUI dashboard\n"
        "  collie-serve [options]           Run headless always-on Collie durable-wire v1 agent server\n\n"
        "Modes:\n"
        "  (default)                        Launch interactive Visual Studio + Herdr Spaces 24-bit TUI\n"
        "  --setup                          Run deterministic auto-discovery and show connection setup guide\n"
        "  --models                         List supported model catalog (OpenRouter, DeepInfra, Frontier, Local)\n"
        "  --skills                         List discovered AGENTS.md / CLAUDE.md and progressive SKILL.md index\n"
        "  --map                            Print ultra-compact semantic Repo Map of workspace (<1.5K tokens)\n"
        "  --mcp                            List active MCP servers and integrations\n"
        "  --list-profiles                  List configured & auto-discovered subscription profiles\n"
        "  --insights                       Run AgentCenter top-4 diagnostics + guarded briefing and exit\n"
        "  --warpgrid-status                Probe live WarpGrid /status + Advisor actions and exit\n"
        "  --demo                           Launch TUI pre-populated with multi-Space showcase state\n"
        "  --snapshot                       Render one frame to stdout and exit (great for preview/CI)\n"
        "  --prompt <text>                  Headless CLI mode: run one agent turn and print response + Cockpit\n\n"
        "Session, Daemon, Security & Terminal:\n"
        "  --resume [id]                    Resume latest (default: last) or specific SQLite session from MakoStore\n"
        "  --db <path>                      SQLite session database path (default: $XDG_STATE_HOME/mako/mako.db)\n"
        "  --auto-approve, --yolo           Auto-approve workspace edits & shell commands in headless/agent runs\n"
        "  --daemon-socket <path>           Connect TUI to mako-daemon AF_UNIX socket\n"
        "  --attach                         Attach to default mako-daemon session ($XDG_RUNTIME_DIR/mako/daemon.sock)\n"
        "  --restricted                     Run with restricted security mode badge & guarded execution\n"
        "  --safe-mode                      Run in safe mode (read-only/guarded security indicator)\n"
        "  --no-sandbox                     WARNING: disable default Landlock + Seccomp-BPF child confinement\n"
        "  --no-alt-screen                  Keep terminal scrollback (disable DEC 1049 alternate screen)\n"
        "  --warpgrid-ctrl <sock>           Optional WarpGrid AF_UNIX control socket (0600 verified)\n\n"
        "Spaces, Profiles & Observability:\n"
        "  --workspace <dir>                Primary project Space directory (default: .)\n"
        "  --space <dir>[:<profile>]        Add another project Space, optionally bound to a profile (repeatable)\n"
        "  --profile <id>                   Select active subscription profile (or default for all spaces)\n"
        "  --trace <jsonl_path>             Enable opt-in OpenTelemetry/Langfuse JSONL span export (0 idle cost)\n"
        "  --briefing-llm <loopback_url>    Optional loopback SLM URL (127.0.0.1/localhost) for --insights\n"
        "  --cockpit-dock <pos>             Cockpit dock: left-bottom (default) | right | bottom | hidden\n"
        "  --split                          Start in SplitVertical two-pane mode\n"
        "  --theme <name>                   UI theme: dark+ | monokai | solarized | high-contrast\n\n"
        "Collie Remote Access (durable-wire v1):\n"
        "  --collie                         Force-enable Collie durable-wire v1 Unix socket server\n"
        "  --no-collie                      Disable Collie durable-wire v1 auto-detection\n"
        "  --collie-socket <path>           Serve Collie durable-wire v1 over private Unix socket (0700/0600)\n"
        "  --collie-http <host:port>        Serve Collie over loopback HTTP (requires --collie-token)\n"
        "  --collie-token <secret>          Bearer token for --collie-http\n\n"
        "Model & Engine:\n"
        "  --config <path>                  Load warp-harness.toml (default: ./warp-harness.toml if present)\n"
        "  --endpoint <url>                 WarpGrid / OpenAI-compatible base URL (default: http://127.0.0.1:8080)\n"
        "  --api-key <key>                  Explicit API key override for HTTP provider requests\n"
        "  --model <name>                   Model name (auto-tunes context budget from catalog)\n"
        "  --gguf <path>                    Optional local GGUF file for exact client-side token counting\n"
        "  --hard-ctx <N>                   Override hard physical KV context limit\n"
        "  --effective-ctx <N>              Override SLM/cost optimal quality context limit\n"
        "  --max-tool-rounds <N>            Max tool-calling rounds per turn (1..200, default: 32)\n"
        "  --mock                           Use offline deterministic MockProvider (no server needed)\n"
        "  --width <N> --height <N>         Frame dimensions for --snapshot (default: 120x36)\n"
        "  --plain                          With --snapshot, print plain UTF-8 text without ANSI escape codes\n"
        "  -h, --help                       Show this help\n",
        wh::platform_kind_name(wh::detect_platform()), argv0);
}

bool parse_dock_arg(const std::string& s, wh::CockpitDock& out) {
    if (s == "left-bottom" || s == "left_bottom" || s == "left") { out = wh::CockpitDock::LeftBottom; return true; }
    if (s == "right")  { out = wh::CockpitDock::Right;  return true; }
    if (s == "bottom") { out = wh::CockpitDock::Bottom; return true; }
    if (s == "hidden" || s == "off") { out = wh::CockpitDock::Hidden; return true; }
    return false;
}

bool parse_host_port(const std::string& spec, std::string& host, int& port) {
    auto colon = spec.rfind(':');
    if (colon == std::string::npos || colon + 1 >= spec.size()) return false;
    host = spec.substr(0, colon);
    if (host.empty()) host = "127.0.0.1";
    try {
        port = std::stoi(spec.substr(colon + 1));
    } catch (...) {
        return false;
    }
    return port >= 0 && port <= 65535;
}

std::pair<std::string, std::string> parse_space_spec(const std::string& spec) {
    size_t colon = spec.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= spec.size()) {
        return {spec, ""};
    }
    if (colon == 1 && std::isalpha(static_cast<unsigned char>(spec[0]))) {
        return {spec, ""};
    }
    std::string dir = spec.substr(0, colon);
    std::string prof = spec.substr(colon + 1);
    if (prof.find('/') != std::string::npos || prof.find('\\') != std::string::npos) {
        return {spec, ""};
    }
    return {dir, prof};
}

std::string make_server_slug(const std::string& raw_url) {
    std::string low = raw_url;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (low.find("spark") != std::string::npos || low.find("dgx") != std::string::npos) return "dgx-spark";
    if (low.find("openrouter") != std::string::npos) return "nuvem-openrouter";
    if (low.find("deepinfra") != std::string::npos)  return "nuvem-deepinfra";
    if (low.find("11434") != std::string::npos)      return "local-ollama";
    std::string slug = "srv-";
    std::string host = raw_url;
    size_t sp = host.find("://");
    if (sp != std::string::npos) host = host.substr(sp + 3);
    size_t sl = host.find('/');
    if (sl != std::string::npos) host = host.substr(0, sl);
    for (char c : host) {
        if (std::isalnum(static_cast<unsigned char>(c))) slug.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        else if (c == '.' || c == ':' || c == '-') slug.push_back('-');
    }
    while (!slug.empty() && slug.back() == '-') slug.pop_back();
    return slug.size() <= 4 ? "srv-custom" : slug;
}

std::string space_display_name(const std::string& dir) {
    std::error_code ec;
    auto abs = std::filesystem::weakly_canonical(std::filesystem::path(dir), ec);
    if (ec || abs.empty()) abs = std::filesystem::absolute(std::filesystem::path(dir), ec);
    std::string fn = abs.filename().string();
    if (fn.empty() || fn == ".") fn = abs.parent_path().filename().string();
    return fn.empty() ? "workspace" : fn;
}

bool save_layout_preserving_toml(const std::string& toml_path,
                                 const std::string& theme,
                                 const wh::LayoutConfig& layout) {
    std::string preserved;
    {
        std::ifstream in(toml_path);
        if (in) {
            std::string line, section;
            while (std::getline(in, line)) {
                std::string t = wh::trim_ws(wh::strip_toml_comment(line));
                if (!t.empty() && t.front() == '[' && t.back() == ']') {
                    section = wh::trim_ws(t.substr(1, t.size() - 2));
                }
                if (section == "ui" || section == "layout") continue;
                preserved += line;
                preserved.push_back('\n');
            }
        }
    }
    while (!preserved.empty() && preserved.back() == '\n') preserved.pop_back();

    std::ofstream out(toml_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    if (!preserved.empty()) {
        out << preserved << "\n\n";
    }
    out << wh::serialize_layout_toml(theme, layout);
    return static_cast<bool>(out);
}

bool save_default_profile_preserving_toml(const std::string& toml_path,
                                          const wh::AccountProfile& prof) {
    if (toml_path.empty() || prof.id.empty()) return false;
    auto escape_toml = [](const std::string& s) {
        std::string r;
        r.reserve(s.size() + 4);
        for (char c : s) {
            if (c == '\\' || c == '"') r.push_back('\\');
            if (c == '\r' || c == '\n') continue;
            r.push_back(c);
        }
        return r;
    };

    std::vector<std::string> lines;
    {
        std::ifstream in(toml_path);
        if (!in) return false;
        std::string line;
        while (std::getline(in, line)) lines.push_back(line);
    }

    const std::string q_id       = "\"" + escape_toml(prof.id) + "\"";
    const std::string q_provider = "\"" + escape_toml(wh::profile_kind_name(prof.kind)) + "\"";
    const std::string q_endpoint = "\"" + escape_toml(prof.endpoint) + "\"";
    const std::string q_model    = "\"" + escape_toml(prof.model) + "\"";

    std::string section;
    bool saw_profiles_default = false;
    bool saw_model_provider   = false;
    bool saw_model_endpoint   = false;
    bool saw_model_name       = false;
    bool saw_profiles_section = false;

    for (auto& line : lines) {
        std::string t = wh::trim_ws(wh::strip_toml_comment(line));
        if (!t.empty() && t.front() == '[' && t.back() == ']') {
            section = wh::trim_ws(t.substr(1, t.size() - 2));
            if (section == "profiles") saw_profiles_section = true;
            continue;
        }
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string k = wh::trim_ws(t.substr(0, eq));

        if (section == "profiles" && k == "default") {
            line = "default = " + q_id;
            saw_profiles_default = true;
        } else if (section == "model") {
            if (k == "provider") {
                line = "provider = " + q_provider;
                saw_model_provider = true;
            } else if (k == "endpoint" && !prof.endpoint.empty()) {
                line = "endpoint = " + q_endpoint;
                saw_model_endpoint = true;
            } else if (k == "name" && !prof.model.empty()) {
                line = "name = " + q_model;
                saw_model_name = true;
            }
        } else if (section.rfind("spaces.", 0) == 0 && k == "profile") {
            line = "profile = " + q_id;
        }
    }

    if (!saw_profiles_default) {
        if (!saw_profiles_section) {
            lines.emplace_back("");
            lines.emplace_back("[profiles]");
        }
        lines.push_back("default = " + q_id);
    }
    (void)saw_model_provider;
    (void)saw_model_endpoint;
    (void)saw_model_name;

    const std::string tmp_path = toml_path + ".tmp." + std::to_string(static_cast<unsigned long>(::getpid()));
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        for (const auto& l : lines) out << l << "\n";
        out.flush();
        if (!out) {
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp_path, toml_path, ec);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        return false;
    }
    return true;
}

int64_t steady_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string format_security_mode_badge(const CliOptions& opts) {
    if (opts.restricted_mode && opts.safe_mode) return "[SECURITY: RESTRICTED+SAFE-MODE]";
    if (opts.restricted_mode) return "[SECURITY: RESTRICTED]";
    if (opts.safe_mode) return "[SECURITY: SAFE-MODE]";
    return {};
}

std::string format_git_remote_url(const std::string& raw_url) {
    std::string u = wh::trim_ws(raw_url);
    if (u.empty()) return "(local-only)";
    while (!u.empty() && u.back() == '/') u.pop_back();
    if (u.size() > 4 && u.compare(u.size() - 4, 4, ".git") == 0) {
        u.erase(u.size() - 4);
    }
    while (!u.empty() && u.back() == '/') u.pop_back();

    const size_t scheme_pos = u.find("://");
    if (scheme_pos != std::string::npos) {
        u = u.substr(scheme_pos + 3);
        const size_t slash_pos = u.find('/');
        const size_t at_pos    = u.find('@');
        if (at_pos != std::string::npos && (slash_pos == std::string::npos || at_pos < slash_pos)) {
            u = u.substr(at_pos + 1);
        }
    } else {
        // SCP-style git@github.com:org/repo
        const size_t at_pos    = u.find('@');
        const size_t colon_pos = u.find(':');
        if (at_pos != std::string::npos && colon_pos != std::string::npos && at_pos < colon_pos) {
            u = u.substr(at_pos + 1);
            const size_t c2 = u.find(':');
            if (c2 != std::string::npos) u[c2] = '/';
        }
    }
    while (!u.empty() && u.back() == '/') u.pop_back();
    return u.empty() ? "(local-only)" : u;
}

std::string detect_git_remote_label(const std::string& dir) {
    if (dir.empty()) return "(sem git)";
    auto gs = wh::GroundTruthLedger::probe_git_state(dir);
    if (!gs.is_git_repo) return "(sem git)";
    auto res = wh::run_process_isolated("git", {"remote", "get-url", "origin"}, dir, {}, {}, "", nullptr, 2000);
    if (res.exit_code != 0) return "(local-only)";
    std::string url = wh::trim_ws(res.stdout_data);
    if (url.empty()) return "(local-only)";
    return format_git_remote_url(url);
}

bool is_loopback_endpoint_url(const std::string& endpoint) {
    std::string low = wh::trim_ws(endpoint);
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    size_t scheme_end = std::string::npos;
    if (low.rfind("http://", 0) == 0)       scheme_end = 7;
    else if (low.rfind("https://", 0) == 0) scheme_end = 8;
    else return false;

    size_t auth_end = low.find_first_of("/?#", scheme_end);
    std::string auth = (auth_end == std::string::npos)
                           ? low.substr(scheme_end)
                           : low.substr(scheme_end, auth_end - scheme_end);
    size_t at = auth.rfind('@');
    if (at != std::string::npos) auth = auth.substr(at + 1);
    if (auth.empty()) return false;

    if (auth.front() == '[') {
        size_t rb = auth.find(']');
        if (rb == std::string::npos) return false;
        std::string v6 = auth.substr(0, rb + 1);
        return v6 == "[::1]" && (rb + 1 == auth.size() || auth[rb + 1] == ':');
    }
    size_t colon = auth.find(':');
    std::string host = (colon == std::string::npos) ? auth : auth.substr(0, colon);
    return host == "127.0.0.1" || host == "localhost" || host == "0.0.0.0";
}

bool is_known_cloud_model_name(const std::string& model) {
    std::string low = wh::trim_ws(model);
    if (low.empty()) return false;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    // Local file/quant/alias indicators always stay local.
    auto ends_with = [&](const char* suf) {
        std::string s(suf);
        return low.size() >= s.size() && low.compare(low.size() - s.size(), s.size(), s) == 0;
    };
    if (low.front() == '/' || low.rfind("./", 0) == 0 || low.rfind("~/", 0) == 0 ||
        ends_with(".gguf") || ends_with(".bin") || ends_with(".safetensors") ||
        low.find("gguf") != std::string::npos || low.rfind("local-", 0) == 0 ||
        low.find("-local") != std::string::npos) {
        return false;
    }

    static const char* kCloudPrefixes[] = {
        "anthropic/", "google/", "openai/", "deepseek/", "deepseek-ai/",
        "meta-llama/", "x-ai/", "mistralai/", "moonshotai/", "z-ai/", "zai-org/",
        "cohere/", "perplexity/", "nvidia/",
        "claude-", "gemini-", "gpt-", "chatgpt-", "o1-", "o3-", "o4-"
    };
    for (const char* pfx : kCloudPrefixes) {
        if (low.rfind(pfx, 0) == 0) return true;
    }
    if (low == "o1" || low == "o3" || low == "o4") return true;

    // Exact match against built-in cloud catalog entries (e.g. Qwen/Qwen3-Coder-480B).
    for (const auto& entry : wh::builtin_model_catalog()) {
        if (entry.provider_hint == "local") continue;
        std::string elow = entry.id;
        for (char& c : elow) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (elow == low) return true;
    }
    return false;
}

std::string resolve_profile_alias(const wh::ProfileManager& profile_mgr, const std::string& raw_profile) {
    if (raw_profile.empty()) return {};
    if (profile_mgr.get(raw_profile) != nullptr) return raw_profile;
    std::string low = raw_profile;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (profile_mgr.get(low) != nullptr) return low;
    const std::string nuvem = "nuvem-" + low;
    if (profile_mgr.get(nuvem) != nullptr) return nuvem;
    if (low == "gemini" && profile_mgr.get("nuvem-aistudio") != nullptr) return "nuvem-aistudio";
    if (low == "local" && profile_mgr.get("local-warpgrid") != nullptr) return "local-warpgrid";
    return {};
}

bool is_local_warpgrid_endpoint(const std::string& endpoint, wh::ProfileKind kind) {
    if (kind == wh::ProfileKind::ClaudeCli || kind == wh::ProfileKind::CodexCli ||
        kind == wh::ProfileKind::AgyCli || kind == wh::ProfileKind::OpenRouter ||
        kind == wh::ProfileKind::DeepInfra || kind == wh::ProfileKind::GoogleAIStudio ||
        kind == wh::ProfileKind::Mock) {
        return false;
    }
    if (kind == wh::ProfileKind::WarpGrid) return true;
    return is_loopback_endpoint_url(endpoint);
}

TomlExplicitFields load_cli_config_toml(const std::string& path, wh::HarnessConfig& cfg, bool from_repo) {
    TomlExplicitFields fields;
    cfg = wh::load_harness_config_file(path, from_repo);

    std::ifstream in(path);
    if (!in) return fields;

    bool saw_name_key = false;
    std::string line, section;
    while (std::getline(in, line)) {
        line = wh::trim_ws(wh::strip_toml_comment(line));
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            section = wh::trim_ws(line.substr(1, line.size() - 2));
            if (section == "profiles" || section.rfind("profiles.", 0) == 0) {
                fields.has_profiles = true;
            }
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = wh::trim_ws(line.substr(0, eq));
        const std::string s = wh::unquote_toml(wh::trim_ws(line.substr(eq + 1)));

        auto parse_u32 = [&](uint32_t def) -> uint32_t {
            try { return static_cast<uint32_t>(std::stoul(s)); } catch (...) { return def; }
        };

        if (section.empty() || section == "model") {
            if (k == "endpoint" && !s.empty()) {
                if (!from_repo || is_loopback_endpoint_url(s)) {
                    fields.has_endpoint = true;
                    if (section.empty()) cfg.endpoint = s;
                }
            } else if (k == "name" && !s.empty()) {
                fields.has_model = true;
                saw_name_key = true;
                if (section.empty()) cfg.model_name = s;
            } else if (k == "model" && !s.empty()) {
                fields.has_model = true;
                fields.model_alias = s;
            } else if (k == "ctx_hard_limit") {
                fields.has_ctx_hard_limit = true;
                if (section.empty()) {
                    cfg.ctx_hard_limit = parse_u32(cfg.ctx_hard_limit);
                    cfg.ctx_hard_limit_explicit = true;
                }
            } else if (k == "ctx_effective_limit") {
                fields.has_ctx_eff_limit = true;
                if (section.empty()) cfg.ctx_effective_limit = parse_u32(cfg.ctx_effective_limit);
            } else if (k == "max_output_tokens" && section.empty()) {
                cfg.max_output_tokens = parse_u32(cfg.max_output_tokens);
                cfg.max_output_tokens_explicit = true;
            } else if (k == "max_tool_rounds" && section.empty()) {
                int raw = 32;
                try { raw = std::stoi(s); } catch (...) { raw = 32; }
                cfg.max_tool_rounds = std::clamp(raw, 1, 200);
            } else if (k == "provider" && section.empty() && !s.empty()) {
                cfg.provider = s;
            } else if (k == "api_key" && section.empty()) {
                if (!from_repo) cfg.api_key = s;
            }
        }
    }

    if (!saw_name_key && !fields.model_alias.empty()) {
        cfg.model_name = fields.model_alias;
    }
    if (cfg.ctx_effective_limit > cfg.ctx_hard_limit) {
        cfg.ctx_effective_limit = cfg.ctx_hard_limit;
    }
    if (cfg.smol_endpoint.empty()) {
        cfg.smol_endpoint = cfg.endpoint;
    }
    return fields;
}

ResolvedCliTarget resolve_cli_execution_target(const CliOptions& opts,
                                               const wh::HarnessConfig& base_cfg,
                                               const wh::ProfileManager& profile_mgr,
                                               const std::string& model_override) {
    ResolvedCliTarget out;
    out.cfg = base_cfg;

    const bool explicit_profile  = opts.explicit_profile || !opts.profile_arg.empty();
    const bool explicit_endpoint = opts.explicit_endpoint || !opts.endpoint.empty();
    const bool explicit_model    = opts.explicit_model || !opts.model_name.empty();
    const bool explicit_local_model =
        explicit_model && !explicit_profile && !explicit_endpoint && !opts.explicit_config &&
        !is_known_cloud_model_name(opts.model_name);

    auto is_cloud_profile = [](const wh::AccountProfile& p) -> bool {
        if (p.kind == wh::ProfileKind::OpenRouter ||
            p.kind == wh::ProfileKind::DeepInfra ||
            p.kind == wh::ProfileKind::GoogleAIStudio ||
            wh::is_anthropic_native_profile(p) ||
            wh::is_openai_responses_native_profile(p) ||
            wh::is_vertex_gemini_native_profile(p)) {
            return true;
        }
        return !p.endpoint.empty() && !is_loopback_endpoint_url(p.endpoint);
    };

    auto make_direct_provider = [&](const wh::HarnessConfig& c) -> std::shared_ptr<wh::LlmProvider> {
        if (opts.mock_mode || c.provider == "mock") {
            return nullptr;
        }
        if (c.provider == "warpgrid") {
            return std::make_shared<wh::WarpGridProvider>();
        }
        return std::make_shared<wh::OpenAICompatProvider>();
    };

    auto apply_profile_with_overrides = [&](const wh::AccountProfile& prof) {
        wh::AccountProfile eff_prof = prof;
        const bool strip_cloud_secret =
            explicit_endpoint && !opts.endpoint.empty() &&
            is_loopback_endpoint_url(opts.endpoint) &&
            !opts.explicit_api_key &&
            is_cloud_profile(prof);

        if (explicit_model && !opts.model_name.empty()) {
            eff_prof.model = opts.model_name;
        }
        if (!model_override.empty()) {
            eff_prof.model = model_override;
        }
        if (explicit_endpoint && !opts.endpoint.empty()) {
            eff_prof.endpoint = opts.endpoint;
        }
        if (strip_cloud_secret) {
            eff_prof.api_key.clear();
            eff_prof.api_key_env.clear();
            eff_prof.env_overrides.erase("OPENROUTER_API_KEY");
            eff_prof.env_overrides.erase("DEEPINFRA_API_KEY");
            eff_prof.env_overrides.erase("GEMINI_API_KEY");
            eff_prof.env_overrides.erase("GOOGLE_API_KEY");
            eff_prof.env_overrides.erase("ANTHROPIC_API_KEY");
            eff_prof.env_overrides.erase("OPENAI_API_KEY");
        } else if (opts.explicit_api_key) {
            eff_prof.api_key = opts.api_key;
            eff_prof.api_key_env.clear();
        }
        if (opts.explicit_hard_ctx && opts.hard_ctx > 0) {
            eff_prof.ctx_hard_limit = opts.hard_ctx;
        }
        if (opts.explicit_eff_ctx && opts.eff_ctx > 0) {
            eff_prof.ctx_effective_limit = opts.eff_ctx;
        }

        out.cfg = wh::apply_profile_to_config(base_cfg, eff_prof);
        if (strip_cloud_secret) {
            // H10: NEVER leak a cloud API key from env (e.g. OPENROUTER_API_KEY) to a loopback --endpoint!
            out.cfg.api_key.clear();
        } else if (opts.explicit_api_key) {
            out.cfg.api_key = opts.api_key;
        }
        if (explicit_model && !opts.model_name.empty()) {
            out.cfg.model_name = opts.model_name;
        }
        if (!model_override.empty()) {
            out.cfg.model_name = model_override;
        }
        if (explicit_endpoint && !opts.endpoint.empty()) {
            out.cfg.endpoint = opts.endpoint;
            out.cfg.smol_endpoint = opts.endpoint;
        }
        if (!opts.mock_mode) {
            if (strip_cloud_secret) {
                // Use OpenAICompatProvider directly so cloud providers don't re-read env keys.
                out.provider = std::make_shared<wh::OpenAICompatProvider>();
            } else {
                out.provider = wh::create_provider_for_profile(eff_prof);
            }
        }
        out.profile_id        = eff_prof.id;
        out.profile_label     = eff_prof.label;
        out.used_profile      = true;
        out.hard_ctx_override = (opts.explicit_hard_ctx && opts.hard_ctx > 0)
                                    ? opts.hard_ctx
                                    : eff_prof.ctx_hard_limit;
        out.eff_ctx_override  = (opts.explicit_eff_ctx && opts.eff_ctx > 0)
                                    ? opts.eff_ctx
                                    : eff_prof.ctx_effective_limit;
    };

    if (explicit_profile) {
        const std::string resolved_pid = resolve_profile_alias(profile_mgr, opts.profile_arg);
        if (const auto* prof = resolved_pid.empty() ? nullptr : profile_mgr.get(resolved_pid)) {
            apply_profile_with_overrides(*prof);
        } else {
            out.provider = make_direct_provider(out.cfg);
            out.hard_ctx_override = opts.hard_ctx;
            out.eff_ctx_override  = opts.eff_ctx;
        }
    } else if (explicit_endpoint || opts.explicit_config || explicit_local_model) {
        // Rule 1 + H10: Explicit --config, --endpoint, or non-cloud --model MUST NEVER be hijacked to cloud.
        const wh::AccountProfile* cfg_prof = nullptr;
        if (opts.explicit_config && !explicit_endpoint && !base_cfg.profiles.empty()) {
            const std::string target_id = !base_cfg.default_profile_id.empty()
                                              ? base_cfg.default_profile_id
                                              : base_cfg.profiles.front().id;
            for (const auto& p : base_cfg.profiles) {
                if (p.id == target_id) {
                    cfg_prof = &p;
                    break;
                }
            }
        }
        if (cfg_prof) {
            apply_profile_with_overrides(*cfg_prof);
            if (out.hard_ctx_override == 0 && (opts.toml_has_hard_ctx || opts.explicit_config) &&
                out.cfg.ctx_hard_limit > 0) {
                out.hard_ctx_override = out.cfg.ctx_hard_limit;
            }
            if (out.eff_ctx_override == 0 && opts.toml_has_eff_ctx && out.cfg.ctx_effective_limit > 0) {
                out.eff_ctx_override = out.cfg.ctx_effective_limit;
            }
        } else {
            out.cfg = base_cfg;
            if (explicit_endpoint && !opts.endpoint.empty()) {
                out.cfg.endpoint = opts.endpoint;
                out.cfg.smol_endpoint = opts.endpoint;
                if (is_loopback_endpoint_url(opts.endpoint) && !opts.explicit_api_key && !opts.explicit_config) {
                    out.cfg.api_key.clear();
                }
                if (out.cfg.provider.empty() ||
                    (out.cfg.provider != "openai" && out.cfg.provider != "openai-compat" &&
                     out.cfg.provider != "mock")) {
                    out.cfg.provider = "warpgrid";
                }
            }
            if (opts.explicit_api_key) {
                out.cfg.api_key = opts.api_key;
            }
            if (explicit_model && !opts.model_name.empty()) {
                out.cfg.model_name = opts.model_name;
            }
            if (!model_override.empty()) {
                out.cfg.model_name = model_override;
            }
            out.provider      = make_direct_provider(out.cfg);
            out.profile_id    = explicit_endpoint ? "warpgrid-cli"
                                                  : (explicit_local_model ? "local-model" : "config-local");
            out.profile_label = (out.cfg.provider == "warpgrid" ? "WarpGrid (" : "Local (") + out.cfg.endpoint + ")";
            out.used_profile  = false;
            if (opts.explicit_hard_ctx && opts.hard_ctx > 0) {
                out.hard_ctx_override = opts.hard_ctx;
            } else if ((opts.toml_has_hard_ctx || opts.explicit_config) && out.cfg.ctx_hard_limit > 0) {
                out.hard_ctx_override = out.cfg.ctx_hard_limit;
            } else {
                out.hard_ctx_override = opts.hard_ctx;
            }
            if (opts.explicit_eff_ctx && opts.eff_ctx > 0) {
                out.eff_ctx_override = opts.eff_ctx;
            } else if (opts.toml_has_eff_ctx && out.cfg.ctx_effective_limit > 0) {
                out.eff_ctx_override = out.cfg.ctx_effective_limit;
            } else {
                out.eff_ctx_override = opts.eff_ctx;
            }
        }
    } else {
        const auto* prof = profile_mgr.get(profile_mgr.default_profile_id());
        if (prof) {
            apply_profile_with_overrides(*prof);
            if (out.hard_ctx_override == 0 && opts.hard_ctx > 0) {
                out.hard_ctx_override = opts.hard_ctx;
            }
            if (out.eff_ctx_override == 0 && opts.eff_ctx > 0) {
                out.eff_ctx_override = opts.eff_ctx;
            }
        } else {
            if (explicit_model && !opts.model_name.empty()) out.cfg.model_name = opts.model_name;
            if (!model_override.empty()) out.cfg.model_name = model_override;
            out.provider = make_direct_provider(out.cfg);
            out.hard_ctx_override = opts.hard_ctx;
            out.eff_ctx_override  = opts.eff_ctx;
        }
    }

    if (opts.explicit_max_tool_rounds && opts.max_tool_rounds > 0) {
        out.cfg.max_tool_rounds = std::clamp(opts.max_tool_rounds, 1, 200);
    }

    if (opts.no_sandbox) {
        out.cfg.sandbox_enabled = false;
    }

    if (opts.safe_mode) {
        out.cfg.security_mode  = wh::SecurityMode::SafeMode;
        out.cfg.execution_mode = wh::AgentExecutionMode::Manual;
    } else if (opts.restricted_mode) {
        out.cfg.security_mode  = wh::SecurityMode::Restricted;
        out.cfg.execution_mode = wh::AgentExecutionMode::Plan;
    } else if (opts.auto_approve) {
        out.cfg.safety_mode    = wh::SafetyMode::AutoWorktree;
        out.cfg.execution_mode = wh::AgentExecutionMode::Auto;
    }

    if (out.hard_ctx_override > 0) {
        out.cfg.ctx_hard_limit = out.hard_ctx_override;
        if (out.cfg.ctx_effective_limit > out.cfg.ctx_hard_limit) {
            out.cfg.ctx_effective_limit = out.cfg.ctx_hard_limit;
        }
    }
    if (out.eff_ctx_override > 0) {
        out.cfg.ctx_effective_limit = std::min(out.eff_ctx_override, out.cfg.ctx_hard_limit);
    }
    if (out.cfg.smol_endpoint.empty() || explicit_endpoint) {
        out.cfg.smol_endpoint = out.cfg.endpoint;
    }
    return out;
}

namespace {

std::vector<std::string> split_ws_tokens(const std::string& s) {
    std::vector<std::string> toks;
    std::istringstream iss(s);
    std::string tok;
    while (iss >> tok) toks.push_back(tok);
    return toks;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string cmd_basename(const std::string& tok) {
    size_t sl = tok.rfind('/');
    return (sl == std::string::npos) ? tok : tok.substr(sl + 1);
}

// Splits on every operator that starts another command, including a single '&', subshells and
// command substitution. It ignores quoting on purpose: `bash -c 'a; rm b'` must yield `rm b` too.
std::vector<std::string> split_shell_segments(const std::string& cmd) {
    std::vector<std::string> segs;
    std::string cur;
    auto flush = [&]() {
        std::string t = wh::trim_ws(cur);
        if (!t.empty()) segs.push_back(std::move(t));
        cur.clear();
    };
    for (size_t i = 0; i < cmd.size(); ++i) {
        const char c = cmd[i];
        const bool dup_fd = c == '&' && i > 0 && (cmd[i - 1] == '>' || cmd[i - 1] == '<');  // 2>&1
        if (dup_fd) {
            cur.push_back(c);
        } else if (c == ';' || c == '\n' || c == '\r' || c == '|' || c == '&' || c == '(' || c == ')' || c == '`') {
            flush();
        } else {
            cur.push_back(c);
        }
    }
    flush();
    return segs;
}

template <size_t N>
bool is_one_of(const std::string& s, const char* const (&list)[N]) {
    for (const char* item : list) {
        if (s == item) return true;
    }
    return false;
}

// `'rm'`, `"rm"` and `\rm` all run rm.
std::string strip_shell_quoting(const std::string& tok) {
    std::string out;
    for (char c : tok) {
        if (c != '\'' && c != '"' && c != '\\') out.push_back(c);
    }
    return out;
}

std::vector<std::string> unquoted_tokens(const std::string& s) {
    std::vector<std::string> toks;
    for (const auto& raw : split_ws_tokens(s)) {
        std::string t = strip_shell_quoting(raw);
        if (!t.empty()) toks.push_back(std::move(t));
    }
    return toks;
}

// Index of the command word, after leading assignments (A=1) and redirections (2>/dev/null, > log).
size_t command_word_index(const std::vector<std::string>& toks) {
    size_t i = 0;
    while (i < toks.size()) {
        const std::string& t = toks[i];
        const size_t redir = t.find_first_not_of("0123456789");
        if (redir != std::string::npos && (t[redir] == '>' || t[redir] == '<')) {
            const bool operand_next = t.back() == '>' || t.back() == '<' || t.back() == '&';  // `2>& 1`
            i += operand_next ? 2 : 1;
        } else if (t.find('=') != std::string::npos && t[0] != '-') {
            ++i;
        } else {
            break;
        }
    }
    return i;
}

// Commands and shell keywords whose arguments are, or contain, another command.
bool runs_another_command(const std::string& w0) {
    static constexpr const char* kWrappers[] = {
        "env", "sh", "bash", "dash", "zsh", "ksh", "fish", "eval", "exec", "command", "builtin",
        "nohup", "setsid", "nice", "ionice", "chrt", "taskset", "timeout", "time", "stdbuf", "xargs",
        "parallel", "watch", "flock", "busybox", "toybox", "chroot", "unshare", "nsenter", "strace",
        "script", "ssh", "then", "do", "else", "elif", "if", "while", "until", "!", "{"
    };
    return is_one_of(w0, kWrappers);
}

// Judges the command that starts at toks[idx]; it does not look inside wrappers.
bool is_destructive_at(const std::vector<std::string>& toks, size_t idx) {
    static constexpr const char* kAlwaysDestructive[] = {
        "rm", "rmdir", "mv", "chmod", "chown", "chgrp", "dd", "mkfs", "fdisk",
        "parted", "shred", "truncate", "kill", "pkill", "killall", "sudo", "su",
        "doas", "reboot", "shutdown", "halt", "poweroff", "systemctl"
    };
    const std::string word = toks[idx].substr(0, toks[idx].find_first_of("<>"));  // `rm>log x`
    const std::string w0 = to_lower_ascii(cmd_basename(word));
    if (is_one_of(w0, kAlwaysDestructive)) return true;

    if (w0 == "git") {
        // Skip git's global options: `git -C dir reset --hard` is still a reset.
        size_t s = idx + 1;
        while (s < toks.size() && toks[s][0] == '-') {
            const bool takes_value = toks[s] == "-C" || toks[s] == "-c" || toks[s] == "--git-dir" ||
                                     toks[s] == "--work-tree" || toks[s] == "--namespace";
            s += takes_value ? 2 : 1;
        }
        if (s >= toks.size()) return false;
        const std::string sub = to_lower_ascii(toks[s]);
        if (sub == "reset" || sub == "clean" || sub == "push" || sub == "rebase" ||
            sub == "filter-branch" || sub == "prune") {
            return true;
        }
        if (sub == "branch") {
            for (size_t k = s + 1; k < toks.size(); ++k) {
                const bool bundle = toks[k].size() > 1 && toks[k][0] == '-' && toks[k][1] != '-';
                if ((bundle && toks[k].find_first_of("dDmMfC") != std::string::npos) ||  // also -vD, -dr
                    // git accepts unique abbreviations: --delete, --move, --force, --copy
                    toks[k].rfind("--d", 0) == 0 || toks[k].rfind("--mo", 0) == 0 ||
                    toks[k].rfind("--forc", 0) == 0 || toks[k].rfind("--cop", 0) == 0) {
                    return true;
                }
            }
        }
        if (sub == "restore") {  // discards changes, unless it only unstages
            bool staged = false, worktree = false;
            for (size_t k = s + 1; k < toks.size(); ++k) {
                staged   = staged || toks[k] == "--staged" || toks[k] == "-S";
                worktree = worktree || toks[k] == "--worktree" || toks[k] == "-W";
            }
            return !staged || worktree;
        }
        if (sub == "checkout") {
            for (size_t k = s + 1; k < toks.size(); ++k) {
                if (toks[k] == "--" || toks[k] == "-f" || toks[k] == "--force" || toks[k] == ".") {
                    return true;
                }
            }
        }
        if (sub == "stash" && s + 1 < toks.size()) {
            const std::string st_act = to_lower_ascii(toks[s + 1]);
            if (st_act == "drop" || st_act == "clear") return true;
        }
    }
    if (w0 == "find") {
        for (size_t k = idx + 1; k < toks.size(); ++k) {
            if (toks[k] == "-delete" || toks[k] == "-exec" || toks[k] == "-execdir" || toks[k] == "-ok" ||
                toks[k] == "-okdir" || toks[k] == "-fls" || toks[k].rfind("-fprint", 0) == 0) {
                return true;
            }
        }
    }
    if (w0 == "sed") {
        for (size_t k = idx + 1; k < toks.size(); ++k) {
            if (toks[k].rfind("-i", 0) == 0 || toks[k] == "--in-place") return true;
        }
    }
    return false;
}

// Options that make an otherwise read-only command run a program or write a file.
bool has_side_effect_option(const std::string& w0, const std::vector<std::string>& toks) {
    auto long_opt = [&](std::initializer_list<const char*> prefixes) {
        for (size_t k = 1; k < toks.size(); ++k) {
            for (const char* p : prefixes) {
                if (toks[k].rfind(p, 0) == 0) return true;
            }
        }
        return false;
    };
    // Short options can be bundled (`tree -ao f`). A letter in `takes_value` ends the bundle.
    auto short_opt = [&](char opt, const char* takes_value = "") {
        for (size_t k = 1; k < toks.size(); ++k) {
            const std::string& t = toks[k];
            if (t.size() < 2 || t[0] != '-' || t[1] == '-') continue;
            for (size_t c = 1; c < t.size(); ++c) {
                if (t[c] == opt) return true;
                if (std::strchr(takes_value, t[c])) break;
            }
        }
        return false;
    };
    if (w0 == "env") return toks.size() > 1;  // `env cmd` runs cmd
    if (w0 == "rg" || w0 == "tree" || w0 == "date" || w0 == "file" || w0 == "git" || w0 == "find") {
        // `rg $X`, or `find . -{delete,print}` where sh is bash, may expand to any option. HEAD@{1} is fine.
        for (const auto& t : toks) {
            if (t.find('$') != std::string::npos) return true;
            const size_t brace = t.find('{');
            if (brace != std::string::npos && (brace == 0 || t[brace - 1] != '@')) return true;
        }
    }
    if (w0 == "rg")   return long_opt({"--pre", "--hostname-bin"});
    if (w0 == "tree") return short_opt('o') || long_opt({"--o"});
    if (w0 == "date") return short_opt('s', "Idfr") || long_opt({"--s"});
    if (w0 == "file") return short_opt('C') || long_opt({"--c"});
    // git accepts abbreviated long options: --output, --open-files-in-pager, --ext-diff
    if (w0 == "git")  return short_opt('O') || long_opt({"--ou", "--op", "--ext"});
    return false;
}

// `git branch` lists; with a bare name, or any other option, it creates, moves or deletes.
bool is_listing_git_branch(const std::vector<std::string>& toks) {
    static constexpr const char* kPlain[] = {"-a", "-r", "-v", "-vv", "-av", "-avv", "-rv", "-rvv", "--all",
                                             "--remotes", "--verbose", "--show-current"};
    bool filters = false;
    bool has_name = false;
    for (size_t k = 2; k < toks.size(); ++k) {
        const std::string& t = toks[k];
        if (is_one_of(t, kPlain) || t.rfind("--sort=", 0) == 0 || t.rfind("--format=", 0) == 0 ||
            t.rfind("--color", 0) == 0 || t == "--no-color") continue;
        if (t == "-l" || t == "--list" || t == "--contains" || t == "--no-contains" || t == "--merged" ||
            t == "--no-merged" || t == "--points-at") {
            filters = true;
        } else if (t[0] == '-') {
            return false;
        } else {
            has_name = true;
        }
    }
    return filters || !has_name;
}

} // namespace

bool is_destructive_shell_command(const std::string& cmd) {
    std::string trimmed = wh::trim_ws(cmd);
    if (trimmed.empty()) return false;
    std::string low_full = to_lower_ascii(trimmed);
    if ((low_full.find("curl ") != std::string::npos || low_full.find("wget ") != std::string::npos) &&
        (low_full.find("| sh") != std::string::npos || low_full.find("|sh") != std::string::npos ||
         low_full.find("| bash") != std::string::npos || low_full.find("|bash") != std::string::npos)) {
        return true;
    }

    for (const auto& seg : split_shell_segments(trimmed)) {
        auto toks = unquoted_tokens(seg);
        const size_t idx = command_word_index(toks);
        if (idx >= toks.size()) continue;
        if (is_destructive_at(toks, idx)) return true;

        const std::string w0 = to_lower_ascii(cmd_basename(toks[idx]));
        if (w0.size() > 1 && w0[0] == '$') return true;  // the command itself is unknown: $X file
        if (w0 == "env") {
            for (auto& t : toks) {  // env -S'rm x', env --split-string='rm x'
                if (t.rfind("-S", 0) == 0) t.erase(0, 2);
                else if (t.rfind("--split-string=", 0) == 0) t.erase(0, 15);
            }
        }
        // In A='b c' rm x the tokens do not tell where the value ends.
        const bool quoted_prefix = idx > 0 && seg.find_first_of("'\"\\") != std::string::npos;
        if (quoted_prefix || runs_another_command(w0)) {
            // The wrapped command can start at any later word, depending on the wrapper's options.
            // The scan is quadratic, so a huge command asks instead of freezing the UI.
            if (toks.size() > 2000) return true;
            for (size_t k = idx + 1; k < toks.size(); ++k) {
                if (is_destructive_at(toks, k)) return true;
            }
        }
    }
    return false;
}

bool is_readonly_shell_command(const std::string& cmd) {
    std::string trimmed = wh::trim_ws(cmd);
    if (trimmed.empty()) return false;
    if (is_destructive_shell_command(trimmed)) return false;

    // Disallow redirection, chaining, piping, or command substitution on zero-approval fast path.
    if (trimmed.find('>') != std::string::npos || trimmed.find('<') != std::string::npos ||
        trimmed.find(';') != std::string::npos || trimmed.find('|') != std::string::npos ||
        trimmed.find('&') != std::string::npos || trimmed.find('`') != std::string::npos ||
        trimmed.find("$(") != std::string::npos || trimmed.find('\n') != std::string::npos ||
        trimmed.find('\r') != std::string::npos) {
        return false;
    }

    auto toks = unquoted_tokens(trimmed);  // the shell removes quotes too: rg "--pre" x
    if (toks.empty()) return false;
    std::string w0 = to_lower_ascii(cmd_basename(toks[0]));
    // A path names a program the user may not expect (./ls); only the system directories are trusted.
    if (toks[0].find('/') != std::string::npos && toks[0] != "/bin/" + w0 && toks[0] != "/usr/bin/" + w0) {
        return false;
    }
    if (has_side_effect_option(w0, toks)) return false;

    static const std::vector<std::string> kSafeReadOnly = {
        "ls", "ll", "la", "pwd", "cat", "head", "tail", "wc", "find", "grep",
        "egrep", "fgrep", "rg", "stat", "file", "tree", "df", "du", "uname",
        "env", "printenv", "which", "whereis", "whoami", "id", "date", "uptime",
        "free", "nproc", "ps", "echo", "printf", "realpath", "readlink",
        "dirname", "basename", "md5sum", "sha256sum", "lsblk", "lscpu"
    };
    for (const auto& s : kSafeReadOnly) {
        if (w0 == s) return true;
    }
    if (w0 == "git" && toks.size() >= 2) {
        std::string sub = to_lower_ascii(toks[1]);
        if (sub == "status" || sub == "log" || sub == "diff" || sub == "show" ||
            sub == "rev-parse" || sub == "ls-files" || sub == "describe" ||
            sub == "shortlog" || sub == "blame" || sub == "grep") {
            return true;
        }
        if (sub == "branch") return is_listing_git_branch(toks);
        if (sub == "remote") {
            if (toks.size() == 2) return true;
            std::string rsub = to_lower_ascii(toks[2]);
            if (rsub == "-v" || rsub == "--verbose") return toks.size() == 3;  // `git remote -v rm x` removes
            return rsub == "get-url" || rsub == "show";
        }
        if (sub == "tag") {
            for (size_t k = 2; k < toks.size(); ++k) {
                if (toks[k] == "-d" || toks[k] == "-f" || toks[k] == "--delete") return false;
            }
            return toks.size() <= 3 && (toks.size() == 2 || toks[2] == "-l" || toks[2] == "--list");
        }
    }
    return false;
}

DirectShellPlan classify_direct_shell_command(const std::string& raw_cmd,
                                              wh::AgentExecutionMode exec_mode,
                                              wh::SecurityMode security_mode) {
    DirectShellPlan plan;
    std::string cmd = wh::trim_ws(raw_cmd);
    if (!cmd.empty() && cmd.front() == '!') {
        cmd = wh::trim_ws(cmd.substr(1));
    }
    // `sh <cmd>` is a legacy spelling of `<cmd>`; `sh -c ...` is a real shell call and stays as typed.
    if (cmd.rfind("sh ", 0) == 0 && wh::trim_ws(cmd.substr(3)).rfind('-', 0) != 0) {
        cmd = wh::trim_ws(cmd.substr(3));
    }
    // Expand common interactive shell aliases not available in /bin/sh
    if (cmd == "ll") {
        cmd = "ls -la";
    } else if (cmd.rfind("ll ", 0) == 0) {
        cmd = "ls -la " + cmd.substr(3);
    } else if (cmd == "la") {
        cmd = "ls -A";
    } else if (cmd.rfind("la ", 0) == 0) {
        cmd = "ls -A " + cmd.substr(3);
    }
    plan.command = cmd;
    if (cmd.empty()) {
        plan.action = DirectShellAction::Blocked;
        plan.reason = "Comando vazio";
        return plan;
    }
    // Block fullscreen/TTY-clearing interactive commands from corrupting the TUI chat
    {
        auto toks = split_ws_tokens(cmd);
        if (!toks.empty()) {
            std::string w0 = to_lower_ascii(cmd_basename(toks[0]));
            if (w0 == "clear" || w0 == "reset" || w0 == "cls") {
                plan.action = DirectShellAction::Blocked;
                plan.reason = "Use /clear para limpar o chat sem corromper o terminal (ou +Term para shell interativo)";
                return plan;
            }
            if (w0 == "top" || w0 == "htop" || w0 == "btop" || w0 == "vim" || w0 == "nvim" ||
                w0 == "vi" || w0 == "nano" || w0 == "less" || w0 == "more" ||
                w0 == "tmux" || w0 == "screen") {
                plan.action = DirectShellAction::Blocked;
                plan.reason = "Comando interativo de tela cheia ('" + w0 + "') — abra uma aba +Term para roda-lo";
                return plan;
            }
        }
    }
    if (security_mode == wh::SecurityMode::Restricted) {
        plan.action = DirectShellAction::Blocked;
        plan.reason = "Modo Restricted bloqueia execucao shell";
        return plan;
    }

    plan.is_destructive = is_destructive_shell_command(cmd);
    plan.is_readonly    = is_readonly_shell_command(cmd);

    if (plan.is_destructive) {
        plan.action = DirectShellAction::RequireApproval;
        plan.reason = "Comando destrutivo requer autorizacao explicita";
        return plan;
    }
    if (plan.is_readonly) {
        plan.action = DirectShellAction::RunImmediate;
        plan.reason = "Comando somente-leitura (0 tokens)";
        return plan;
    }
    if (security_mode == wh::SecurityMode::SafeMode) {
        plan.action = DirectShellAction::RequireApproval;
        plan.reason = "SAFE-MODE requer autorizacao para execucao shell";
        return plan;
    }
    if (exec_mode == wh::AgentExecutionMode::Plan) {
        plan.action = DirectShellAction::RequireApproval;
        plan.reason = "Modo PLAN requer autorizacao para comando mutante";
        return plan;
    }
    if (exec_mode == wh::AgentExecutionMode::Manual) {
        plan.action = DirectShellAction::RequireApproval;
        plan.reason = "Modo MANUAL requer autorizacao para comando shell";
        return plan;
    }
    plan.action = DirectShellAction::RunAsyncNoPrompt;
    plan.reason = "Auto-aprovado em modo AUTO";
    return plan;
}

int run_warpgrid_status_mode(const CliOptions& opts,
                             const wh::HarnessConfig& cfg) {
    std::string endpoint = opts.endpoint;
    if (endpoint.empty()) {
        for (size_t i = 0; i < opts.subargs.size(); ++i) {
            if (opts.subargs[i] == "--endpoint" && i + 1 < opts.subargs.size()) {
                endpoint = opts.subargs[++i];
                break;
            }
            if (opts.subargs[i].rfind("http://", 0) == 0 ||
                opts.subargs[i].rfind("https://", 0) == 0) {
                endpoint = opts.subargs[i];
                break;
            }
        }
    }
    if (endpoint.empty()) {
        endpoint = cfg.endpoint.empty() ? "http://127.0.0.1:8080" : cfg.endpoint;
    }

    wh::warpgrid::WarpGridTelemetryClient client;
    wh::warpgrid::WarpGridSnapshot snap;
    std::string err;
    const bool ok = client.fetch_status(endpoint, snap, err, 1500);

    wh::warpgrid::WarpGridAdvisor advisor;
    const wh::warpgrid::AdvisorActions actions = advisor.evaluate(snap);

    wh::Json out = wh::Json::object();
    out["endpoint"]              = endpoint;
    out["online"]                = ok && snap.online;
    out["status"]                = (ok && snap.online) ? "online" : "offline";
    out["schema_version"]        = snap.schema_version;
    out["kv_usage_pct"]          = static_cast<double>(snap.kv_usage_pct());
    out["kv_blocks_used"]        = snap.kv_blocks_used;
    out["kv_blocks_total"]       = snap.kv_blocks_total;
    out["vram_used_mib"]         = snap.vram_used_mib;
    out["gpu_temp_c"]            = static_cast<double>(snap.gpu_temp_c);
    out["decode_tps"]            = static_cast<double>(snap.decode_tps);
    out["ttft_ms_p50"]           = static_cast<double>(snap.ttft_ms_p50);
    out["ttft_ms_p95"]           = static_cast<double>(snap.ttft_ms_p95);
    out["prefix_cache_hit_rate"] = static_cast<double>(snap.prefix_cache_hit_rate);
    out["vram_tier_hit_rate"]    = static_cast<double>(snap.vram_tier_hit_rate);
    out["ram_tier_hit_rate"]     = static_cast<double>(snap.ram_tier_hit_rate);
    out["spec_accept_rate"]      = static_cast<double>(snap.spec_accept_rate);
    out["loop_stop_events"]      = snap.loop_stop_events;
    if (!snap.tc_dtype.empty())     out["tc_dtype"]     = snap.tc_dtype;
    if (!snap.moe_tc_dtype.empty()) out["moe_tc_dtype"] = snap.moe_tc_dtype;

    wh::Json adv = wh::Json::object();
    adv["online"]                     = actions.online;
    adv["noop"]                       = actions.is_noop();
    adv["trigger_microcompact_n0"]    = actions.trigger_microcompact_n0;
    adv["throttle_local_concurrency"] = actions.throttle_local_concurrency;
    adv["max_concurrent_local"]       = actions.max_concurrent_local;
    adv["immediate_l4_loop_pause"]    = actions.immediate_l4_loop_pause;
    adv["reason"]                     = actions.reason;
    out["advisor"]                    = std::move(adv);

    const std::string badge = format_security_mode_badge(opts);
    if (!badge.empty()) {
        out["security_mode"] = badge;
    }
    if (!opts.warpgrid_ctrl_socket.empty()) {
        std::string ctrl_err;
        const bool ctrl_ok = wh::warpgrid::WarpGridControlClient::verify_unix_socket_security(
            opts.warpgrid_ctrl_socket, ctrl_err);
        out["ctrl_socket"]       = opts.warpgrid_ctrl_socket;
        out["ctrl_socket_valid"] = ctrl_ok;
        if (!ctrl_ok && !ctrl_err.empty()) {
            out["ctrl_socket_error"] = ctrl_err;
        }
    }
    if (!ok || !snap.online) {
        out["error"] = err.empty() ? "warpgrid offline" : err;
    }

    std::printf("%s\n", out.dump().c_str());
    return 0;
}

int run_skills_mode(const std::string& workspace) {
    auto proj = wh::load_project_instructions(workspace);
    auto sks  = wh::discover_skills(workspace);
    std::printf("mako v4.4 — AGENTS.md & Progressive Skills (%zu instructions, %zu skills)\n",
                proj.source_files.size(), sks.size());
    std::printf("  Fontes: %s\n\n", wh::format_skills_source_summary(sks).c_str());
    for (const auto& f : proj.source_files) {
        std::printf("  [AGENTS] %s\n", f.c_str());
    }
    if (!proj.source_files.empty()) std::printf("  (combined ~%u tok frozen in Zone 1)\n\n", proj.est_tokens);
    for (const auto& s : sks) {
        std::printf("  %-24s [%-15s] (~%2u tok)  %s\n",
                    s.name.c_str(), s.source.c_str(), s.summary_tokens, s.description.c_str());
    }
    return 0;
}

int run_map_mode(const std::string& workspace) {
    auto rm = wh::build_compact_repo_map(workspace);
    std::printf("# mako Repo Map (%u files, %u symbols, ~%u tokens)\n%s",
                rm.files_scanned, rm.symbols_extracted, rm.est_tokens, rm.text.c_str());
    return 0;
}

int run_models_mode() {
    const auto& cat = wh::builtin_model_catalog();
    std::printf("mako v4.4 Model Catalog (%zu built-in models + live /v1/models support for OpenRouter/DeepInfra/WarpGrid/Ollama)\n\n",
                cat.size());
    std::printf("%-38s %-10s %8s %8s %6s %5s %5s\n",
                "MODEL ID", "PROVIDER", "HARD CTX", "SWEET", "CACHE", "TOOL", "THINK");
    std::printf("%s\n", std::string(86, '-').c_str());
    for (const auto& m : cat) {
        std::printf("%-38s %-10s %7uK %7uK %5.2fx %5s %5s\n",
                    m.id.c_str(), m.provider_hint.c_str(),
                    m.context_window / 1024u, m.effective_sweet_spot / 1024u,
                    m.cache_read_multiplier,
                    m.supports_tools ? "yes" : "no",
                    m.supports_thinking ? "yes" : "no");
    }
    return 0;
}

int run_subcommand(const CliOptions& opts,
                   const wh::HarnessConfig& cfg,
                   wh::ProfileManager& profile_mgr) {
    const auto& subcmd = opts.subcmd;
    const auto& subargs = opts.subargs;

    if (subcmd == "config") {
        std::string action = subargs.empty() ? "show" : subargs[0];
        if (action == "schema") {
            std::printf("%s\n", wh::build_cghar_config_schema().dump().c_str());
            return 0;
        }
        if (action == "show") {
            std::printf("%s\n", wh::redact_config_for_agent(cfg, profile_mgr.list()).dump().c_str());
            return 0;
        }
        std::fprintf(stderr, "Usage: mako config [schema|show]\n");
        return 1;
    }

    if (subcmd == "connect") {
        if (subargs.empty()) {
            std::fprintf(stderr, "Usage: mako connect <url> [--name ID] [--api-key KEY]\n");
            return 1;
        }
        std::string url = subargs[0];
        std::string id_override, key_override;
        for (size_t i = 1; i < subargs.size(); ++i) {
            if (subargs[i] == "--name" && i + 1 < subargs.size()) id_override = subargs[++i];
            else if (subargs[i] == "--api-key" && i + 1 < subargs.size()) key_override = subargs[++i];
        }
        std::string pid = id_override.empty() ? make_server_slug(url) : id_override;
        auto probe = wh::probe_remote_models(url, key_override, pid, pid, 5000);
        wh::AccountProfile prof;
        prof.id = pid;
        prof.label = (pid == "dgx-spark") ? "DGX Spark" : pid;
        prof.category = (pid == "dgx-spark") ? "DGX Spark" : "Servidor";
        prof.kind = wh::ProfileKind::OpenAICompat;
        if (pid == "nuvem-openrouter") prof.kind = wh::ProfileKind::OpenRouter;
        if (pid == "nuvem-deepinfra")  prof.kind = wh::ProfileKind::DeepInfra;
        prof.endpoint = probe.normalized_chat_endpoint.empty() ? wh::server_chat_url(url) : probe.normalized_chat_endpoint;
        prof.api_key = key_override;
        prof.model = probe.models.empty() ? "auto" : probe.models.front().id;
        prof.detected_ready = true;
        bool saved = wh::save_user_connection_profile(prof);
        std::printf("Connected '%s' -> %s (%s, %zu models discovered, saved=%s)\n",
                    prof.id.c_str(), prof.endpoint.c_str(),
                    probe.detected_engine.empty() ? "openai-compat" : probe.detected_engine.c_str(),
                    probe.models.size(), saved ? "yes(0600)" : "no");
        for (size_t i = 0; i < std::min<size_t>(probe.models.size(), 15); ++i) {
            std::printf("  - %s [%s]\n", probe.models[i].id.c_str(),
                        wh::media_output_kind_name(probe.models[i].output_kind));
        }
        return saved ? 0 : 1;
    }

    if (subcmd == "memory") {
        wh::SovereignMemoryStore mem;
        mem.open(cfg.workspace_dir);
        std::string action = subargs.empty() ? "list" : subargs[0];
        bool as_json = false;
        for (const auto& a : subargs) if (a == "--json") as_json = true;
        if (action == "list") {
            auto entries = mem.list_entries(false);
            if (as_json) {
                wh::Json arr = wh::Json::array();
                for (const auto& e : entries) {
                    wh::Json o = wh::Json::object();
                    o["id"] = e.id;
                    o["scope"] = wh::memory_scope_name(e.scope);
                    o["category"] = e.category;
                    o["title"] = e.title;
                    o["content"] = e.content;
                    o["pinned"] = e.pinned;
                    o["source_model"] = e.source_model;
                    arr.push(std::move(o));
                }
                std::printf("%s\n", arr.dump().c_str());
            } else {
                auto st = mem.stats();
                std::printf("mako Sovereign Memory (Global: %zu, Project: %zu, Pinned: %zu)\n",
                            st.global_active, st.project_active, st.pinned_total);
                for (const auto& e : entries) {
                    std::printf("  %s [%s][%s] %s — %s (%s)\n",
                                e.pinned ? "*" : " ", wh::memory_scope_name(e.scope),
                                e.category.c_str(), e.title.c_str(), e.content.c_str(), e.id.c_str());
                }
            }
            return 0;
        }
        if (action == "search" && subargs.size() >= 2) {
            wh::RecallQuery q;
            q.text = subargs[1];
            q.limit = 10;
            auto hits = mem.recall(q);
            wh::Json arr = wh::Json::array();
            for (const auto& h : hits) {
                wh::Json o = wh::Json::object();
                o["id"] = h.entry.id;
                o["score"] = h.score;
                o["title"] = h.entry.title;
                o["content"] = h.entry.content;
                o["scope"] = wh::memory_scope_name(h.entry.scope);
                arr.push(std::move(o));
            }
            std::printf("%s\n", arr.dump().c_str());
            return 0;
        }
        if (action == "add" && subargs.size() >= 3) {
            wh::MemoryEntry e;
            e.title = subargs[1];
            e.content = subargs[2];
            e.scope = wh::MemoryScope::Project;
            e.category = "decision";
            e.source_model = "cli";
            for (size_t i = 3; i < subargs.size(); ++i) {
                if (subargs[i] == "--global") e.scope = wh::MemoryScope::Global;
                else if (subargs[i] == "--pinned") e.pinned = true;
                else if (subargs[i] == "--category" && i + 1 < subargs.size()) e.category = subargs[++i];
            }
            std::string id = mem.store(e);
            std::printf("Stored memory %s (%s)\n", id.c_str(), wh::memory_scope_name(e.scope));
            return 0;
        }
        if (action == "consolidate") {
            wh::GroundTruthLedger led;
            (void)led.open(cfg.workspace_dir, cfg.harness_dir);
            size_t n = mem.consolidate_from_ledger(led, "cli-consolidate");
            std::printf("Consolidated %zu durable memory entries from ledger.\n", n);
            return 0;
        }
        std::fprintf(stderr, "Usage: mako memory [list|search <q>|add <title> <content>|consolidate] [--json]\n");
        return 1;
    }

    if (subcmd == "mcp") {
        wh::SovereignMemoryStore mcp_mem;
        mcp_mem.open(cfg.workspace_dir);
        wh::McpServerCallbacks cb;
        cb.get_redacted_config = [&]() {
            return wh::redact_config_for_agent(cfg, profile_mgr.list());
        };
        cb.list_providers = [&]() {
            wh::Json arr = wh::Json::array();
            for (const auto& p : profile_mgr.list()) {
                wh::Json o = wh::Json::object();
                o["id"] = p.id;
                o["label"] = p.label;
                o["kind"] = wh::profile_kind_name(p.kind);
                o["model"] = p.model;
                o["endpoint"] = p.endpoint;
                o["ready"] = p.detected_ready;
                arr.push(std::move(o));
            }
            wh::Json res = wh::Json::object();
            res["default_profile"] = profile_mgr.default_profile_id();
            res["providers"] = std::move(arr);
            return res;
        };
        cb.add_or_update_provider = [&](const wh::Json& args) {
            wh::AccountProfile p;
            p.id = args.get("id").as_str();
            p.label = args.has("label") ? args.get("label").as_str() : p.id;
            p.endpoint = args.get("endpoint").as_str();
            p.model = args.has("model") ? args.get("model").as_str() : "auto";
            p.category = "MCP";
            p.kind = wh::ProfileKind::OpenAICompat;
            std::string kstr = args.has("kind") ? args.get("kind").as_str() : "openai-compat";
            if (kstr == "openrouter") p.kind = wh::ProfileKind::OpenRouter;
            else if (kstr == "deepinfra") p.kind = wh::ProfileKind::DeepInfra;
            else if (kstr == "google-aistudio") p.kind = wh::ProfileKind::GoogleAIStudio;
            else if (kstr == "warpgrid") p.kind = wh::ProfileKind::WarpGrid;
            p.detected_ready = true;
            bool ok = wh::save_user_connection_profile(p);
            wh::Json r = wh::Json::object();
            r["saved"] = ok;
            r["id"] = p.id;
            r["endpoint"] = p.endpoint;
            return r;
        };
        cb.probe_provider_models = [&](const wh::Json& args) {
            std::string ep = args.get("endpoint").as_str();
            auto pr = wh::probe_remote_models(ep, "", "", "", 5000);
            wh::Json r = wh::Json::object();
            r["ok"] = pr.ok;
            r["engine"] = pr.detected_engine;
            r["models_endpoint"] = pr.models_endpoint;
            wh::Json arr = wh::Json::array();
            for (const auto& m : pr.models) {
                wh::Json mo = wh::Json::object();
                mo["id"] = m.id;
                mo["output_kind"] = wh::media_output_kind_name(m.output_kind);
                mo["vision"] = m.supports_vision;
                mo["context_length"] = static_cast<int64_t>(m.context_length);
                arr.push(std::move(mo));
            }
            r["models"] = std::move(arr);
            if (!pr.error.empty()) r["error"] = pr.error;
            return r;
        };
        cb.set_active_model = [&](const wh::Json& args) {
            std::string pid = args.has("profile_id") ? args.get("profile_id").as_str() : profile_mgr.default_profile_id();
            std::string mid = args.get("model").as_str();
            wh::Json r = wh::Json::object();
            if (const auto* existing = profile_mgr.get(pid)) {
                wh::AccountProfile updated = *existing;
                updated.model = mid;
                bool ok = wh::save_user_connection_profile(updated);
                r["saved"] = ok;
                r["profile_id"] = pid;
                r["model"] = mid;
            } else {
                r["saved"] = false;
                r["error"] = "profile not found: " + pid;
            }
            return r;
        };
        cb.dispatch_memory_tool = [&](const std::string& tool, const wh::Json& args) {
            std::string mapped = tool;
            if (mapped.rfind("cghar_", 0) == 0) mapped = mapped.substr(6);
            std::string out = mcp_mem.execute_memory_tool(mapped, args, "mcp-client", "");
            wh::Json parsed;
            if (wh::Json::try_parse(out, parsed)) return parsed;
            wh::Json r = wh::Json::object();
            r["raw"] = out;
            return r;
        };
        wh::CgHarMcpServer srv(std::move(cb));
        return srv.run_stdio_loop(std::cin, std::cout);
    }

    if (subcmd == "acp") {
        wh::TrustedHookStore acp_trust_store(wh::TrustedHookStore::default_store_path());
        (void)acp_trust_store.load();
        std::map<std::string, std::unique_ptr<wh::AgentEngine>> acp_engines;
        int acp_seq = 0;
        wh::AcpCallbacks cb;
        cb.create_session = [&](const std::string& cwd, const std::string& model) -> std::string {
            std::string sid = "acp-" + std::to_string(++acp_seq);
            wh::HarnessConfig base_scfg = cfg;
            if (!cwd.empty()) base_scfg.workspace_dir = cwd;
            auto target = resolve_cli_execution_target(opts, base_scfg, profile_mgr, model);
            wh::HarnessConfig scfg = std::move(target.cfg);
            std::shared_ptr<wh::LlmProvider> prov;
            if (opts.mock_mode) {
                auto mp = std::make_shared<wh::MockProvider>();
                wh::MockProvider::ScriptedResponse rep;
                rep.content = "[mako acp mock] ok";
                mp->enqueue(rep);
                prov = mp;
            } else {
                prov = std::move(target.provider);
            }
            auto eng = std::make_unique<wh::AgentEngine>(scfg, prov);
            eng->set_max_tool_rounds(scfg.max_tool_rounds);
            eng->apply_model_token_budget(target.hard_ctx_override, target.eff_ctx_override);
            eng->hooks().set_trust_store(&acp_trust_store);
            if (scfg.security_mode == wh::SecurityMode::SafeMode) {
                eng->hooks().set_block_all_repo_hooks(true);
            }
            acp_engines[sid] = std::move(eng);
            return sid;
        };
        cb.run_prompt = [&](const std::string& sid, const std::string& ptxt,
                            std::function<void(const std::string&)> on_delta) -> std::string {
            auto it = acp_engines.find(sid);
            if (it == acp_engines.end() || !it->second) return "session not found";
            wh::AgentEngine::TurnCallbacks tcb;
            tcb.on_content_delta = [&](const std::string& d) { if (on_delta) on_delta(d); };
            auto r = it->second->run_turn(ptxt, tcb, /*max_tool_rounds=*/-1, /*preview_edits=*/false);
            return r.ok ? r.assistant_text : ("Error: " + r.error);
        };
        cb.cancel_session = [&](const std::string&) { return true; };
        wh::CgHarAcpAdapter acp(std::move(cb));
        return acp.run_stdio_loop(std::cin, std::cout);
    }

    return 1;
}

int run_setup_or_profiles_mode(const wh::HarnessConfig& cfg,
                               const wh::ProfileManager& profile_mgr,
                               const wh::DiscoveryResult& disc) {
    auto caps = wh::query_platform_capabilities();
    std::printf("mako v4.4 — Setup & Conexoes Automaticas\n");
    std::printf("Platform: %s (%s)\n", wh::platform_kind_name(caps.os), caps.summary.c_str());
    if (!disc.summary.empty()) std::printf("Auto-discovery: %s\n", disc.summary.c_str());
    std::printf("Default profile (herdado por todos os Spaces/Panes): %s\n\n",
                profile_mgr.default_profile_id().c_str());
    for (const auto& p : profile_mgr.list()) {
        std::string sec = wh::mask_profile_secret(p);
        const char* mark = p.detected_ready ? "[OK]" : "[  ]";
        const char* def  = (p.id == profile_mgr.default_profile_id()) ? " *DEFAULT*" : "";
        std::printf("  %s %-20s %-10s kind=%-15s model=%-26s %s%s\n",
                    mark, p.id.c_str(), p.category.c_str(), wh::profile_kind_name(p.kind),
                    p.model.empty() ? "(default)" : p.model.c_str(),
                    p.status_hint.empty() ? (sec.empty() ? "-" : sec.c_str()) : p.status_hint.c_str(),
                    def);
    }
    if (!cfg.space_bindings.empty()) {
        std::printf("\nConfigured Spaces:\n");
        for (const auto& sb : cfg.space_bindings) {
            std::printf("  %-22s profile=%-20s path=%s\n",
                        sb.name.c_str(),
                        sb.profile_id.empty() ? "(default)" : sb.profile_id.c_str(),
                        sb.path.c_str());
        }
    }
    std::printf("\nDica rapida:\n"
                "  • Na TUI, pressione F4 (ou clique [Setup] no topo) para trocar Default, Pane ou Space em 1 clique.\n"
                "  • Pressione '?' na TUI para ver o guia rapido de atalhos e conexoes.\n");
    return 0;
}

int run_mcp_list_mode(const wh::HarnessConfig& cfg) {
    auto denv = wh::make_default_discovery_env(cfg.workspace_dir);
    auto ints = wh::discover_integrations(denv, cfg.collie_enabled, cfg.collie_socket_path);
    std::printf("mako v4.4 — Integracoes & MCPs Ativos (%zu encontrados)\n\n", ints.size());
    for (const auto& it : ints) {
        const char* dot = it.connected ? "●" : (it.enabled ? "○" : "✗");
        std::printf("  %s %-24s kind=%-8s status=%-12s source=%-20s target=%s\n",
                    dot, it.name.c_str(), it.kind.c_str(), it.status_text.c_str(),
                    it.source.c_str(), it.command_or_target.c_str());
    }
    return 0;
}

int run_insights_mode(const CliOptions& opts,
                      const wh::HarnessConfig& cfg,
                      const std::vector<SpaceLaunchSpec>& launch_spaces) {
    if (!opts.briefing_llm.empty() && !wh::is_loopback_llm_url(opts.briefing_llm)) {
        std::fprintf(stderr, "Error: --briefing-llm accepts loopback URLs only (http://127.0.0.1:PORT, http://localhost:PORT, http://[::1]:PORT)\n");
        return 2;
    }
    wh::SpaceManager mgr;
    wh::HandoffAgeIndex hidx;
    for (const auto& ls : launch_spaces) {
        wh::HarnessConfig scfg = cfg;
        scfg.workspace_dir = ls.path;
        wh::AgentEngine eng(scfg);
        eng.poll_warpgrid_status(true);
        auto gs = eng.ledger().capture_git_state();
        std::string sid = mgr.add_space(ls.name, ls.path, gs.is_git_repo ? gs.branch : "no-git", true);
        std::string pid = mgr.add_pane(sid, "p1", "warpgrid", scfg.model_name, gs.is_git_repo ? gs.branch : "no-git");
        mgr.update_pane_cockpit(pid, eng.cockpit().snapshot());
    }
    wh::InsightOptions iopts;
    iopts.handoff_index = &hidx;
    auto findings = wh::evaluate_insights(mgr.snapshot_spaces(), wh::sample_machine_health(), iopts);

    wh::SlmBriefingFn slm_fn;
    if (!opts.briefing_llm.empty()) {
        slm_fn = [&](const std::vector<wh::InsightFinding>& fs) -> std::optional<std::string> {
            std::ostringstream p;
            p << "Write a plain two-sentence briefing (20-420 chars) summarizing only these findings without inventing numbers:\n";
            for (size_t i = 0; i < fs.size(); ++i) {
                p << (i + 1) << ". [" << fs[i].severity << "] " << fs[i].text << "\n";
            }
            wh::HarnessConfig bcfg = cfg;
            bcfg.endpoint = opts.briefing_llm;
            bcfg.smol_endpoint = opts.briefing_llm;
            bcfg.temperature = 0.0f;
            bcfg.max_output_tokens = 120;
            wh::OpenAICompatProvider prov;
            std::string err;
            std::string ans = prov.complete_smol(p.str(), bcfg, err);
            if (ans.empty()) return std::nullopt;
            return ans;
        };
    }
    auto br = wh::build_guarded_briefing(findings, slm_fn);
    std::printf("%s\n", br.text.c_str());
    if (!br.rejected_reason.empty()) {
        std::printf("briefing: %s (model answer refused: %s)\n", br.source.c_str(), br.rejected_reason.c_str());
    } else {
        std::printf("briefing: %s\n", br.source.c_str());
    }
    for (size_t i = 0; i < br.findings.size(); ++i) {
        std::printf("%zu. [%s] (%s) %s\n", i + 1,
                    br.findings[i].severity.c_str(),
                    br.findings[i].id.c_str(),
                    br.findings[i].text.c_str());
    }
    return 0;
}

namespace {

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

std::string canonical_workspace_string(const std::string& workspace) {
    std::error_code ec;
    auto p = std::filesystem::weakly_canonical(
        std::filesystem::path(workspace.empty() ? "." : workspace), ec);
    if (ec || p.empty()) {
        p = std::filesystem::absolute(std::filesystem::path(workspace.empty() ? "." : workspace), ec);
    }
    return p.empty() ? workspace : p.string();
}

std::string workspace_meta_session_key(const std::string& canon_ws) {
    return "__mako_meta__:ws:" + wh::Sha256::hash_hex(canon_ws).substr(0, 16);
}

std::string legacy_workspace_meta_session_key(const std::string& canon_ws) {
    return "__mako_meta__:" + wh::Sha256::hash_hex(canon_ws).substr(0, 16);
}

std::vector<wh::storage::TurnRecord> read_all_session_turns(const wh::storage::MakoStore& store,
                                                            const std::string& session_id) {
    std::vector<wh::storage::TurnRecord> all;
    if (!store.is_open() || session_id.empty()) return all;
    int64_t offset = 0;
    for (int guard = 0; guard < 1024; ++guard) {
        auto page = store.read_session_page(session_id, offset, 1024 * 1024);
        if (page.turns.empty()) break;
        for (auto& t : page.turns) all.push_back(std::move(t));
        if (!page.has_more || page.next_byte_offset <= offset) break;
        offset = page.next_byte_offset;
    }
    return all;
}

std::string find_latest_session_id_for_workspace(const wh::storage::MakoStore& store,
                                                 const std::string& canon_ws) {
    // H9: Strictly workspace-scoped implicit --resume lookup. NEVER fall back to
    // __mako_meta__:global or cross-workspace latest_handoff()!
    auto ws_meta = read_all_session_turns(store, workspace_meta_session_key(canon_ws));
    for (auto it = ws_meta.rbegin(); it != ws_meta.rend(); ++it) {
        if (!it->content.empty()) return it->content;
    }
    auto legacy_ws_meta = read_all_session_turns(store, legacy_workspace_meta_session_key(canon_ws));
    for (auto it = legacy_ws_meta.rbegin(); it != legacy_ws_meta.rend(); ++it) {
        if (!it->content.empty()) return it->content;
    }
    return {};
}

std::string make_new_session_id(const std::string& canon_ws) {
    return "sess_" + wh::Sha256::hash_hex(canon_ws).substr(0, 8) + "_" +
           std::to_string(static_cast<long long>(wh::storage::MakoStore::now_ms()));
}

} // namespace

int run_headless_prompt_mode(const CliOptions& opts,
                             const wh::HarnessConfig& cfg,
                             wh::ProfileManager& profile_mgr) {
    const std::string sec_badge = format_security_mode_badge(opts);
    if (!sec_badge.empty()) {
        std::fprintf(stderr, "%s active\n", sec_badge.c_str());
    }

    auto target = resolve_cli_execution_target(opts, cfg, profile_mgr);
    wh::HarnessConfig pcfg = std::move(target.cfg);
    std::shared_ptr<wh::LlmProvider> prov;
    if (opts.mock_mode) {
        auto mp = std::make_shared<wh::MockProvider>();
        wh::MockProvider::ScriptedResponse rep;
        rep.content = "[mock] Deterministic reply for: " + opts.prompt;
        rep.usage.prompt_tokens = 256;
        rep.usage.cached_tokens = 192;
        rep.usage.completion_tokens = 24;
        rep.usage.decode_tok_s = 36.0f;
        mp->enqueue(std::move(rep));
        prov = mp;
    } else {
        prov = std::move(target.provider);
    }

    // Open SQLite WAL session store (gracefully degrade if path is unwritable).
    wh::storage::MakoStore session_store;
    const std::string db_path  = resolve_session_db_path(opts, pcfg.workspace_dir);
    const std::string canon_ws = canonical_workspace_string(pcfg.workspace_dir);
    const std::string ws_meta_key = workspace_meta_session_key(canon_ws);
    {
        std::string store_err;
        if (!session_store.open(db_path, &store_err) && !store_err.empty()) {
            std::fprintf(stderr, "[session] SQLite store unavailable (%s): continuing without persistence\n",
                         store_err.c_str());
        }
    }

    std::string active_session_id;
    std::string last_persisted_turn_id;
    std::vector<wh::Message> resumed_messages;
    const bool resuming_specific_session =
        opts.has_resume && !opts.resume_session_id.empty() && opts.resume_session_id != "last";

    if (opts.has_resume && session_store.is_open()) {
        std::string target_sid = resuming_specific_session
                                     ? opts.resume_session_id
                                     : find_latest_session_id_for_workspace(session_store, canon_ws);
        if (!target_sid.empty()) {
            auto turns = read_all_session_turns(session_store, target_sid);
            for (const auto& t : turns) {
                if (t.role == "user" || t.role == "assistant") {
                    wh::Message m;
                    m.role         = (t.role == "user") ? wh::Role::User : wh::Role::Assistant;
                    m.content      = t.content;
                    m.token_count  = static_cast<uint32_t>(std::max<int64_t>(0, t.token_count));
                    m.timestamp_ms = t.created_ms;
                    resumed_messages.push_back(std::move(m));
                    last_persisted_turn_id = t.id;
                }
            }
            if (!resumed_messages.empty()) {
                active_session_id = target_sid;
                std::fprintf(stderr, "[resume] Restored session %s (%zu msgs)\n",
                             active_session_id.c_str(), resumed_messages.size());
            } else {
                active_session_id = resuming_specific_session ? target_sid : make_new_session_id(canon_ws);
                std::fprintf(stderr, "[resume] No prior turns for session %s; starting fresh\n",
                             active_session_id.c_str());
            }
        } else {
            active_session_id = make_new_session_id(canon_ws);
            std::fprintf(stderr, "[resume] No previous session found for this workspace; starting fresh.\n");
        }
    } else {
        active_session_id = make_new_session_id(canon_ws);
    }

    wh::TrustedHookStore trusted_hooks(wh::TrustedHookStore::default_store_path());
    (void)trusted_hooks.load();
    wh::AgentEngine eng(pcfg, prov);
    eng.set_max_tool_rounds(pcfg.max_tool_rounds);
    eng.hooks().set_trust_store(&trusted_hooks);
    if (pcfg.security_mode == wh::SecurityMode::SafeMode) {
        eng.hooks().set_block_all_repo_hooks(true);
    }
    auto bplan = eng.apply_model_token_budget(target.hard_ctx_override, target.eff_ctx_override);
    if (!target.profile_id.empty()) {
        eng.cockpit().set_profile_info(target.profile_id, target.profile_label);
    }
    if (!resumed_messages.empty()) {
        // H8: Restore directly into AgentEngine history_ so token counting & compaction track restored turns!
        eng.restore_history(resumed_messages);
    } else if (!resuming_specific_session) {
        auto pk = eng.auto_pickup_latest_handoff(/*inject_into_history=*/true);
        if (pk.found) {
            std::fprintf(stderr, "[handoff] Auto-picked up %s (~%u tok)\n",
                         pk.handoff_file.c_str(), pk.est_tokens);
        }
    }
    eng.poll_warpgrid_status(false);

    bool printed_text_in_round = false;
    bool need_round_separator  = false;
    bool ended_with_newline    = true;

    wh::AgentEngine::TurnCallbacks cb;
    cb.on_content_delta = [&](const std::string& d) {
        if (d.empty()) return;
        if (need_round_separator) {
            if (!ended_with_newline && d.front() != '\n') {
                std::fputc('\n', stdout);
            }
            need_round_separator = false;
        }
        std::fwrite(d.data(), 1, d.size(), stdout);
        std::fflush(stdout);
        printed_text_in_round = true;
        ended_with_newline = (d.back() == '\n');
    };
    cb.on_tool_start = [&](const wh::ToolCall& tc) {
        if (printed_text_in_round) {
            need_round_separator = true;
            printed_text_in_round = false;
        }
        std::fprintf(stderr, "[tool] ▶ %s(%s)\n", tc.name.c_str(), tc.arguments_json.c_str());
    };
    cb.on_tool_done = [](const wh::ToolResult& tr) {
        std::fprintf(stderr, "[tool] %s %s (exit=%d, %zu bytes)\n",
                     tr.exit_code == 0 ? "✓" : "✖", tr.name.c_str(), tr.exit_code, tr.output.size());
    };
    cb.on_log = [](const std::string& l) {
        std::fprintf(stderr, "%s\n", l.c_str());
    };
    auto res = eng.run_turn(opts.prompt, cb, /*max_tool_rounds=*/-1, /*preview_edits=*/false);
    if (!ended_with_newline) {
        std::fputc('\n', stdout);
        std::fflush(stdout);
    }
    if (!res.ok) {
        std::fprintf(stderr, "[mako] error: %s\n", res.error.c_str());
        return 1;
    }

    // Persist user & assistant turns into MakoStore for subsequent --resume invocations.
    if (session_store.is_open() && !active_session_id.empty()) {
        wh::storage::TurnRecord ut;
        ut.session_id  = active_session_id;
        ut.parent_id   = last_persisted_turn_id;
        ut.role        = "user";
        ut.content     = opts.prompt;
        ut.token_count = eng.tokenizer().count_tokens(opts.prompt);
        wh::storage::TurnRecord saved_u;
        if (session_store.append_turn(ut, &saved_u)) {
            std::string asst_text = res.assistant_text;
            if (asst_text.empty()) {
                for (const auto& m : eng.history()) {
                    if (m.role == wh::Role::Assistant && !m.content.empty()) {
                        if (!asst_text.empty()) asst_text.push_back('\n');
                        asst_text += m.content;
                    }
                }
            }
            wh::storage::TurnRecord at;
            at.session_id  = active_session_id;
            at.parent_id   = saved_u.id;
            at.role        = "assistant";
            at.content     = asst_text;
            at.token_count = eng.tokenizer().count_tokens(asst_text);
            (void)session_store.append_turn(at);

            wh::storage::TurnRecord ws_ptr;
            ws_ptr.session_id  = ws_meta_key;
            ws_ptr.role        = "meta";
            ws_ptr.content     = active_session_id;
            ws_ptr.artifact_id = canon_ws;
            (void)session_store.append_turn(ws_ptr);
        }
    }

    const auto& c = res.cockpit;
    std::fprintf(stderr,
                 "[cockpit] profile=%s os=%s verdict=%s zone=%s ctx=%u/%u (eff %.1f%% of %u, %s) "
                 "cache_hit=%.1f%% reread=%.1f%% payback=%.1ft burn30m=%llu frozen=%ux64blks mut=%u pruned=%u handoffs=%u\n",
                 c.active_profile_label.empty() ? "default" : c.active_profile_label.c_str(),
                 c.platform_name.c_str(),
                 wh::verdict_name(c.verdict), wh::zone_name(c.zone), c.ctx_used_tokens, c.ctx_hard_limit,
                 c.effective_ctx_pct, c.ctx_effective_limit, bplan.rationale.c_str(),
                 c.cache_hit_pct, c.reread_share_pct, c.payback_turns,
                 static_cast<unsigned long long>(c.spend_30m_weighted),
                 c.frozen_prefix_blocks, c.prefix_mutations, c.artifacts_pruned, c.handoff_count);
    return 0;
}

} // namespace wh::cli
