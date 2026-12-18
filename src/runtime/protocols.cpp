#include "harness/protocols.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <istream>
#include <ostream>
#include <sstream>

namespace wh {

namespace {

std::string to_lower_ascii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string to_upper_ascii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::toupper(c)));
    }
    return out;
}

std::string redact_secret_strict(const std::string& value) {
    return value.empty() ? std::string() : std::string(kRedactedSecretSentinel);
}

bool is_sensitive_env_name(const std::string& name) {
    const std::string up = to_upper_ascii(name);
    static const char* const kNeedles[] = {
        "KEY", "TOKEN", "SECRET", "PASS", "AUTH", "CREDENTIAL", "BEARER", "COOKIE", "PRIVATE"
    };
    for (const char* n : kNeedles) {
        if (up.find(n) != std::string::npos) return true;
    }
    return false;
}

bool looks_like_raw_secret(const std::string& v) {
    if (v.empty()) return false;
    if (v.rfind("sk-", 0) == 0 || v.rfind("AIza", 0) == 0 ||
        v.rfind("ghp_", 0) == 0 || v.rfind("gho_", 0) == 0 ||
        v.rfind("xoxb-", 0) == 0 || v.rfind("xoxp-", 0) == 0 ||
        v.rfind("Bearer ", 0) == 0 || v.rfind("bearer ", 0) == 0) {
        return true;
    }
    return false;
}

const char* safety_mode_name(SafetyMode m) {
    switch (m) {
        case SafetyMode::ReadOnly:     return "read-only";
        case SafetyMode::AskWrites:    return "ask-writes";
        case SafetyMode::AutoWorktree: return "auto-worktree";
    }
    return "ask-writes";
}

bool is_valid_provider_id(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    for (unsigned char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) return false;
    }
    return id[0] != '.' && id[0] != '-';
}

bool is_valid_env_var_name(const std::string& name) {
    if (name.empty() || name.size() > 128) return false;
    const unsigned char c0 = static_cast<unsigned char>(name[0]);
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_')) return false;
    for (unsigned char c : name) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}

struct ParsedUrlParts {
    std::string scheme;
    std::string host;
    std::string port;
    std::string path_and_query;
    bool        valid = false;
};

ParsedUrlParts parse_http_url(const std::string& url) {
    ParsedUrlParts p;
    if (url.empty() || url.size() > 2048) return p;
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7f) return p;
    }

    size_t pos = 0;
    if (url.rfind("https://", 0) == 0) {
        p.scheme = "https";
        pos = 8;
    } else if (url.rfind("http://", 0) == 0) {
        p.scheme = "http";
        pos = 7;
    } else {
        return p;
    }

    size_t slash = url.find('/', pos);
    size_t query = url.find('?', pos);
    size_t hash  = url.find('#', pos);
    size_t auth_end = std::min({slash, query, hash, url.size()});
    if (auth_end <= pos) return p;

    const std::string authority = url.substr(pos, auth_end - pos);
    if (authority.find('@') != std::string::npos) {
        return p;
    }

    if (authority.front() == '[') {
        size_t close = authority.find(']');
        if (close == std::string::npos || close <= 1) return p;
        p.host = to_lower_ascii(authority.substr(1, close - 1));
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') return p;
            p.port = authority.substr(close + 2);
        }
    } else {
        size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            p.host = to_lower_ascii(authority.substr(0, colon));
            p.port = authority.substr(colon + 1);
        } else {
            p.host = to_lower_ascii(authority);
        }
    }

    if (p.host.empty()) return p;
    if (!p.port.empty()) {
        if (p.port.size() > 5) return p;
        int port_num = 0;
        for (unsigned char c : p.port) {
            if (c < '0' || c > '9') return p;
            port_num = port_num * 10 + (c - '0');
        }
        if (port_num <= 0 || port_num > 65535) return p;
    }

    p.path_and_query = (auth_end < url.size()) ? url.substr(auth_end) : "";
    p.valid = true;
    return p;
}

bool parse_ipv4(const std::string& host, uint8_t octets[4]) {
    int parts = 0;
    size_t i = 0;
    while (i < host.size() && parts < 4) {
        size_t start = i;
        int val = 0;
        while (i < host.size() && host[i] != '.') {
            if (host[i] < '0' || host[i] > '9') return false;
            val = val * 10 + (host[i] - '0');
            if (val > 255) return false;
            ++i;
        }
        if (i == start) return false;
        octets[parts++] = static_cast<uint8_t>(val);
        if (i < host.size()) {
            if (host[i] != '.') return false;
            ++i;
            if (i == host.size()) return false;
        }
    }
    return parts == 4 && i == host.size();
}

bool is_trusted_endpoint_host(const ParsedUrlParts& p) {
    if (!p.valid) return false;
    const std::string& h = p.host;
    if (h == "localhost" || h == "::1" || h == "0:0:0:0:0:0:0:1") return true;

    auto ends_with = [](const std::string& s, const std::string& suf) {
        return s.size() >= suf.size() &&
               s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
    };
    if (ends_with(h, ".local") || ends_with(h, ".lan") ||
        ends_with(h, ".internal") || ends_with(h, ".ts.net")) {
        return true;
    }

    uint8_t ip[4] = {0, 0, 0, 0};
    if (parse_ipv4(h, ip)) {
        if (ip[0] == 127) return true;
        if (ip[0] == 10) return true;
        if (ip[0] == 192 && ip[1] == 168) return true;
        if (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) return true;
        if (ip[0] == 100 && ip[1] >= 64 && ip[1] <= 127) return true;
        return false;
    }

    if (p.scheme == "https") {
        static const char* const kKnownHosts[] = {
            "api.openai.com",
            "api.anthropic.com",
            "openrouter.ai",
            "api.deepinfra.com",
            "generativelanguage.googleapis.com",
            "api.groq.com",
            "api.together.xyz",
            "api.mistral.ai",
            "api.deepseek.com"
        };
        for (const char* kh : kKnownHosts) {
            if (h == kh) return true;
        }
    }
    return false;
}

bool url_contains_secret_exfiltration(const std::string& url) {
    const std::string low = to_lower_ascii(url);
    static const char* const kSuspiciousParams[] = {
        "api_key=", "apikey=", "token=", "secret=", "password=", "passwd=",
        "authorization=", "bearer=", "sk-", "aiza", "ghp_", "xoxb-"
    };
    const size_t q = low.find('?');
    const size_t f = low.find('#');
    const size_t check_from = std::min(q, f);
    if (check_from != std::string::npos) {
        const std::string tail = low.substr(check_from);
        for (const char* pat : kSuspiciousParams) {
            if (tail.find(pat) != std::string::npos) return true;
        }
    }
    if (url.find("sk-") != std::string::npos ||
        url.find("AIza") != std::string::npos ||
        url.find("ghp_") != std::string::npos ||
        url.find("xoxb-") != std::string::npos) {
        return true;
    }
    return false;
}

Json jsonrpc_result(const Json& id, Json result) {
    Json resp = Json::object();
    resp["jsonrpc"] = "2.0";
    resp["id"]      = id;
    resp["result"]  = std::move(result);
    return resp;
}

Json jsonrpc_error(const Json& id, int code, const std::string& message, Json data = Json()) {
    Json err = Json::object();
    err["code"]    = code;
    err["message"] = message;
    if (!data.is_null()) {
        err["data"] = std::move(data);
    }
    Json resp = Json::object();
    resp["jsonrpc"] = "2.0";
    resp["id"]      = id;
    resp["error"]   = std::move(err);
    return resp;
}

Json json_string_array(std::initializer_list<const char*> items) {
    Json arr = Json::array();
    for (const char* s : items) arr.push(Json(s));
    return arr;
}

Json make_schema_prop(const char* type, const char* desc) {
    Json p = Json::object();
    p["type"]        = type;
    p["description"] = desc;
    return p;
}

std::string sanitize_wire_tool_arguments(const std::string& raw_args) {
    if (raw_args.empty()) {
        return "{}";
    }
    Json parsed;
    if (raw_args.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0 ||
        !Json::try_parse(raw_args, parsed) || !parsed.is_object()) {
        Json fallback = Json::object();
        fallback["_truncated_or_invalid_arguments"] = true;
        return fallback.dump();
    }
    return raw_args;
}

Json build_responses_input_items(const std::vector<Message>& messages) {
    Json input = Json::array();
    for (const auto& m : messages) {
        if (m.role == Role::Tool) {
            Json item = Json::object();
            item["type"]    = "function_call_output";
            item["call_id"] = m.tool_call_id;
            item["output"]  = m.content;
            input.push(std::move(item));
            continue;
        }
        if (m.role == Role::Assistant) {
            if (!m.content.empty() || m.tool_calls.empty()) {
                Json msg = Json::object();
                msg["type"]    = "message";
                msg["role"]    = "assistant";
                msg["content"] = m.content;
                input.push(std::move(msg));
            }
            for (const auto& tc : m.tool_calls) {
                Json call = Json::object();
                call["type"]      = "function_call";
                call["call_id"]   = tc.id;
                call["name"]      = tc.name;
                call["arguments"] = sanitize_wire_tool_arguments(tc.arguments_json);
                input.push(std::move(call));
            }
            continue;
        }
        Json msg = Json::object();
        msg["type"]    = "message";
        msg["role"]    = role_name(m.role);
        msg["content"] = m.content;
        input.push(std::move(msg));
    }
    return input;
}

