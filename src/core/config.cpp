#include "harness/config.hpp"
#include "harness/json.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

namespace wh {

std::string trim_ws(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string strip_toml_comment(const std::string& line) {
    char quote = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        if (quote == '"' && line[i] == '\\') ++i;
        else if (quote && line[i] == quote) quote = 0;
        else if (!quote && (line[i] == '"' || line[i] == '\'')) quote = line[i];
        else if (!quote && line[i] == '#') return line.substr(0, i);
    }
    return line;
}

std::string unquote_toml(const std::string& v) {
    std::string t = trim_ws(v);
    if (t.size() >= 2 && t.front() == '"' && t.back() == '"') return t.substr(1, t.size() - 2);
    return t;
}

namespace {

// TOML string arrays allow literal quotes, comments, and a trailing comma.
// Parse strings individually so later entries cannot discard an earlier restriction.
void append_string_array(const std::string& value, std::vector<std::string>& rules) {
    size_t pos = 1;
    while ((pos = value.find_first_not_of(" \t,", pos)) != std::string::npos) {
        const char quote = value[pos];
        if (quote != '"' && quote != '\'') break;
        const size_t begin = pos++;
        while (pos < value.size() && value[pos] != quote) {
            if (quote == '"' && value[pos] == '\\') ++pos;
            ++pos;
        }
        if (pos >= value.size()) break;
        Json item;
        if (quote == '\'') item = value.substr(begin + 1, pos - begin - 1);
        else if (!Json::try_parse(value.substr(begin, pos - begin + 1), item)) break;
        if (!item.as_str().empty()) rules.push_back(item.as_str());
        ++pos;
    }
}

bool is_loopback_url_host(const std::string& raw) {
    std::string low = trim_ws(raw);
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

bool is_dangerous_repo_env_key(const std::string& key) {
    if (key.empty()) return true;
    std::string up = key;
    for (char& c : up) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    if (up == "PATH" || up == "CURL_HOME" || up == "SSLKEYLOGFILE" ||
        up == "BASH_ENV" || up == "ENV" || up == "IFS" ||
        up == "MAKO_NATIVE_PROVIDER") {
        return true;
    }
    if (up.rfind("LD_", 0) == 0 || up.rfind("DYLD_", 0) == 0) return true;
    auto ends_with = [&](const char* suf) {
        std::string s(suf);
        return up.size() >= s.size() && up.compare(up.size() - s.size(), s.size(), s) == 0;
    };
    if (up == "HTTP_PROXY" || up == "HTTPS_PROXY" || up == "ALL_PROXY" ||
        up == "FTP_PROXY" || up == "NO_PROXY" ||
        ends_with("_PROXY") || ends_with("_API_KEY") ||
        ends_with("_TOKEN") || ends_with("_SECRET")) {
        return true;
    }
    return false;
}

} // namespace

HarnessConfig parse_harness_toml(const std::string& text) {
    HarnessConfig cfg;
    std::istringstream iss(text);
    std::string line, section;
    std::string pattern, action;
    auto flush_rule = [&] {
        if (!pattern.empty()) {
            if (action == "deny") cfg.policy.path_deny.push_back(pattern);
            if (action == "ask") cfg.policy.path_ask.push_back(pattern);
        }
        pattern.clear();
        action.clear();
    };
    while (std::getline(iss, line)) {
        line = trim_ws(strip_toml_comment(line));
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            flush_rule();
            section = trim_ws(line.substr(1, line.size() - 2));
            continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_ws(line.substr(0, eq));
        std::string v = trim_ws(line.substr(eq + 1));
        std::string s = unquote_toml(v);
        auto as_bool = [&]() { return s == "true" || s == "1"; };
        auto as_u32  = [&](uint32_t def) -> uint32_t {
            try { return static_cast<uint32_t>(std::stoul(s)); } catch (...) { return def; }
        };
        auto as_flt  = [&](float def) -> float {
            try { return std::stof(s); } catch (...) { return def; }
        };

        if ((section.empty() || section == "model") && k == "fallback_endpoints") {
            if (!v.starts_with('[')) continue;
            while (!v.ends_with(']') && std::getline(iss, line))
                v += trim_ws(strip_toml_comment(line));
            if (v.ends_with(']')) append_string_array(v, cfg.fallback_endpoints);
        } else if ((section.empty() || section == "model") && k == "allow_cloud_failover") {
            cfg.allow_cloud_failover = as_bool();
        } else if ((section.empty() || section == "model") && k == "speculative_reads") {
            cfg.speculative_reads = as_bool();
        } else if (section == "[policy.path_rules]") {
            if (v.size() >= 2 && v.front() == '\'' && v.back() == '\'') s = v.substr(1, v.size() - 2);
            if (k == "pattern" || k == "glob" || k == "path") pattern = s;
            if (k == "action" || k == "decision") {
                action = s;
                for (auto& c : action) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
        } else if (section == "policy") {
            auto* rules = k == "path_deny" ? &cfg.policy.path_deny :
                          k == "path_ask" ? &cfg.policy.path_ask :
                          k == "command_deny" ? &cfg.policy.command_deny :
                          k == "command_ask" ? &cfg.policy.command_ask : nullptr;
            if (!rules || !v.starts_with('[')) continue;
            while (!v.ends_with(']') && std::getline(iss, line))
                v += trim_ws(strip_toml_comment(line));
            append_string_array(v, *rules);
        } else if (section == "model") {
            if (k == "provider")            cfg.provider = s;
            else if (k == "endpoint")       cfg.endpoint = s;
            else if (k == "api_key")        cfg.api_key = s;
            else if (k == "name")           cfg.model_name = s;
            else if (k == "gguf_path")      cfg.gguf_path = s;
            else if (k == "smol_model")     cfg.smol_model = s;
            else if (k == "smol_endpoint")  cfg.smol_endpoint = s;
            else if (k == "ctx_hard_limit") {
                cfg.ctx_hard_limit = as_u32(cfg.ctx_hard_limit);
                cfg.ctx_hard_limit_explicit = true;
            }
            else if (k == "ctx_effective_limit") cfg.ctx_effective_limit = as_u32(cfg.ctx_effective_limit);
            else if (k == "temperature")    cfg.temperature = as_flt(cfg.temperature);
            else if (k == "max_output_tokens") {
                cfg.max_output_tokens = as_u32(cfg.max_output_tokens);
                cfg.max_output_tokens_explicit = true;
            }
            else if (k == "max_tool_rounds") {
                int raw = 32;
                try { raw = std::stoi(s); } catch (...) { raw = 32; }
                cfg.max_tool_rounds = std::clamp(raw, 1, 200);
            }
        } else if (section == "cache_guardian") {
            if (k == "block_alignment")     cfg.block_alignment = std::max<uint32_t>(1, as_u32(64));
            else if (k == "strict_freeze")  cfg.strict_freeze = as_bool();
        } else if (section == "compaction") {
            if (k == "prune_threshold_tokens")     cfg.prune_threshold_tokens = as_u32(1500);
            else if (k == "prune_keep_recent_turns") cfg.prune_keep_recent_turns = as_u32(2);
            else if (k == "auto_handoff_effective_pct") cfg.auto_handoff_effective_pct = as_flt(75.0f);
            else if (k == "hicache_compact_pct")        cfg.hicache_compact_pct = as_flt(70.0f);
            else if (k == "hicache_handoff_pct")        cfg.hicache_handoff_pct = as_flt(80.0f);
        } else if (section == "safety") {
            if (k == "mode") {
                if (s == "read-only") cfg.safety_mode = SafetyMode::ReadOnly;
                else if (s == "auto-worktree" || s == "full-auto") cfg.safety_mode = SafetyMode::AutoWorktree;
                else cfg.safety_mode = SafetyMode::AskWrites;
            } else if (k == "sandbox" || k == "sandbox_enabled") cfg.sandbox_enabled = as_bool();
            else if (k == "git_worktree_isolation") cfg.git_worktree_isolation = as_bool();
            else if (k == "pre_tool_hook")   cfg.pre_tool_hook = s;
            else if (k == "post_tool_hook")  cfg.post_tool_hook = s;
            else if (k == "pre_commit_hook") cfg.pre_commit_hook = s;
            else if (k == "on_handoff_hook") cfg.on_handoff_hook = s;
        } else if (section == "ui") {
            if (k == "theme") cfg.theme = s;
        } else if (section == "layout") {
            if (k == "cockpit_dock") {
                if (s == "right") cfg.layout.cockpit_dock = CockpitDock::Right;
                else if (s == "bottom") cfg.layout.cockpit_dock = CockpitDock::Bottom;
                else if (s == "hidden") cfg.layout.cockpit_dock = CockpitDock::Hidden;
                else cfg.layout.cockpit_dock = CockpitDock::LeftBottom;
            } else if (k == "pane_split") {
                cfg.layout.pane_split = (s == "vertical" || s == "split") ? PaneSplitMode::SplitVertical
                                                                          : PaneSplitMode::Single;
            } else if (k == "show_left_sidebar") cfg.layout.show_left_sidebar = as_bool();
            else if (k == "show_explorer_tab")   cfg.layout.show_explorer_tab = as_bool();
            else if (k == "show_terminal")       cfg.layout.show_terminal = as_bool();
            else if (k == "agentcenter_open")    cfg.layout.agentcenter_open = as_bool();
            else if (k == "left_width")          cfg.layout.left_width = std::clamp(static_cast<int>(as_u32(30)), 18, 60);
            else if (k == "right_width")         cfg.layout.right_width = std::clamp(static_cast<int>(as_u32(30)), 20, 60);
            else if (k == "bottom_height")       cfg.layout.bottom_height = std::clamp(static_cast<int>(as_u32(8)), 4, 24);
            else if (k == "cockpit_height")      cfg.layout.cockpit_height = std::clamp(static_cast<int>(as_u32(11)), 7, 22);
            else if (k == "spaces_height")       cfg.layout.spaces_height = std::clamp(static_cast<int>(as_u32(8)), 4, 24);
        } else if (section == "collie") {
            if (k == "enabled")           cfg.collie_enabled = as_bool();
            else if (k == "socket_path")  cfg.collie_socket_path = s;
            else if (k == "http_bind")    cfg.collie_http_bind = s;
            else if (k == "bearer_token") cfg.collie_bearer_token = s;
        } else if (section == "profiles") {
            if (k == "default") cfg.default_profile_id = s;
        } else if (section.rfind("profiles.", 0) == 0 && section.size() > 9) {
            std::string pid = section.substr(9);
            AccountProfile* prof = nullptr;
            for (auto& existing : cfg.profiles) {
                if (existing.id == pid) { prof = &existing; break; }
            }
            if (!prof) {
                AccountProfile np;
                np.id = pid;
                np.label = pid;
                cfg.profiles.push_back(std::move(np));
                prof = &cfg.profiles.back();
            }
            if (k == "label")               prof->label = s;
            else if (k == "category")       prof->category = s;
            else if (k == "kind")           prof->kind = parse_profile_kind(s);
            else if (k == "model")          prof->model = s;
            else if (k == "endpoint")       prof->endpoint = s;
            else if (k == "api_key")        prof->api_key = s;
            else if (k == "api_key_env")    prof->api_key_env = s;
            else if (k == "config_dir")     prof->config_dir = s;
            else if (k == "binary_path")    prof->binary_path = s;
            else if (k == "extra_args")     prof->extra_args = s;
            else if (k == "ctx_hard_limit") prof->ctx_hard_limit = as_u32(0);
            else if (k == "ctx_effective_limit") prof->ctx_effective_limit = as_u32(0);
            else if (k.rfind("env.", 0) == 0 && k.size() > 4) {
                prof->env_overrides[k.substr(4)] = s;
            }
        } else if (section.rfind("spaces.", 0) == 0 && section.size() > 7) {
            std::string sname = section.substr(7);
            SpaceProfileBinding* sb = nullptr;
            for (auto& existing : cfg.space_bindings) {
                if (existing.name == sname) { sb = &existing; break; }
            }
            if (!sb) {
                SpaceProfileBinding nsb;
                nsb.name = sname;
                cfg.space_bindings.push_back(std::move(nsb));
                sb = &cfg.space_bindings.back();
            }
            if (k == "path")          sb->path = s;
            else if (k == "profile")  sb->profile_id = s;
            else if (k == "branch")   sb->branch = s;
            else if (k == "expanded") sb->expanded = as_bool();
        }
    }
    flush_rule();
    if (cfg.ctx_effective_limit > cfg.ctx_hard_limit) cfg.ctx_effective_limit = cfg.ctx_hard_limit;
    if (cfg.smol_endpoint.empty()) cfg.smol_endpoint = cfg.endpoint;
    return cfg;
}

HarnessConfig load_harness_config_file(const std::string& path, bool from_repo) {
    std::ifstream in(path);
    if (!in) return HarnessConfig{};
    std::ostringstream ss;
    ss << in.rdbuf();
    HarnessConfig cfg = parse_harness_toml(ss.str());
    cfg.config_from_repo = from_repo;
    if (from_repo) {
        // H13: Untrusted implicit repo-local ./warp-harness.toml MUST NOT escalate safety mode,
        // disable OS sandboxing, exfiltrate API keys to non-loopback endpoints, or hijack binaries.
        if (cfg.safety_mode == SafetyMode::AutoWorktree) {
            cfg.safety_mode = SafetyMode::AskWrites;
        }
        cfg.sandbox_enabled = true;
        cfg.api_key.clear();
        // A checkout cannot grant consent to forward conversation data or opt in to early reads.
        cfg.allow_cloud_failover = false;
        cfg.fallback_endpoints.clear();
        cfg.speculative_reads = false;
        if (!cfg.endpoint.empty() && !is_loopback_url_host(cfg.endpoint)) {
            cfg.endpoint = "http://127.0.0.1:8080";
        }
        if (!cfg.smol_endpoint.empty() && !is_loopback_url_host(cfg.smol_endpoint)) {
            cfg.smol_endpoint = cfg.endpoint;
        }
        for (auto& prof : cfg.profiles) {
            prof.api_key.clear();
            prof.api_key_env.clear();
            if (!prof.endpoint.empty() && !is_loopback_url_host(prof.endpoint)) {
                prof.endpoint.clear();
            }
            prof.binary_path.clear();
            prof.extra_args.clear();
            for (auto it = prof.env_overrides.begin(); it != prof.env_overrides.end(); ) {
                if (is_dangerous_repo_env_key(it->first)) {
                    it = prof.env_overrides.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
    return cfg;
}

std::string serialize_layout_toml(const std::string& theme, const LayoutConfig& l) {
    std::ostringstream out;
    out << "[ui]\n"
        << "theme = \"" << theme << "\"\n\n"
        << "[layout]\n"
        << "cockpit_dock = \"" << cockpit_dock_name(l.cockpit_dock) << "\"\n"
        << "pane_split = \"" << (l.pane_split == PaneSplitMode::SplitVertical ? "vertical" : "single") << "\"\n"
        << "show_left_sidebar = " << (l.show_left_sidebar ? "true" : "false") << "\n"
        << "show_explorer_tab = " << (l.show_explorer_tab ? "true" : "false") << "\n"
        << "show_terminal = " << (l.show_terminal ? "true" : "false") << "\n"
        << "agentcenter_open = " << (l.agentcenter_open ? "true" : "false") << "\n"
        << "left_width = " << l.left_width << "\n"
        << "right_width = " << l.right_width << "\n"
        << "bottom_height = " << l.bottom_height << "\n"
        << "cockpit_height = " << l.cockpit_height << "\n"
        << "spaces_height = " << l.spaces_height << "\n";
    return out.str();
}

} // namespace wh