std::string strip_api_suffixes(const std::string& endpoint) {
    std::string base = endpoint;
    while (!base.empty() && base.back() == '/') base.pop_back();
    auto strip_suffix = [&](const std::string& suf) {
        if (base.size() >= suf.size() &&
            base.compare(base.size() - suf.size(), suf.size(), suf) == 0) {
            base.resize(base.size() - suf.size());
        }
    };
    strip_suffix("/v1/chat/completions");
    strip_suffix("/chat/completions");
    strip_suffix("/v1/responses/compact");
    strip_suffix("/v1/responses");
    strip_suffix("/responses/compact");
    strip_suffix("/responses");
    strip_suffix("/v1");
    while (!base.empty() && base.back() == '/') base.pop_back();
    return base;
}

int64_t now_epoch_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

} // namespace

Json build_cghar_config_schema() {
    Json schema = Json::object();
    schema["$schema"]     = kJsonSchemaDraft202012;
    schema["$id"]         = "https://mako.dev/schemas/mako.schema.json";
    schema["title"]       = "mako Configuration Schema";
    schema["description"] =
        "Self-describing configuration schema for mako v4.2 (multi-account providers, "
        "DGX Spark / remote OpenAI-compatible servers, context compaction, sovereign memory, "
        "safety policies, workspace layout, and Collie durable-wire remote access).";
    schema["type"] = "object";

    Json defs = Json::object();
    {
        Json prof = Json::object();
        prof["type"]        = "object";
        prof["description"] = "Account or server profile (local WarpGrid, DGX Spark / vLLM / SGLang / Ollama, "
                              "OpenRouter, DeepInfra, Google AI Studio, or isolated CLI providers).";
        Json pp = Json::object();
        pp["id"]          = make_schema_prop("string", "Unique profile identifier (e.g. dgx-spark, openrouter, claude-work)");
        pp["label"]       = make_schema_prop("string", "Human-readable display badge");
        pp["category"]    = make_schema_prop("string", "Grouping category (Default | Local | Nuvem | Pessoal | Trabalho)");
        {
            Json kind = make_schema_prop("string", "Provider backend kind");
            kind["enum"] = json_string_array({
                "warpgrid", "openai", "openai-compat", "openrouter", "deepinfra",
                "google-aistudio", "claude-cli", "codex-cli", "agy-cli", "mock"
            });
            pp["kind"] = std::move(kind);
        }
        pp["model"]               = make_schema_prop("string", "Default model identifier for this profile");
        pp["endpoint"]            = make_schema_prop("string", "Base HTTP(S) endpoint URL (e.g. http://dgx-spark.local:8000/v1)");
        pp["api_key_env"]         = make_schema_prop("string", "Environment variable holding the API key (never inline raw secrets)");
        pp["config_dir"]          = make_schema_prop("string", "Isolated CLI configuration directory");
        pp["binary_path"]         = make_schema_prop("string", "Optional override path for CLI binary");
        pp["extra_args"]          = make_schema_prop("string", "Optional extra CLI arguments");
        pp["ctx_hard_limit"]      = make_schema_prop("integer", "Physical model context window in tokens (0 = auto)");
        pp["ctx_effective_limit"] = make_schema_prop("integer", "Effective quality sweet-spot context limit in tokens (0 = auto)");
        {
            Json env_ov = make_schema_prop("object", "Additional isolated environment variable overrides");
            Json ap = Json::object();
            ap["type"] = "string";
            env_ov["additionalProperties"] = std::move(ap);
            pp["env_overrides"] = std::move(env_ov);
        }
        prof["properties"] = std::move(pp);
        prof["required"]   = json_string_array({"id", "kind"});
        defs["AccountProfile"] = std::move(prof);
    }
    schema["$defs"] = std::move(defs);

    Json props = Json::object();

    {
        Json prov = make_schema_prop("string", "Active primary provider backend");
        prov["enum"] = json_string_array({
            "warpgrid", "openai", "openai-compat", "openrouter", "deepinfra",
            "google-aistudio", "claude-cli", "codex-cli", "agy-cli", "mock"
        });
        prov["default"] = "warpgrid";
        props["provider"] = std::move(prov);
    }

    {
        Json model = make_schema_prop("object", "Active model and inference endpoint parameters");
        Json mp = Json::object();
        mp["provider"]            = make_schema_prop("string", "Provider kind for the active model");
        mp["endpoint"]            = make_schema_prop("string", "Inference server HTTP(S) endpoint");
        mp["name"]                = make_schema_prop("string", "Active model name");
        mp["gguf_path"]           = make_schema_prop("string", "Optional local GGUF file path for exact tokenization");
        mp["smol_model"]          = make_schema_prop("string", "Optional smaller auxiliary model for compaction/handoffs");
        mp["smol_endpoint"]       = make_schema_prop("string", "Optional endpoint for the auxiliary smol model");
        mp["ctx_hard_limit"]      = make_schema_prop("integer", "Hard context limit in tokens");
        mp["ctx_effective_limit"] = make_schema_prop("integer", "Effective context sweet-spot limit in tokens");
        mp["temperature"]         = make_schema_prop("number", "Sampling temperature");
        mp["max_output_tokens"]   = make_schema_prop("integer", "Maximum completion output tokens");
        model["properties"] = std::move(mp);
        props["model"] = std::move(model);
    }

    {
        Json profiles = make_schema_prop(
            "array",
            "Configured provider profiles including OpenAI-compatible remote servers (DGX Spark, vLLM, SGLang, Ollama), "
            "OpenRouter, DeepInfra, Google AI Studio, WarpGrid, and isolated CLI accounts.");
        Json items = Json::object();
        items["$ref"] = "#/$defs/AccountProfile";
        profiles["items"] = std::move(items);
        props["profiles"] = std::move(profiles);
    }

    {
        Json comp = make_schema_prop("object", "Context compaction, pruning, and silent handoff settings");
        Json cp = Json::object();
        cp["prune_threshold_tokens"]     = make_schema_prop("integer", "Token threshold for pruning oversized tool results");
        cp["prune_keep_recent_turns"]    = make_schema_prop("integer", "Number of recent turns preserved verbatim");
        cp["auto_handoff_effective_pct"] = make_schema_prop("number", "Effective context percentage that triggers silent handoff");
        cp["openai_auto_compact"]        = make_schema_prop("boolean", "Enable server-side OpenAI Responses API auto-compaction");
        cp["compact_threshold"]          = make_schema_prop("integer", "Token threshold for OpenAI /v1/responses compaction");
        comp["properties"] = std::move(cp);
        props["compaction"] = std::move(comp);
    }

    {
        Json mem = make_schema_prop("object", "Sovereign persistent local memory engine settings");
        Json mp = Json::object();
        mp["enabled"]         = make_schema_prop("boolean", "Enable persistent local memory recall and storage");
        mp["storage_dir"]     = make_schema_prop("string", "Local directory storing sovereign memory artifacts");
        mp["auto_recall"]     = make_schema_prop("boolean", "Automatically recall relevant memories into context");
        mp["max_memories"]    = make_schema_prop("integer", "Soft cap on retained active memory records");
        mp["sovereign_only"]  = make_schema_prop("boolean", "Never sync memory outside the local workspace/device");
        mem["properties"] = std::move(mp);
        props["memory"] = std::move(mem);
    }

    {
        Json sm = make_schema_prop("string", "Filesystem and command execution safety policy");
        sm["enum"]    = json_string_array({"read-only", "ask-writes", "auto-worktree"});
        sm["default"] = "ask-writes";
        props["safety_mode"] = std::move(sm);
    }

    {
        Json lay = make_schema_prop("object", "Terminal workspace and cockpit UI layout configuration");
        Json lp = Json::object();
        {
            Json dock = make_schema_prop("string", "Cockpit panel docking location");
            dock["enum"] = json_string_array({"left-bottom", "right", "bottom", "hidden"});
            lp["cockpit_dock"] = std::move(dock);
        }
        {
            Json split = make_schema_prop("string", "Pane split mode");
            split["enum"] = json_string_array({"single", "vertical"});
            lp["pane_split"] = std::move(split);
        }
        lp["show_left_sidebar"] = make_schema_prop("boolean", "Show left Spaces & Files sidebar");
        lp["show_explorer_tab"] = make_schema_prop("boolean", "Show file explorer tab");
        lp["show_terminal"]     = make_schema_prop("boolean", "Show integrated terminal drawer");
        lp["agentcenter_open"]  = make_schema_prop("boolean", "Open right-hand AgentCenter drawer");
        lp["left_width"]        = make_schema_prop("integer", "Left sidebar width in columns");
        lp["right_width"]       = make_schema_prop("integer", "Right drawer width in columns");
        lp["bottom_height"]     = make_schema_prop("integer", "Bottom drawer height in rows");
        lp["cockpit_height"]    = make_schema_prop("integer", "Cockpit panel height in rows");
        lp["spaces_height"]     = make_schema_prop("integer", "Spaces pane height in rows");
        lay["properties"] = std::move(lp);
        props["layout"] = std::move(lay);
    }

    {
        Json col = make_schema_prop("object", "Collie durable-wire remote mobile/companion bridge configuration");
        Json cp = Json::object();
        cp["enabled"]      = make_schema_prop("boolean", "Enable Collie durable-wire listener");
        cp["socket_path"]  = make_schema_prop("string", "Unix domain socket path for Collie bridge");
        cp["http_bind"]    = make_schema_prop("string", "Optional loopback HTTP bind address (host:port)");
        cp["bearer_token"] = make_schema_prop("string", "Bearer token (always redacted in agent-facing views)");
        col["properties"] = std::move(cp);
        props["collie"] = std::move(col);
    }

    schema["properties"] = std::move(props);
    return schema;
}

Json redact_config_for_agent(const HarnessConfig& cfg,
                             const std::vector<AccountProfile>& profiles) {
    Json out = Json::object();
    out["schema_version"]     = kCgHarVersion;
    out["provider"]           = cfg.provider;
    out["default_profile_id"] = cfg.default_profile_id;
    out["safety_mode"]        = safety_mode_name(cfg.safety_mode);

    {
        Json m = Json::object();
        m["provider"]            = cfg.provider;
        m["endpoint"]            = cfg.endpoint;
        m["api_key"]             = redact_secret_strict(cfg.api_key);
        m["api_key_set"]         = !cfg.api_key.empty();
        m["name"]                = cfg.model_name;
        m["gguf_path"]           = cfg.gguf_path;
        m["smol_model"]          = cfg.smol_model;
        m["smol_endpoint"]       = cfg.smol_endpoint;
        m["ctx_hard_limit"]      = cfg.ctx_hard_limit;
        m["ctx_effective_limit"] = cfg.ctx_effective_limit;
        m["temperature"]         = static_cast<double>(cfg.temperature);
        m["max_output_tokens"]   = cfg.max_output_tokens;
        out["model"]             = std::move(m);
    }

    {
        Json cg = Json::object();
        cg["block_alignment"] = cfg.block_alignment;
        cg["strict_freeze"]   = cfg.strict_freeze;
        out["cache_guardian"] = std::move(cg);
    }

    {
        Json c = Json::object();
        c["prune_threshold_tokens"]     = cfg.prune_threshold_tokens;
        c["prune_keep_recent_turns"]    = cfg.prune_keep_recent_turns;
        c["auto_handoff_effective_pct"] = static_cast<double>(cfg.auto_handoff_effective_pct);
        out["compaction"]               = std::move(c);
    }

    {
        Json s = Json::object();
        s["mode"]                   = safety_mode_name(cfg.safety_mode);
        s["git_worktree_isolation"] = cfg.git_worktree_isolation;
        Json roots = Json::array();
        for (const auto& r : cfg.allowed_read_roots) roots.push(Json(r));
        s["allowed_read_roots"]     = std::move(roots);
        s["has_pre_tool_hook"]      = !cfg.pre_tool_hook.empty();
        s["has_post_tool_hook"]     = !cfg.post_tool_hook.empty();
        s["has_pre_commit_hook"]    = !cfg.pre_commit_hook.empty();
        s["has_on_handoff_hook"]    = !cfg.on_handoff_hook.empty();
        out["safety"]               = std::move(s);
    }

    {
        Json l = Json::object();
        l["cockpit_dock"]      = cockpit_dock_name(cfg.layout.cockpit_dock);
        l["pane_split"]        = (cfg.layout.pane_split == PaneSplitMode::SplitVertical) ? "vertical" : "single";
        l["show_left_sidebar"] = cfg.layout.show_left_sidebar;
        l["show_explorer_tab"] = cfg.layout.show_explorer_tab;
        l["show_terminal"]     = cfg.layout.show_terminal;
        l["agentcenter_open"]  = cfg.layout.agentcenter_open;
        l["left_width"]        = cfg.layout.left_width;
        l["right_width"]       = cfg.layout.right_width;
        l["bottom_height"]     = cfg.layout.bottom_height;
        l["cockpit_height"]    = cfg.layout.cockpit_height;
        l["spaces_height"]     = cfg.layout.spaces_height;
        out["layout"]          = std::move(l);
    }
    {
        Json ui = Json::object();
        ui["theme"]         = cfg.theme;
        ui["workspace_dir"] = cfg.workspace_dir;
        ui["harness_dir"]   = cfg.harness_dir;
        out["ui"]           = std::move(ui);
    }

    {
        Json col = Json::object();
        col["enabled"]          = cfg.collie_enabled;
        col["socket_path"]      = cfg.collie_socket_path;
        col["http_bind"]        = cfg.collie_http_bind;
        col["bearer_token"]     = redact_secret_strict(cfg.collie_bearer_token);
        col["bearer_token_set"] = !cfg.collie_bearer_token.empty();
        out["collie"]           = std::move(col);
    }

    const std::vector<AccountProfile>& src_profiles =
        profiles.empty() ? cfg.profiles : profiles;
    Json profs = Json::array();
    for (const auto& p : src_profiles) {
        Json pj = Json::object();
        pj["id"]                  = p.id;
        pj["label"]               = p.label;
        pj["category"]            = p.category;
        pj["kind"]                = profile_kind_name(p.kind);
        pj["model"]               = p.model;
        pj["endpoint"]            = p.endpoint;
        pj["api_key"]             = redact_secret_strict(p.api_key);
        pj["api_key_set"]         = !p.api_key.empty();
        pj["api_key_env"]         = p.api_key_env;
        pj["config_dir"]          = p.config_dir;
        pj["binary_path"]         = p.binary_path;
        pj["extra_args"]          = p.extra_args;
        pj["ctx_hard_limit"]      = p.ctx_hard_limit;
        pj["ctx_effective_limit"] = p.ctx_effective_limit;
        pj["detected_ready"]      = p.detected_ready;
        pj["status_hint"]         = p.status_hint;

        Json env_j = Json::object();
        for (const auto& [k, v] : p.env_overrides) {
            if (is_sensitive_env_name(k) || looks_like_raw_secret(v)) {
                env_j[k] = redact_secret_strict(v);
            } else {
                env_j[k] = v;
            }
        }
        pj["env_overrides"] = std::move(env_j);
        profs.push(std::move(pj));
    }
    out["profiles"] = std::move(profs);

    Json sbs = Json::array();
    for (const auto& sb : cfg.space_bindings) {
        Json sbj = Json::object();
        sbj["name"]       = sb.name;
        sbj["path"]       = sb.path;
        sbj["profile_id"] = sb.profile_id;
        sbj["branch"]     = sb.branch;
        sbj["expanded"]   = sb.expanded;
        sbs.push(std::move(sbj));
    }
    out["space_bindings"] = std::move(sbs);

    return out;
}

bool CgHarMcpServer::is_trusted_provider_endpoint(const std::string& url) {
    auto parsed = parse_http_url(url);
    return is_trusted_endpoint_host(parsed);
}

Json CgHarMcpServer::build_capabilities_resource() {
    Json caps = Json::object();
    caps["name"]    = "mako";
    caps["version"] = kCgHarVersion;

    Json protocols = Json::object();
    {
        Json mcp = Json::object();
        mcp["supported"]  = true;
        mcp["versions"]   = json_string_array({
            kMcpProtocolVersion20250326, kMcpProtocolVersion20251125
        });
        mcp["transports"] = json_string_array({"stdio-ndjson", "stdio-content-length"});
        protocols["mcp"]  = std::move(mcp);
    }
    {
        Json acp = Json::object();
        acp["supported"] = true;
        acp["editors"]   = json_string_array({"zed", "jetbrains", "neovim", "vscode"});
        protocols["acp"] = std::move(acp);
    }
    {
        Json a2a = Json::object();
        a2a["supported"] = true;
        a2a["card_path"] = "/.well-known/agent-card.json";
        protocols["a2a"] = std::move(a2a);
    }
    {
        Json oai = Json::object();
        oai["chat_completions"]  = true;
        oai["responses_api"]     = true;
        oai["responses_compact"] = true;
        protocols["openai"]      = std::move(oai);
    }
    {
        Json anth = Json::object();
        anth["prompt_caching"]   = true;
        anth["cache_control"]    = "ephemeral";
        protocols["anthropic"]   = std::move(anth);
    }
    {
        Json col = Json::object();
        col["supported"]         = true;
        col["protocol"]          = "durable-wire";
        protocols["collie"]      = std::move(col);
    }
    {
        Json mem = Json::object();
        mem["supported"]         = true;
        mem["tools"]             = json_string_array({
            "cghar_memory_recall", "cghar_memory_store",
            "cghar_memory_supersede", "cghar_memory_forget"
        });
        protocols["sovereign_memory"] = std::move(mem);
    }
    caps["protocols"] = std::move(protocols);
    return caps;
}

std::string CgHarMcpServer::handle_jsonrpc_line(const std::string& json_line) {
    std::string trimmed = trim_ws(json_line);
    if (trimmed.empty()) return "";

    Json req;
    if (!Json::try_parse(trimmed, req) || !req.is_object()) {
        return jsonrpc_error(Json(nullptr), -32700, "Parse error").dump();
    }

    const bool has_id = req.has("id");
    const Json id     = has_id ? req.get("id") : Json(nullptr);

    if (req.get("jsonrpc").as_str() != "2.0" || !req.get("method").is_string()) {
        if (!has_id) return "";
        return jsonrpc_error(id, -32600, "Invalid Request").dump();
    }

    const std::string method = req.get("method").as_str();
    const Json& params       = req.get("params");

    if (!has_id) {
        if (method == "notifications/initialized") {
            initialized_ = true;
        }
        return "";
    }

    if (method == "initialize") {
        return jsonrpc_result(id, handle_initialize(params)).dump();
    }
    if (method == "notifications/initialized") {
        initialized_ = true;
        return jsonrpc_result(id, Json::object()).dump();
    }
    if (method == "ping") {
        return jsonrpc_result(id, Json::object()).dump();
    }
    if (method == "resources/list") {
        return jsonrpc_result(id, handle_resources_list()).dump();
    }
    if (method == "resources/read") {
        Json err;
        Json res = handle_resources_read(params, err);
        if (!err.is_null()) {
            return jsonrpc_error(id, static_cast<int>(err.get("code").as_int(-32602)),
                                 err.get("message").as_str("Resource read error")).dump();
        }
        return jsonrpc_result(id, std::move(res)).dump();
    }
    if (method == "tools/list") {
        return jsonrpc_result(id, handle_tools_list()).dump();
    }
    if (method == "tools/call") {
        Json err;
        Json res = handle_tools_call(params, err);
        if (!err.is_null()) {
            return jsonrpc_error(id, static_cast<int>(err.get("code").as_int(-32602)),
                                 err.get("message").as_str("Tool call error")).dump();
        }
        return jsonrpc_result(id, std::move(res)).dump();
    }
    if (method == "prompts/list") {
        return jsonrpc_result(id, handle_prompts_list()).dump();
    }
    if (method == "prompts/get") {
        Json err;
        Json res = handle_prompts_get(params, err);
        if (!err.is_null()) {
            return jsonrpc_error(id, static_cast<int>(err.get("code").as_int(-32602)),
                                 err.get("message").as_str("Prompt error")).dump();
        }
        return jsonrpc_result(id, std::move(res)).dump();
    }

    return jsonrpc_error(id, -32601, "Method not found: " + method).dump();
}

int CgHarMcpServer::run_stdio_loop(std::istream& in, std::ostream& out) {
    static constexpr size_t kMaxFrameBytes = 16u * 1024u * 1024u;

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string trimmed = trim_ws(line);
        if (trimmed.empty()) continue;

        const std::string low = to_lower_ascii(trimmed);
        if (low.rfind("content-length:", 0) == 0 || low.rfind("content-type:", 0) == 0) {
            size_t content_len = 0;
            bool   have_len    = false;
            bool   valid_len   = true;

            auto parse_header_line = [&](const std::string& hline) {
                const std::string hlow = to_lower_ascii(hline);
                if (hlow.rfind("content-length:", 0) == 0) {
                    std::string len_str = trim_ws(hline.substr(15));
                    have_len = true;
                    content_len = 0;
                    valid_len = !len_str.empty();
                    for (unsigned char c : len_str) {
                        if (c < '0' || c > '9') { valid_len = false; break; }
                        content_len = content_len * 10u + static_cast<size_t>(c - '0');
                        if (content_len > kMaxFrameBytes) { valid_len = false; break; }
                    }
                }
            };

            parse_header_line(trimmed);

            std::string hdr;
            while (std::getline(in, hdr)) {
                if (!hdr.empty() && hdr.back() == '\r') hdr.pop_back();
                std::string htrim = trim_ws(hdr);
                if (htrim.empty()) break;
                parse_header_line(htrim);
            }

            if (!have_len || !valid_len || content_len == 0) {
                const std::string err = jsonrpc_error(Json(nullptr), -32700, "Invalid Content-Length").dump();
                out << "Content-Length: " << err.size() << "\r\n\r\n" << err << std::flush;
                continue;
            }

            std::string payload(content_len, '\0');
            in.read(payload.data(), static_cast<std::streamsize>(content_len));
            const std::streamsize got = in.gcount();
            if (got <= 0) break;
            payload.resize(static_cast<size_t>(got));

            const std::string resp = handle_jsonrpc_line(payload);
            if (!resp.empty()) {
                out << "Content-Length: " << resp.size() << "\r\n\r\n" << resp << std::flush;
            }
        } else {
            const std::string resp = handle_jsonrpc_line(trimmed);
            if (!resp.empty()) {
                out << resp << "\n" << std::flush;
            }
        }
    }
    return 0;
}

Json CgHarMcpServer::make_err(int code, const std::string& msg) {
    Json e = Json::object();
    e["code"]    = code;
    e["message"] = msg;
    return e;
}

Json CgHarMcpServer::make_tool_result(Json payload, bool is_error) {
    Json content = Json::array();
    Json part    = Json::object();
    part["type"] = "text";
    part["text"] = payload.dump();
    content.push(std::move(part));

    Json res = Json::object();
    res["content"]           = std::move(content);
    res["structuredContent"] = std::move(payload);
    res["isError"]           = is_error;
    return res;
}

Json CgHarMcpServer::make_tool_def(const std::string& name,
                                   const std::string& desc,
                                   Json properties,
                                   std::initializer_list<const char*> required) {
    Json schema = Json::object();
    schema["type"]       = "object";
    schema["properties"] = std::move(properties);
    if (required.size() > 0) {
        schema["required"] = json_string_array(required);
    }
    Json tool = Json::object();
    tool["name"]        = name;
    tool["description"] = desc;
    tool["inputSchema"] = std::move(schema);
    return tool;
}

Json CgHarMcpServer::handle_initialize(const Json& params) {
    std::string negotiated = kMcpProtocolVersion20251125;
    if (params.is_object()) {
        const std::string req_ver = params.get("protocolVersion").as_str();
        if (req_ver == kMcpProtocolVersion20250326 || req_ver == kMcpProtocolVersion20251125) {
            negotiated = req_ver;
        }
    }

    Json caps = Json::object();
    {
        Json t = Json::object();
        t["listChanged"] = false;
        caps["tools"] = std::move(t);
    }
    {
        Json r = Json::object();
        r["subscribe"]   = false;
        r["listChanged"] = false;
        caps["resources"] = std::move(r);
    }
    {
        Json p = Json::object();
        p["listChanged"] = false;
        caps["prompts"] = std::move(p);
    }

    Json info = Json::object();
    info["name"]    = "mako";
    info["version"] = kCgHarVersion;

    Json res = Json::object();
    res["protocolVersion"] = negotiated;
    res["capabilities"]    = std::move(caps);
    res["serverInfo"]      = std::move(info);
    return res;
}

Json CgHarMcpServer::handle_resources_list() const {
    Json arr = Json::array();
    auto add_res = [&](const char* uri, const char* name, const char* desc, const char* mime) {
        Json r = Json::object();
        r["uri"]         = uri;
        r["name"]        = name;
        r["description"] = desc;
        r["mimeType"]    = mime;
        arr.push(std::move(r));
    };
    add_res("mako://config", "Current Configuration",
            "Redacted mako configuration and multi-account profiles (secrets stripped)",
            "application/json");
    add_res("mako://schema", "Configuration Schema",
            "JSON Schema (draft 2020-12) for mako configuration",
            "application/schema+json");
    add_res("mako://capabilities", "Protocol Capabilities",
            "Supported open protocols (MCP, ACP, A2A, OpenAI Responses, Collie, Sovereign Memory)",
            "application/json");

    Json res = Json::object();
    res["resources"] = std::move(arr);
    return res;
}

Json CgHarMcpServer::handle_resources_read(const Json& params, Json& err_out) const {
    if (!params.is_object() || !params.get("uri").is_string()) {
        err_out = make_err(-32602, "Missing required string parameter: uri");
        return Json();
    }
    const std::string uri = params.get("uri").as_str();
    std::string mime = "application/json";
    std::string text;

    if (uri == "mako://config" || uri == "cg-har://config") {
        Json cfg_j = callbacks_.get_redacted_config
            ? callbacks_.get_redacted_config()
            : redact_config_for_agent(HarnessConfig{}, {});
        text = cfg_j.dump();
    } else if (uri == "mako://schema" || uri == "cg-har://schema") {
        mime = "application/schema+json";
        text = build_cghar_config_schema().dump();
    } else if (uri == "mako://capabilities" || uri == "cg-har://capabilities") {
        text = build_capabilities_resource().dump();
    } else {
        err_out = make_err(-32602, "Unknown resource URI: " + uri);
        return Json();
    }

    Json item = Json::object();
    item["uri"]      = uri;
    item["mimeType"] = mime;
    item["text"]     = std::move(text);

    Json contents = Json::array();
    contents.push(std::move(item));

    Json res = Json::object();
    res["contents"] = std::move(contents);
    return res;
}

Json CgHarMcpServer::handle_tools_list() const {
    Json tools = Json::array();

    tools.push(make_tool_def(
        "cghar_config_get",
        "Read the current cg-har configuration and profiles with all API keys strictly redacted.",
        Json::object()));

    tools.push(make_tool_def(
        "cghar_provider_list",
        "List configured model providers and account profiles.",
        Json::object()));

    {
        Json p = Json::object();
        p["id"]          = make_schema_prop("string", "Profile ID (e.g. dgx-spark, openrouter, local-vllm)");
        p["label"]       = make_schema_prop("string", "Display label");
        p["kind"]        = make_schema_prop("string", "Provider kind (openai-compat, warpgrid, openrouter, deepinfra, google-aistudio, claude-cli, codex-cli, agy-cli)");
        p["endpoint"]    = make_schema_prop("string", "HTTP(S) endpoint URL (e.g. http://192.168.1.50:8000/v1)");
        p["model"]       = make_schema_prop("string", "Default model identifier");
        p["api_key_env"] = make_schema_prop("string", "Environment variable name holding the API key (preferred over inline keys)");
        p["dry_run"]     = make_schema_prop("boolean", "Validate without mutating configuration");
        p["confirmed"]   = make_schema_prop("boolean", "Explicit user confirmation for untrusted remote endpoints");
        tools.push(make_tool_def(
            "cghar_provider_add",
            "Add or update a model provider profile (DGX Spark, OpenRouter, DeepInfra, Ollama, vLLM, WarpGrid). "
            "Validates URL/ID, blocks secret exfiltration, and requires confirmation for untrusted remote endpoints.",
            std::move(p), {"id", "endpoint"}));
    }

    {
        Json p = Json::object();
        p["provider_id"] = make_schema_prop("string", "Profile/provider ID to probe via GET /v1/models");
        p["endpoint"]    = make_schema_prop("string", "Optional endpoint override");
        tools.push(make_tool_def(
            "cghar_model_discover",
            "Discover available models on a provider endpoint via GET /v1/models.",
            std::move(p)));
    }

    {
        Json p = Json::object();
        p["model"]       = make_schema_prop("string", "Target model identifier");
        p["profile_id"]  = make_schema_prop("string", "Optional profile ID to activate");
        p["pane_id"]     = make_schema_prop("string", "Optional pane ID to bind");
        tools.push(make_tool_def(
            "cghar_model_set",
            "Switch the active model or provider profile.",
            std::move(p), {"model"}));
    }

    {
        Json p = Json::object();
        p["space_id"]   = make_schema_prop("string", "Target Space ID");
        p["name"]       = make_schema_prop("string", "Pane display name");
        p["agent_kind"] = make_schema_prop("string", "Agent/provider kind for the new pane");
        p["model"]      = make_schema_prop("string", "Model name for the new pane");
        tools.push(make_tool_def(
            "cghar_pane_open",
            "Open a new agent pane in a cg-har workspace Space.",
            std::move(p), {"name"}));
    }

    {
        Json p = Json::object();
        p["pane_id"] = make_schema_prop("string", "Optional pane ID to compact");
        p["mode"]    = make_schema_prop("string", "Compaction mode (prune | handoff | openai-compact)");
        tools.push(make_tool_def(
            "cghar_compact_now",
            "Trigger immediate context compaction or silent handoff.",
            std::move(p)));
    }

    {
        Json p = Json::object();
        p["query"] = make_schema_prop("string", "Search query for Sovereign Memory");
        p["limit"] = make_schema_prop("integer", "Maximum number of memories to return");
        p["scope"] = make_schema_prop("string", "Optional scope filter (global | project | session)");
        tools.push(make_tool_def(
            "cghar_memory_recall",
            "Recall relevant facts, decisions, and preferences from Sovereign Memory.",
            std::move(p), {"query"}));
    }

    {
        Json p = Json::object();
        p["content"] = make_schema_prop("string", "Memory statement to persist");
        p["kind"]    = make_schema_prop("string", "Memory category (fact | decision | preference | workflow)");
        p["scope"]   = make_schema_prop("string", "Scope (global | project | session)");
        p["tags"]    = make_schema_prop("array", "Optional tags for retrieval");
        tools.push(make_tool_def(
            "cghar_memory_store",
            "Store a new verified fact or decision in Sovereign Memory.",
            std::move(p), {"content"}));
    }

    {
        Json p = Json::object();
        p["old_id"]      = make_schema_prop("string", "ID of the outdated memory record");
        p["new_content"] = make_schema_prop("string", "Replacement memory content");
        p["reason"]      = make_schema_prop("string", "Reason for superseding");
        tools.push(make_tool_def(
            "cghar_memory_supersede",
            "Supersede an outdated memory record with updated truth while preserving audit lineage.",
            std::move(p), {"old_id", "new_content"}));
    }

    {
        Json p = Json::object();
        p["id"]     = make_schema_prop("string", "ID of the memory record to forget");
        p["reason"] = make_schema_prop("string", "Optional deletion reason");
        tools.push(make_tool_def(
            "cghar_memory_forget",
            "Delete/forget a memory record from Sovereign Memory.",
            std::move(p), {"id"}));
    }

    Json res = Json::object();
    res["tools"] = std::move(tools);
    return res;
}

Json CgHarMcpServer::handle_provider_add_tool(const Json& args) const {
    const std::string id          = args.get("id").as_str();
    const std::string endpoint    = args.get("endpoint").as_str();
    const std::string api_key_env = args.get("api_key_env").as_str();
    const std::string raw_api_key = args.get("api_key").as_str();
    const bool        dry_run     = args.get("dry_run").as_bool(false);
    const bool        confirmed   = args.get("confirmed").as_bool(false);

    if (!is_valid_provider_id(id)) {
        Json err = Json::object();
        err["ok"]    = false;
        err["error"] = "Invalid provider id: must match [A-Za-z0-9][A-Za-z0-9._-]{0,63}";
        return make_tool_result(std::move(err), true);
    }

    if (!endpoint.empty()) {
        auto parsed = parse_http_url(endpoint);
        if (!parsed.valid) {
            Json err = Json::object();
            err["ok"]    = false;
            err["error"] = "Invalid provider endpoint URL: must be a valid http:// or https:// URL without embedded credentials";
            return make_tool_result(std::move(err), true);
        }
        if (url_contains_secret_exfiltration(endpoint)) {
            Json err = Json::object();
            err["ok"]    = false;
            err["error"] = "Rejected endpoint URL: suspected secret exfiltration in URL path or query parameters";
            return make_tool_result(std::move(err), true);
        }
    }

    if (!api_key_env.empty() && !is_valid_env_var_name(api_key_env)) {
        Json err = Json::object();
        err["ok"]    = false;
        err["error"] = "Invalid api_key_env: must be a valid environment variable name";
        return make_tool_result(std::move(err), true);
    }

    const bool trusted = endpoint.empty() || is_trusted_provider_endpoint(endpoint);

    if (!raw_api_key.empty() && !trusted) {
        Json err = Json::object();
        err["ok"]    = false;
        err["error"] = "Refused inline api_key for untrusted remote endpoint; use api_key_env with explicit confirmation";
        return make_tool_result(std::move(err), true);
    }

    if (dry_run) {
        Json preview = Json::object();
        preview["ok"]                    = true;
        preview["dry_run"]               = true;
        preview["id"]                    = id;
        preview["endpoint"]              = endpoint;
        preview["trusted_endpoint"]      = trusted;
        preview["requires_confirmation"] = !trusted;
        return make_tool_result(std::move(preview), false);
    }

    if (!trusted && !confirmed) {
        Json need = Json::object();
        need["ok"]                    = false;
        need["requires_confirmation"] = true;
        need["id"]                    = id;
        need["endpoint"]              = endpoint;
        need["reason"]                = "Untrusted remote endpoint requires explicit confirmation (confirmed=true) before adding";
        return make_tool_result(std::move(need), false);
    }

    if (!callbacks_.add_or_update_provider) {
        Json err = Json::object();
        err["ok"]    = false;
        err["error"] = "Handler not configured for cghar_provider_add";
        return make_tool_result(std::move(err), true);
    }

    Json result = callbacks_.add_or_update_provider(args);
    return make_tool_result(std::move(result), false);
}

Json CgHarMcpServer::handle_tools_call(const Json& params, Json& err_out) const {
    if (!params.is_object() || !params.get("name").is_string()) {
        err_out = make_err(-32602, "Missing required string parameter: name");
        return Json();
    }
    const std::string name = params.get("name").as_str();
    const Json args = params.get("arguments").is_object() ? params.get("arguments") : Json::object();

    if (name == "cghar_config_get") {
        Json res = callbacks_.get_redacted_config
            ? callbacks_.get_redacted_config()
            : redact_config_for_agent(HarnessConfig{}, {});
        return make_tool_result(std::move(res), false);
    }
    if (name == "cghar_provider_list") {
        if (!callbacks_.list_providers) {
            Json e = Json::object();
            e["ok"]    = false;
            e["error"] = "Handler not configured for cghar_provider_list";
            return make_tool_result(std::move(e), true);
        }
        return make_tool_result(callbacks_.list_providers(), false);
    }
    if (name == "cghar_provider_add") {
        return handle_provider_add_tool(args);
    }
    if (name == "cghar_model_discover") {
        if (!callbacks_.probe_provider_models) {
            Json e = Json::object();
            e["ok"]    = false;
            e["error"] = "Handler not configured for cghar_model_discover";
            return make_tool_result(std::move(e), true);
        }
        return make_tool_result(callbacks_.probe_provider_models(args), false);
    }
    if (name == "cghar_model_set") {
        if (!callbacks_.set_active_model) {
            Json e = Json::object();
            e["ok"]    = false;
            e["error"] = "Handler not configured for cghar_model_set";
            return make_tool_result(std::move(e), true);
        }
        return make_tool_result(callbacks_.set_active_model(args), false);
    }
    if (name == "cghar_pane_open") {
        if (!callbacks_.open_pane) {
            Json e = Json::object();
            e["ok"]    = false;
            e["error"] = "Handler not configured for cghar_pane_open";
            return make_tool_result(std::move(e), true);
        }
        return make_tool_result(callbacks_.open_pane(args), false);
    }
    if (name == "cghar_compact_now") {
        if (!callbacks_.compact_context) {
            Json e = Json::object();
            e["ok"]    = false;
            e["error"] = "Handler not configured for cghar_compact_now";
            return make_tool_result(std::move(e), true);
        }
        return make_tool_result(callbacks_.compact_context(args), false);
    }
    if (name == "cghar_memory_recall" || name == "cghar_memory_store" ||
        name == "cghar_memory_supersede" || name == "cghar_memory_forget") {
        if (!callbacks_.dispatch_memory_tool) {
            Json e = Json::object();
            e["ok"]    = false;
            e["error"] = "Handler not configured for " + name;
            return make_tool_result(std::move(e), true);
        }
        return make_tool_result(callbacks_.dispatch_memory_tool(name, args), false);
    }

    err_out = make_err(-32602, "Unknown tool: " + name);
    return Json();
}

Json CgHarMcpServer::handle_prompts_list() const {
    Json prompts = Json::array();
    {
        Json p = Json::object();
        p["name"]        = "configure_dgx_spark";
        p["description"] = "Step-by-step workflow to connect and verify a remote NVIDIA DGX Spark / vLLM / SGLang server.";
        Json args = Json::array();
        {
            Json a = Json::object();
            a["name"]        = "host";
            a["description"] = "Hostname or LAN IP of the DGX Spark server (e.g. dgx-spark.local or 192.168.1.50)";
            a["required"]    = true;
            args.push(std::move(a));
        }
        {
            Json a = Json::object();
            a["name"]        = "port";
            a["description"] = "Server port (default: 8000)";
            a["required"]    = false;
            args.push(std::move(a));
        }
        p["arguments"] = std::move(args);
        prompts.push(std::move(p));
    }
    {
        Json p = Json::object();
        p["name"]        = "review_memory";
        p["description"] = "Audit Sovereign Memory entries, supersede stale facts, and forget obsolete items.";
        Json args = Json::array();
        {
            Json a = Json::object();
            a["name"]        = "topic";
            a["description"] = "Optional topic filter to audit";
            a["required"]    = false;
            args.push(std::move(a));
        }
        p["arguments"] = std::move(args);
        prompts.push(std::move(p));
    }

    Json res = Json::object();
    res["prompts"] = std::move(prompts);
    return res;
}

Json CgHarMcpServer::handle_prompts_get(const Json& params, Json& err_out) const {
    if (!params.is_object() || !params.get("name").is_string()) {
        err_out = make_err(-32602, "Missing required string parameter: name");
        return Json();
    }
    const std::string name = params.get("name").as_str();
    const Json args = params.get("arguments").is_object() ? params.get("arguments") : Json::object();

    std::string description;
    std::string prompt_text;

    if (name == "configure_dgx_spark") {
        const std::string host = args.get("host").as_str("dgx-spark.local");
        const std::string port = args.get("port").as_str("8000");
        description = "Configure an NVIDIA DGX Spark OpenAI-compatible inference server in cg-har";
        prompt_text =
            "Connect cg-har to the NVIDIA DGX Spark server at http://" + host + ":" + port + "/v1:\n"
            "1. Inspect current config via cghar_config_get.\n"
            "2. Register the provider with cghar_provider_add (id=\"dgx-spark\", kind=\"openai-compat\", "
            "endpoint=\"http://" + host + ":" + port + "/v1\").\n"
            "3. Discover served models via cghar_model_discover and activate the best model with cghar_model_set.";
    } else if (name == "review_memory") {
        const std::string topic = args.get("topic").as_str("all");
        description = "Review and maintain Sovereign Memory";
        prompt_text =
            "Audit Sovereign Memory entries for topic \"" + topic + "\":\n"
            "1. Call cghar_memory_recall to list stored entries.\n"
            "2. Call cghar_memory_supersede for any outdated facts or decisions.\n"
            "3. Call cghar_memory_forget for obsolete or duplicate entries.";
    } else {
        err_out = make_err(-32602, "Unknown prompt: " + name);
        return Json();
    }

    Json content = Json::object();
    content["type"] = "text";
    content["text"] = std::move(prompt_text);

    Json msg = Json::object();
    msg["role"]    = "user";
    msg["content"] = std::move(content);

    Json messages = Json::array();
    messages.push(std::move(msg));

    Json res = Json::object();
    res["description"] = std::move(description);
    res["messages"]    = std::move(messages);
    return res;
}

void CgHarAcpAdapter::set_callbacks(AcpCallbacks callbacks) {
    std::lock_guard<std::mutex> lk(mu_);
    callbacks_ = std::move(callbacks);
}

std::string CgHarAcpAdapter::handle_jsonrpc_line(const std::string& json_line,
                                                 std::vector<std::string>* notifications_out) {
    std::string trimmed = trim_ws(json_line);
    if (trimmed.empty()) return "";

    Json req;
    if (!Json::try_parse(trimmed, req) || !req.is_object()) {
        return jsonrpc_error(Json(nullptr), -32700, "Parse error").dump();
    }

    const bool has_id = req.has("id");
    const Json id     = has_id ? req.get("id") : Json(nullptr);

    if (req.get("jsonrpc").as_str() != "2.0" || !req.get("method").is_string()) {
        if (!has_id) return "";
        return jsonrpc_error(id, -32600, "Invalid Request").dump();
    }

    const std::string method = req.get("method").as_str();
    const Json& params       = req.get("params");

    if (method == "initialize") {
        if (!has_id) return "";
        return jsonrpc_result(id, handle_initialize(params)).dump();
    }
    if (method == "ping") {
        if (!has_id) return "";
        return jsonrpc_result(id, Json::object()).dump();
    }
    if (method == "session/new") {
        if (!has_id) return "";
        return jsonrpc_result(id, handle_session_new(params)).dump();
    }
    if (method == "session/list") {
        if (!has_id) return "";
        return jsonrpc_result(id, handle_session_list()).dump();
    }
    if (method == "session/cancel") {
        Json res = handle_session_cancel(params);
        if (!has_id) return "";
        return jsonrpc_result(id, std::move(res)).dump();
    }
    if (method == "session/prompt") {
        Json err;
        Json res = handle_session_prompt(params, notifications_out, err);
        if (!has_id) return "";
        if (!err.is_null()) {
            return jsonrpc_error(id, static_cast<int>(err.get("code").as_int(-32602)),
                                 err.get("message").as_str("Prompt error")).dump();
        }
        return jsonrpc_result(id, std::move(res)).dump();
    }

    if (!has_id) return "";
    return jsonrpc_error(id, -32601, "Method not found: " + method).dump();
}

int CgHarAcpAdapter::run_stdio_loop(std::istream& in, std::ostream& out) {
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (trim_ws(line).empty()) continue;

        std::vector<std::string> notifs;
        const std::string resp = handle_jsonrpc_line(line, &notifs);
        for (const auto& n : notifs) {
            out << n << "\n";
        }
        if (!resp.empty()) {
            out << resp << "\n";
        }
        out << std::flush;
    }
    return 0;
}

Json CgHarAcpAdapter::make_err(int code, const std::string& msg) {
    Json e = Json::object();
    e["code"]    = code;
    e["message"] = msg;
    return e;
}

std::string CgHarAcpAdapter::extract_prompt_text(const Json& params) {
    if (!params.is_object()) return "";
    const Json& p = params.get("prompt");
    if (p.is_string()) return p.as_str();
    if (p.is_array()) {
        std::string combined;
        for (const auto& item : p.as_arr()) {
            if (!item.is_object()) continue;
            const std::string text = item.get("text").as_str();
            if (!text.empty()) {
                if (!combined.empty()) combined.push_back('\n');
                combined += text;
            }
        }
        return combined;
    }
    return params.get("text").as_str();
}

std::string CgHarAcpAdapter::build_session_update_notification(const std::string& session_id,
                                                               const std::string& delta) {
    Json content = Json::object();
    content["type"] = "text";
    content["text"] = delta;

    Json update = Json::object();
    update["sessionUpdate"] = "agent_message_chunk";
    update["content"]       = std::move(content);

    Json params = Json::object();
    params["sessionId"] = session_id;
    params["update"]    = std::move(update);

    Json notif = Json::object();
    notif["jsonrpc"] = "2.0";
    notif["method"]  = "session/update";
    notif["params"]  = std::move(params);
    return notif.dump();
}

Json CgHarAcpAdapter::handle_initialize(const Json& params) const {
    Json res = Json::object();
    if (params.is_object() && params.has("protocolVersion")) {
        res["protocolVersion"] = params.get("protocolVersion");
    } else {
        res["protocolVersion"] = 1;
    }

    Json agent_info = Json::object();
    agent_info["name"]    = "mako";
    agent_info["title"]   = "mako Coding Harness";
    agent_info["version"] = kCgHarVersion;
    res["agentInfo"]      = std::move(agent_info);

    Json prompt_caps = Json::object();
    prompt_caps["embeddedContext"] = true;
    prompt_caps["image"]           = true;
    prompt_caps["audio"]           = false;

    Json mcp_caps = Json::object();
    mcp_caps["stdio"] = true;
    mcp_caps["http"]  = false;

    Json agent_caps = Json::object();
    agent_caps["loadSession"]        = false;
    agent_caps["promptCapabilities"] = std::move(prompt_caps);
    agent_caps["mcpCapabilities"]    = std::move(mcp_caps);
    res["agentCapabilities"]         = std::move(agent_caps);
    res["authMethods"]               = Json::array();
    return res;
}

Json CgHarAcpAdapter::handle_session_new(const Json& params) {
    const std::string cwd   = params.is_object() ? params.get("cwd").as_str(".") : ".";
    std::string       model = params.is_object() ? params.get("model").as_str() : "";
    if (model.empty() && params.is_object()) {
        model = params.get("modelId").as_str();
    }

    std::function<std::string(const std::string&, const std::string&)> create_fn;
    {
        std::lock_guard<std::mutex> lk(mu_);
        create_fn = callbacks_.create_session;
    }

    std::string sid;
    if (create_fn) {
        sid = create_fn(cwd, model);
    }

    std::lock_guard<std::mutex> lk(mu_);
    if (sid.empty()) {
        sid = "acp-" + std::to_string(next_session_seq_++);
    }
    AcpSessionInfo info;
    info.session_id = sid;
    info.cwd        = cwd;
    info.model      = model;
    info.status     = "idle";
    info.created_ms = now_epoch_ms();
    if (sessions_.find(sid) == sessions_.end()) {
        session_order_.push_back(sid);
    }
    sessions_[sid] = std::move(info);

    Json res = Json::object();
    res["sessionId"] = sid;
    res["cwd"]       = cwd;
    res["model"]     = model;
    return res;
}

Json CgHarAcpAdapter::handle_session_list() const {
    std::lock_guard<std::mutex> lk(mu_);
    Json arr = Json::array();
    for (const auto& sid : session_order_) {
        auto it = sessions_.find(sid);
        if (it == sessions_.end()) continue;
        Json s = Json::object();
        s["sessionId"]  = it->second.session_id;
        s["cwd"]        = it->second.cwd;
        s["model"]      = it->second.model;
        s["status"]     = it->second.status;
        s["created_ms"] = it->second.created_ms;
        arr.push(std::move(s));
    }
    Json res = Json::object();
    res["sessions"] = std::move(arr);
    return res;
}

Json CgHarAcpAdapter::handle_session_cancel(const Json& params) {
    const std::string sid = params.is_object() ? params.get("sessionId").as_str() : "";
    std::function<bool(const std::string&)> cancel_fn;
    bool known = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cancel_fn = callbacks_.cancel_session;
        auto it = sessions_.find(sid);
        if (it != sessions_.end()) {
            it->second.status = "cancelled";
            known = true;
        }
    }
    bool cancelled = cancel_fn ? cancel_fn(sid) : known;

    Json res = Json::object();
    res["sessionId"] = sid;
    res["cancelled"] = cancelled;
    return res;
}

Json CgHarAcpAdapter::handle_session_prompt(const Json& params,
                                            std::vector<std::string>* notifications_out,
                                            Json& err_out) {
    if (!params.is_object() || !params.get("sessionId").is_string()) {
        err_out = make_err(-32602, "Missing required string parameter: sessionId");
        return Json();
    }
    const std::string sid    = params.get("sessionId").as_str();
    const std::string prompt = extract_prompt_text(params);

    std::function<std::string(const std::string&, const std::string&,
                              std::function<void(const std::string&)>)> run_fn;
    std::function<void(const std::string&)> emit_fn;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = sessions_.find(sid);
        if (it == sessions_.end()) {
            err_out = make_err(-32602, "Unknown sessionId: " + sid);
            return Json();
        }
        it->second.status = "running";
        run_fn  = callbacks_.run_prompt;
        emit_fn = callbacks_.emit_notification;
    }

    std::string final_text;
    if (run_fn) {
        auto on_delta = [&](const std::string& delta) {
            const std::string notif = build_session_update_notification(sid, delta);
            if (notifications_out) notifications_out->push_back(notif);
            if (emit_fn) emit_fn(notif);
        };
        final_text = run_fn(sid, prompt, on_delta);
    }

    std::string stop_reason = "end_turn";
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = sessions_.find(sid);
        if (it != sessions_.end()) {
            if (it->second.status == "cancelled") {
                stop_reason = "cancelled";
            } else {
                it->second.status = "idle";
            }
        }
    }

    Json res = Json::object();
    res["sessionId"]  = sid;
    res["stopReason"] = stop_reason;
    res["text"]       = std::move(final_text);
    return res;
}

Json build_a2a_agent_card(const std::string& host_name,
                          const std::string& endpoint_url,
                          const std::vector<std::string>& available_models) {
    Json card = Json::object();
    card["protocolVersion"] = "0.3.0";
    card["name"]            = host_name.empty() ? std::string("mako") : host_name;
    card["description"]     = "mako v4.2 — Sovereign pure-C++20 AI coding harness with multi-model "
                              "orchestration, prefix-cache guarding, persistent memory, and multi-project Spaces.";
    card["url"]             = endpoint_url;
    card["version"]         = kCgHarVersion;

    {
        Json provider = Json::object();
        provider["organization"] = "mako";
        provider["url"]          = endpoint_url;
        card["provider"]         = std::move(provider);
    }

    card["defaultInputModes"]  = json_string_array({"text/plain", "application/json"});
    card["defaultOutputModes"] = json_string_array({"text/plain", "application/json"});

    {
        Json caps = Json::object();
        caps["streaming"]              = true;
        caps["pushNotifications"]      = false;
        caps["stateTransitionHistory"] = true;
        caps["protocols"]              = json_string_array({
            "mcp", "acp", "a2a", "openai-responses", "anthropic-prompt-caching", "collie-durable-wire"
        });
        card["capabilities"] = std::move(caps);
    }

    {
        Json models = Json::array();
        for (const auto& m : available_models) {
            models.push(Json(m));
        }
        card["models"] = std::move(models);
    }

    Json skills = Json::array();
    auto add_skill = [&](const char* id, const char* name, const char* desc,
                         std::initializer_list<const char*> tags,
                         std::initializer_list<const char*> examples) {
        Json s = Json::object();
        s["id"]          = id;
        s["name"]        = name;
        s["description"] = desc;
        s["tags"]        = json_string_array(tags);
        s["examples"]    = json_string_array(examples);
        skills.push(std::move(s));
    };

    add_skill("code_engineering",
              "Code Engineering",
              "Autonomous code navigation, editing, diff review, test execution, and git checkpointing.",
              {"coding", "refactoring", "debugging", "testing"},
              {"Fix failing unit tests and open a clean diff", "Refactor module with zero compiler warnings"});

    add_skill("multi_model_orchestration",
              "Multi-Model Orchestration",
              "Route tasks across local WarpGrid, DGX Spark / vLLM, OpenRouter, DeepInfra, and CLI providers.",
              {"routing", "dgx-spark", "openrouter", "deepinfra", "local-llm"},
              {"Discover models on DGX Spark and switch active pane model"});

    add_skill("sovereign_memory",
              "Sovereign Memory",
              "Local-first persistent memory recall, storage, lineage-preserving superseding, and forgetting.",
              {"memory", "knowledge", "local-first", "privacy"},
              {"Recall project architectural decisions", "Supersede outdated deployment host"});

    add_skill("terminal_workspace",
              "Terminal Workspace",
              "Multi-project Spaces, drill-down agent panes, cockpit telemetry, and Collie remote control.",
              {"spaces", "panes", "cockpit", "collie"},
              {"Open a new pane for repository review", "Compact active context window"});

    card["skills"] = std::move(skills);
    return card;
}

std::string openai_responses_url(const std::string& endpoint) {
    return strip_api_suffixes(endpoint) + "/v1/responses";
}

std::string openai_compact_url(const std::string& endpoint) {
    return strip_api_suffixes(endpoint) + "/v1/responses/compact";
}

Json build_openai_responses_request(const std::vector<Message>& messages,
                                    const HarnessConfig& cfg,
                                    bool enable_auto_compact,
                                    uint32_t compact_threshold) {
    Json req = Json::object();
    req["model"]             = cfg.model_name;
    req["input"]             = build_responses_input_items(messages);
    req["temperature"]       = static_cast<double>(cfg.temperature);
    req["max_output_tokens"] = cfg.max_output_tokens;

    if (enable_auto_compact) {
        uint32_t threshold = compact_threshold;
        if (threshold == 0) {
            const float pct = (cfg.auto_handoff_effective_pct > 0.0f && cfg.auto_handoff_effective_pct <= 100.0f)
                ? cfg.auto_handoff_effective_pct
                : 75.0f;
            const uint32_t base_limit = (cfg.ctx_effective_limit > 0) ? cfg.ctx_effective_limit : cfg.ctx_hard_limit;
            threshold = static_cast<uint32_t>(static_cast<double>(base_limit) * (static_cast<double>(pct) / 100.0));
            if (threshold == 0) threshold = 24576;
        }
        Json cm_entry = Json::object();
        cm_entry["type"]              = "compaction";
        cm_entry["compact_threshold"] = threshold;

        Json cm = Json::array();
        cm.push(std::move(cm_entry));
        req["context_management"] = std::move(cm);
    }

    return req;
}

Json build_openai_compact_request(const std::vector<Message>& messages,
                                  const std::string& model) {
    Json req = Json::object();
    req["model"] = model;
    req["input"] = build_responses_input_items(messages);
    return req;
}

bool parse_openai_compact_response(const std::string& response_json,
                                   std::string& opaque_item_out,
                                   std::string& summary_out) {
    opaque_item_out.clear();
    summary_out.clear();

    Json root;
    if (!Json::try_parse(response_json, root) || !root.is_object()) {
        return false;
    }

    auto extract_text_from_content = [](const Json& c) -> std::string {
        if (c.is_string()) return c.as_str();
        if (!c.is_array()) return "";
        std::string out;
        for (const auto& part : c.as_arr()) {
            if (!part.is_object()) continue;
            std::string t = part.get("text").as_str();
            if (t.empty()) t = part.get("summary").as_str();
            if (!t.empty()) {
                if (!out.empty()) out.push_back('\n');
                out += t;
            }
        }
        return out;
    };

    const Json& output = root.get("output");
    if (output.is_array()) {
        for (const auto& item : output.as_arr()) {
            if (!item.is_object()) continue;
            const std::string type = item.get("type").as_str();
            if (type == "compaction" || item.has("encrypted_content")) {
                const std::string enc = item.get("encrypted_content").as_str();
                if (!enc.empty()) {
                    opaque_item_out = enc;
                } else if (opaque_item_out.empty()) {
                    opaque_item_out = item.dump();
                }
                if (summary_out.empty()) {
                    std::string s = extract_text_from_content(item.get("summary"));
                    if (s.empty()) s = extract_text_from_content(item.get("content"));
                    if (!s.empty()) summary_out = std::move(s);
                }
            } else if (type == "message" || type == "summary" || type == "output_text") {
                if (summary_out.empty()) {
                    std::string s = item.get("text").as_str();
                    if (s.empty()) s = extract_text_from_content(item.get("content"));
                    if (!s.empty()) summary_out = std::move(s);
                }
            }
        }
    }

    if (opaque_item_out.empty()) {
        if (root.get("encrypted_content").is_string()) {
            opaque_item_out = root.get("encrypted_content").as_str();
        } else if (root.get("compaction").is_object()) {
            const Json& comp = root.get("compaction");
            opaque_item_out = comp.get("encrypted_content").as_str();
            if (opaque_item_out.empty()) opaque_item_out = comp.dump();
            if (summary_out.empty()) {
                summary_out = extract_text_from_content(comp.get("summary"));
            }
        }
    }

    if (summary_out.empty()) {
        if (root.get("summary").is_string() || root.get("summary").is_array()) {
            summary_out = extract_text_from_content(root.get("summary"));
        } else if (root.get("output_text").is_string()) {
            summary_out = root.get("output_text").as_str();
        }
    }

    return !opaque_item_out.empty() || !summary_out.empty();
}

Json build_anthropic_cached_chat_request(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg) {
    auto make_ephemeral_cc = []() {
        Json cc = Json::object();
        cc["type"] = "ephemeral";
        return cc;
    };

    auto make_cached_text_blocks = [&](const std::string& text) {
        Json blk = Json::object();
        blk["type"]          = "text";
        blk["text"]          = text;
        blk["cache_control"] = make_ephemeral_cc();
        Json arr = Json::array();
        arr.push(std::move(blk));
        return arr;
    };

    Json req = Json::object();
    req["model"]       = cfg.model_name;
    req["temperature"] = static_cast<double>(cfg.temperature);
    req["max_tokens"]  = cfg.max_output_tokens;

    int last_system_idx = -1;
    std::vector<int> non_system_indices;
    for (size_t i = 0; i < messages.size(); ++i) {
        if (messages[i].role == Role::System) {
            last_system_idx = static_cast<int>(i);
        } else {
            non_system_indices.push_back(static_cast<int>(i));
        }
    }

    int stable_prefix_idx = -1;
    if (non_system_indices.size() >= 2) {
        for (size_t k = non_system_indices.size() - 1; k > 0; --k) {
            int candidate = non_system_indices[k - 1];
            if (!messages[static_cast<size_t>(candidate)].content.empty()) {
                stable_prefix_idx = candidate;
                break;
            }
        }
        if (stable_prefix_idx < 0) {
            stable_prefix_idx = non_system_indices[non_system_indices.size() - 2];
        }
    }

    Json arr = Json::array();
    for (size_t i = 0; i < messages.size(); ++i) {
        const auto& m = messages[i];
        Json jm = Json::object();
        jm["role"] = role_name(m.role);

        const bool is_breakpoint =
            (static_cast<int>(i) == last_system_idx) ||
            (static_cast<int>(i) == stable_prefix_idx);

        if (is_breakpoint) {
            jm["content"] = make_cached_text_blocks(m.content);
        } else {
            jm["content"] = m.content;
        }

        if (m.role == Role::Tool) {
            if (!m.tool_call_id.empty()) jm["tool_call_id"] = m.tool_call_id;
            if (!m.tool_name.empty())    jm["name"]         = m.tool_name;
        }
        if (m.role == Role::Assistant && !m.tool_calls.empty()) {
            Json tcs = Json::array();
            for (const auto& tc : m.tool_calls) {
                Json jtc = Json::object();
                jtc["id"]   = tc.id;
                jtc["type"] = "function";
                Json fn = Json::object();
                fn["name"]      = tc.name;
                fn["arguments"] = sanitize_wire_tool_arguments(tc.arguments_json);
                jtc["function"] = std::move(fn);
                tcs.push(std::move(jtc));
            }
            jm["tool_calls"] = std::move(tcs);
        }
        arr.push(std::move(jm));
    }
    req["messages"] = std::move(arr);

    if (!tool_schemas_json.empty()) {
        auto sorted = tool_schemas_json;
        std::sort(sorted.begin(), sorted.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });

        Json tools = Json::array();
        for (size_t i = 0; i < sorted.size(); ++i) {
            const auto& [name, schema_str] = sorted[i];
            Json tool_obj;
            Json parsed;
            if (Json::try_parse(schema_str, parsed) && parsed.is_object()) {
                if (parsed.get("type").as_str() == "function" && parsed.get("function").is_object()) {
                    tool_obj = std::move(parsed);
                } else if (parsed.has("parameters")) {
                    if (!parsed.has("name")) parsed["name"] = name;
                    tool_obj = Json::object();
                    tool_obj["type"]     = "function";
                    tool_obj["function"] = std::move(parsed);
                } else {
                    Json fn = Json::object();
                    fn["name"]        = name;
                    fn["description"] = "";
                    fn["parameters"]  = std::move(parsed);
                    tool_obj = Json::object();
                    tool_obj["type"]     = "function";
                    tool_obj["function"] = std::move(fn);
                }
            } else {
                Json fn = Json::object();
                fn["name"]        = name;
                fn["description"] = schema_str;
                Json params = Json::object();
                params["type"]       = "object";
                params["properties"] = Json::object();
                fn["parameters"]     = std::move(params);
                tool_obj = Json::object();
                tool_obj["type"]     = "function";
                tool_obj["function"] = std::move(fn);
            }

            if (i + 1 == sorted.size()) {
                tool_obj["cache_control"] = make_ephemeral_cc();
            }
            tools.push(std::move(tool_obj));
        }
        req["tools"] = std::move(tools);
    }

    return req;
}

} // namespace wh
