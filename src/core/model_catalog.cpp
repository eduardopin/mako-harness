#include "harness/model_catalog.hpp"

#include "harness/json.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>
#include <sstream>
#include <utility>

namespace wh {

namespace {

std::vector<std::string> default_commands(bool thinking) {
    std::vector<std::string> cmds = {
        "/goal", "/compact", "/clear", "/plan", "/diff",
        "/checkpoint", "/handoff", "/model", "/mcp"
    };
    if (thinking) {
        cmds.push_back("/thinking");
    }
    return cmds;
}

std::string to_lower_ascii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string trim_ascii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool starts_with(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() &&
           s.compare(0, prefix.size(), prefix) == 0;
}

bool is_param_size_token(const std::string& tok, double& out_billions) {
    if (tok.size() < 2) return false;
    std::string t = tok;
    if (t.back() != 'b') return false;
    t.pop_back();
    if (!t.empty() && t.front() == 'a') {
        return false;
    }
    bool saw_digit = false;
    bool saw_dot = false;
    for (char c : t) {
        if (std::isdigit(static_cast<unsigned char>(c))) {
            saw_digit = true;
        } else if (c == '.' && !saw_dot) {
            saw_dot = true;
        } else {
            return false;
        }
    }
    if (!saw_digit) return false;
    try {
        out_billions = std::stod(t);
        return out_billions > 0.0;
    } catch (...) {
        return false;
    }
}

bool is_quant_or_format_token(const std::string& tok) {
    if (tok.empty()) return false;
    if (tok == "gguf" || tok == "bin" || tok == "safetensors" || tok == "mlx" ||
        tok == "awq" || tok == "gptq" || tok == "exl2" || tok == "exl3" ||
        tok == "fp16" || tok == "bf16" || tok == "fp8" || tok == "f16" || tok == "f32" ||
        tok == "mxfp4" || tok == "nvfp4" || tok == "int4" || tok == "int8" ||
        tok == "imatrix" || tok == "ud") {
        return true;
    }
    if ((starts_with(tok, "q") || starts_with(tok, "iq")) && tok.size() >= 2) {
        size_t idx = starts_with(tok, "iq") ? 2 : 1;
        if (idx < tok.size() && std::isdigit(static_cast<unsigned char>(tok[idx]))) {
            return true;
        }
    }
    return false;
}

struct ParsedModelName {
    std::string raw;
    std::string provider_prefix;
    std::string bare_raw;
    std::string bare_norm;
    std::string bare_compact;
    std::string full_norm;
    std::vector<std::string> tokens;
    bool        looks_local_file = false;
    bool        has_param_size   = false;
    double      param_billions   = 0.0;
};

std::vector<std::string> split_hyphen_tokens(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == '-') {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

std::string normalize_to_hyphens(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prev_dash = true;
    for (unsigned char uc : s) {
        char c = static_cast<char>(std::tolower(uc));
        if (std::isalnum(static_cast<unsigned char>(c))) {
            out.push_back(c);
            prev_dash = false;
        } else {
            if (!prev_dash) {
                out.push_back('-');
                prev_dash = true;
            }
        }
    }
    if (!out.empty() && out.back() == '-') out.pop_back();
    return out;
}

std::string to_compact_alnum(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char uc : s) {
        if (std::isalnum(uc)) {
            out.push_back(static_cast<char>(std::tolower(uc)));
        }
    }
    return out;
}

std::string strip_gguf_and_quant_suffixes(const std::string& lower_name, bool& saw_local_artifact) {
    std::string s = lower_name;
    static const char* kExts[] = {".gguf", ".safetensors", ".bin"};
    for (const char* ext : kExts) {
        if (ends_with(s, ext)) {
            s.resize(s.size() - std::char_traits<char>::length(ext));
            saw_local_artifact = true;
            break;
        }
    }

    std::vector<std::string> parts;
    {
        std::string cur;
        for (char c : s) {
            if (c == '-') {
                if (!cur.empty()) {
                    parts.push_back(cur);
                    cur.clear();
                }
            } else {
                cur.push_back(c);
            }
        }
        if (!cur.empty()) parts.push_back(cur);
    }

    while (parts.size() > 1 && is_quant_or_format_token(parts.back())) {
        saw_local_artifact = true;
        parts.pop_back();
    }

    std::string joined;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) joined.push_back('-');
        joined += parts[i];
    }
    return joined;
}

ParsedModelName parse_model_name(const std::string& input) {
    ParsedModelName p;
    p.raw = trim_ascii(input);
    if (p.raw.empty()) return p;

    std::string work = p.raw;
    for (char& c : work) {
        if (c == '\\') c = '/';
    }

    std::string lower_work = to_lower_ascii(work);

    const size_t first_slash = lower_work.find('/');
    const size_t last_slash  = lower_work.rfind('/');
    const bool has_ext = ends_with(lower_work, ".gguf") ||
                         ends_with(lower_work, ".bin") ||
                         ends_with(lower_work, ".safetensors");
    const bool is_fs_path =
        has_ext ||
        starts_with(lower_work, "/") ||
        starts_with(lower_work, "~/") ||
        starts_with(lower_work, "./") ||
        starts_with(lower_work, "../") ||
        (lower_work.size() >= 3 && std::isalpha(static_cast<unsigned char>(lower_work[0])) && lower_work[1] == ':' && lower_work[2] == '/') ||
        (first_slash != std::string::npos && first_slash != last_slash);

    if (is_fs_path) {
        p.looks_local_file = true;
        if (last_slash != std::string::npos) {
            lower_work = lower_work.substr(last_slash + 1);
        }
    } else if (first_slash != std::string::npos) {
        p.provider_prefix = lower_work.substr(0, first_slash);
        lower_work = lower_work.substr(first_slash + 1);
    }

    const size_t colon = lower_work.find(':');
    if (colon != std::string::npos) {
        std::string before = lower_work.substr(0, colon);
        std::string after  = lower_work.substr(colon + 1);
        double b_val = 0.0;
        if (is_param_size_token(after, b_val)) {
            lower_work = before + "-" + after;
        } else if (after == "free" || after == "nitro" || after == "floor" ||
                   after == "beta" || after == "extended" || after == "exacto" ||
                   after == "latest" || after == "online") {
            lower_work = before;
        } else {
            lower_work = before + "-" + after;
        }
    }

    bool saw_local_artifact = p.looks_local_file;
    p.bare_raw = strip_gguf_and_quant_suffixes(lower_work, saw_local_artifact);
    p.looks_local_file = saw_local_artifact;

    {
        std::string seg;
        auto check_seg = [&](const std::string& token) {
            double b = 0.0;
            if (!p.has_param_size && is_param_size_token(token, b)) {
                p.has_param_size = true;
                p.param_billions = b;
            }
        };
        for (char c : p.bare_raw) {
            if (c == '-' || c == '_' || c == ' ' || c == '/') {
                check_seg(seg);
                seg.clear();
            } else {
                seg.push_back(c);
            }
        }
        check_seg(seg);
    }

    p.bare_norm    = normalize_to_hyphens(p.bare_raw);
    p.bare_compact = to_compact_alnum(p.bare_raw);
    p.tokens       = split_hyphen_tokens(p.bare_norm);
    if (!p.provider_prefix.empty()) {
        p.full_norm = normalize_to_hyphens(p.provider_prefix) + "/" + p.bare_norm;
    } else {
        p.full_norm = p.bare_norm;
    }
    return p;
}

std::string canonical_provider_alias(const std::string& prov) {
    if (prov == "anthropic") return "anthropic";
    if (prov == "google") return "google";
    if (prov == "openai") return "openai";
    if (prov == "deepseek" || prov == "deepseek-ai") return "deepinfra";
    if (prov == "meta-llama" || prov == "meta") return "deepinfra";
    if (prov == "qwen") return "openrouter";
    if (prov == "moonshotai" || prov == "zai-org" || prov == "z-ai" || prov == "mistralai") return "openrouter";
    return prov;
}

bool is_token_boundary_prefix(const std::string& full, const std::string& prefix) {
    if (prefix.empty() || full.size() < prefix.size()) return false;
    if (full.compare(0, prefix.size(), prefix) != 0) return false;
    return full.size() == prefix.size() || full[prefix.size()] == '-';
}

bool has_token(const std::vector<std::string>& toks, const std::string& target) {
    return std::find(toks.begin(), toks.end(), target) != toks.end();
}

ModelSpec make_family_fallback_spec(const ParsedModelName& q) {
    ModelSpec s;
    s.id = q.raw.empty() ? "generic/unknown" : q.raw;
    s.family = "generic";
    s.provider_hint = q.looks_local_file ? "local" : (q.provider_prefix.empty() ? "local" : "openrouter");
    s.context_window = 65536;
    s.effective_sweet_spot = 32768;
    s.supports_prompt_cache = true;
    s.supports_tools = true;
    s.supports_thinking = false;
    s.cache_read_multiplier = 0.1f;
    s.compact_trigger_pct = 75.0f;

    const std::string& b = q.bare_norm;
    const std::string& p = q.provider_prefix;

    if (b.find("claude") != std::string::npos || p == "anthropic") {
        s.family = "claude";
        s.provider_hint = "anthropic";
        s.context_window = 200000;
        s.effective_sweet_spot = 81920;
        s.supports_thinking = true;
        s.cache_read_multiplier = 0.1f;
    } else if (b.find("gemini") != std::string::npos) {
        s.family = "gemini";
        s.provider_hint = "google";
        s.context_window = 1048576;
        s.effective_sweet_spot = 131072;
        s.supports_thinking = true;
        s.cache_read_multiplier = 0.25f;
    } else if (b.find("gemma") != std::string::npos) {
        s.family = "gemma";
        s.provider_hint = q.looks_local_file ? "local" : "deepinfra";
        s.context_window = 131072;
        s.effective_sweet_spot = 32768;
        s.cache_read_multiplier = 0.25f;
        s.compact_trigger_pct = 72.0f;
    } else if (b.find("gpt") != std::string::npos ||
               has_token(q.tokens, "o1") || has_token(q.tokens, "o3") || has_token(q.tokens, "o4") ||
               p == "openai") {
        s.family = "gpt";
        s.provider_hint = "openai";
        s.context_window = 200000;
        s.effective_sweet_spot = 96000;
        s.supports_thinking = true;
        s.cache_read_multiplier = 0.1f;
    } else if (b.find("deepseek") != std::string::npos || p == "deepseek" || p == "deepseek-ai") {
        s.family = "deepseek";
        s.provider_hint = q.looks_local_file ? "local" : "deepinfra";
        s.context_window = 131072;
        s.effective_sweet_spot = 65536;
        s.supports_thinking = (b.find("r1") != std::string::npos || b.find("reason") != std::string::npos);
        s.cache_read_multiplier = 0.1f;
    } else if (b.find("qwen") != std::string::npos || p == "qwen") {
        s.family = "qwen";
        s.provider_hint = q.looks_local_file ? "local" : "openrouter";
        s.context_window = 131072;
        s.effective_sweet_spot = 49152;
        s.supports_thinking = (b.find("qwen3") != std::string::npos || b.find("qwq") != std::string::npos);
        s.cache_read_multiplier = 0.1f;
    } else if (b.find("llama") != std::string::npos || p == "meta-llama" || p == "meta") {
        s.family = "llama";
        s.provider_hint = q.looks_local_file ? "local" : "deepinfra";
        s.context_window = 131072;
        s.effective_sweet_spot = 65536;
        s.cache_read_multiplier = 0.1f;
    } else if (b.find("kimi") != std::string::npos || p == "moonshotai") {
        s.family = "kimi";
        s.provider_hint = "openrouter";
        s.context_window = 131072;
        s.effective_sweet_spot = 65536;
        s.supports_thinking = (b.find("think") != std::string::npos);
        s.cache_read_multiplier = 0.1f;
    } else if (b.find("glm") != std::string::npos || p == "zai-org" || p == "z-ai") {
        s.family = "glm";
        s.provider_hint = "openrouter";
        s.context_window = 131072;
        s.effective_sweet_spot = 65536;
        s.supports_thinking = true;
        s.cache_read_multiplier = 0.1f;
    } else if (b.find("mistral") != std::string::npos || b.find("devstral") != std::string::npos ||
               b.find("codestral") != std::string::npos || b.find("mixtral") != std::string::npos ||
               p == "mistralai") {
        s.family = "mistral";
        s.provider_hint = "openrouter";
        s.context_window = 131072;
        s.effective_sweet_spot = 65536;
        s.cache_read_multiplier = 0.1f;
    } else if (b.find("phi") != std::string::npos) {
        s.family = "phi";
        s.provider_hint = "local";
        s.context_window = 32768;
        s.effective_sweet_spot = 16384;
        s.supports_thinking = (b.find("reason") != std::string::npos);
        s.compact_trigger_pct = 70.0f;
    }

    if (q.has_param_size) {
        if (q.param_billions <= 9.5) {
            if (q.provider_prefix.empty() || q.looks_local_file) s.provider_hint = "local";
            s.context_window = std::min<uint32_t>(s.context_window, 65536);
            s.effective_sweet_spot = std::min<uint32_t>(s.effective_sweet_spot, 24576);
            s.compact_trigger_pct = 70.0f;
        } else if (q.param_billions <= 16.5) {
            if (q.provider_prefix.empty() || q.looks_local_file) s.provider_hint = "local";
            s.effective_sweet_spot = std::min<uint32_t>(s.effective_sweet_spot, 32768);
            s.compact_trigger_pct = 70.0f;
        } else if (q.param_billions <= 35.0) {
            s.effective_sweet_spot = std::min<uint32_t>(s.effective_sweet_spot, 49152);
            s.compact_trigger_pct = 72.0f;
        }
    } else if (q.looks_local_file) {
        s.provider_hint = "local";
        s.effective_sweet_spot = std::min<uint32_t>(s.effective_sweet_spot, 32768);
        s.compact_trigger_pct = 70.0f;
    }

    if (s.effective_sweet_spot > s.context_window) {
        s.effective_sweet_spot = s.context_window;
    }
    s.supported_commands = default_commands(s.supports_thinking);
    return s;
}

} // namespace

const std::vector<ModelSpec>& builtin_model_catalog() {
    static const std::vector<ModelSpec> kCatalog = []() {
        auto make = [](const char* id,
                       const char* family,
                       const char* provider_hint,
                       uint32_t ctx_window,
                       uint32_t sweet_spot,
                       bool cache,
                       bool tools,
                       bool thinking,
                       float cache_mult,
                       float trigger_pct) -> ModelSpec {
            ModelSpec m;
            m.id = id;
            m.family = family;
            m.provider_hint = provider_hint;
            m.context_window = ctx_window;
            m.effective_sweet_spot = sweet_spot;
            m.supports_prompt_cache = cache;
            m.supports_tools = tools;
            m.supports_thinking = thinking;
            m.cache_read_multiplier = cache_mult;
            m.compact_trigger_pct = trigger_pct;
            m.supported_commands = default_commands(thinking);
            return m;
        };

        std::vector<ModelSpec> v;
        v.reserve(44);

        v.push_back(make("anthropic/claude-opus-4-6",   "claude", "anthropic", 200000,  96000, true, true, true,  0.10f, 75.0f));
        v.push_back(make("anthropic/claude-sonnet-4-6", "claude", "anthropic", 200000,  96000, true, true, true,  0.10f, 75.0f));
        v.push_back(make("anthropic/claude-haiku-4-5",  "claude", "anthropic", 200000,  65536, true, true, true,  0.10f, 75.0f));
        v.push_back(make("anthropic/claude-3.7-sonnet", "claude", "anthropic", 200000,  81920, true, true, true,  0.10f, 75.0f));
        v.push_back(make("anthropic/claude-3.5-sonnet", "claude", "anthropic", 200000,  81920, true, true, false, 0.10f, 75.0f));

        v.push_back(make("google/gemini-4-neon",        "gemini", "google",   1048576, 131072, true, true, true,  0.25f, 75.0f));
        v.push_back(make("google/gemini-3.5-flash-lite","gemini", "google",   1048576,  98304, true, true, true,  0.25f, 75.0f));
        v.push_back(make("google/gemini-2.5-pro",       "gemini", "google",   1048576, 131072, true, true, true,  0.25f, 75.0f));
        v.push_back(make("google/gemini-2.5-flash",     "gemini", "google",   1048576,  98304, true, true, true,  0.25f, 75.0f));
        v.push_back(make("google/gemini-2.5-flash-lite","gemini", "google",   1048576,  65536, true, true, false, 0.25f, 75.0f));

        v.push_back(make("openai/gpt-5.6",              "gpt",    "openai",    400000, 128000, true, true, true,  0.10f, 75.0f));
        v.push_back(make("openai/gpt-5.4",              "gpt",    "openai",    400000, 128000, true, true, true,  0.10f, 75.0f));
        v.push_back(make("openai/gpt-5",                "gpt",    "openai",    400000, 112000, true, true, true,  0.10f, 75.0f));
        v.push_back(make("openai/o3",                   "gpt",    "openai",    200000,  81920, true, true, true,  0.10f, 75.0f));
        v.push_back(make("openai/o4-mini",              "gpt",    "openai",    200000,  81920, true, true, true,  0.10f, 75.0f));
        v.push_back(make("openai/gpt-4.1",              "gpt",    "openai",   1047576, 128000, true, true, false, 0.10f, 75.0f));
        v.push_back(make("openai/gpt-4.1-mini",         "gpt",    "openai",   1047576,  96000, true, true, false, 0.10f, 75.0f));

        v.push_back(make("deepseek-ai/DeepSeek-V4.1",              "deepseek", "deepinfra", 163840, 81920, true, true, true,  0.10f, 75.0f));
        v.push_back(make("deepseek-ai/DeepSeek-V3.2",              "deepseek", "deepinfra", 163840, 81920, true, true, true,  0.10f, 75.0f));
        v.push_back(make("deepseek-ai/DeepSeek-V3",                "deepseek", "deepinfra", 131072, 65536, true, true, false, 0.10f, 75.0f));
        v.push_back(make("deepseek-ai/DeepSeek-R1",                "deepseek", "deepinfra", 131072, 65536, true, true, true,  0.10f, 75.0f));
        v.push_back(make("deepseek-ai/DeepSeek-R1-Distill-Llama-8B","deepseek","local",      65536, 24576, true, true, true,  0.10f, 70.0f));
        v.push_back(make("deepseek-ai/DeepSeek-R1-Distill-Qwen-14B","deepseek","local",      65536, 32768, true, true, true,  0.10f, 70.0f));

        v.push_back(make("Qwen/Qwen3-Coder-480B-A35B-Instruct", "qwen", "openrouter", 262144, 98304, true, true, false, 0.10f, 75.0f));
        v.push_back(make("Qwen/Qwen3-235B-A22B",                "qwen", "deepinfra",  131072, 65536, true, true, true,  0.10f, 75.0f));
        v.push_back(make("Qwen/Qwen3-32B",                      "qwen", "deepinfra",  131072, 49152, true, true, true,  0.10f, 72.0f));
        v.push_back(make("Qwen/Qwen3-14B",                      "qwen", "local",      131072, 32768, true, true, true,  0.10f, 70.0f));
        v.push_back(make("Qwen/Qwen3-8B",                       "qwen", "local",       65536, 24576, true, true, true,  0.10f, 70.0f));
        v.push_back(make("Qwen/Qwen2.5-Coder-32B-Instruct",     "qwen", "deepinfra",  131072, 49152, true, true, false, 0.10f, 72.0f));
        v.push_back(make("Qwen/Qwen2.5-Coder-7B-Instruct",      "qwen", "local",       65536, 24576, true, true, false, 0.10f, 70.0f));

        v.push_back(make("meta-llama/Llama-4-Maverick-17B-128E-Instruct", "llama", "deepinfra", 1048576, 131072, true, true, false, 0.10f, 75.0f));
        v.push_back(make("meta-llama/Llama-4-Scout-17B-16E-Instruct",     "llama", "deepinfra", 1048576, 131072, true, true, false, 0.10f, 75.0f));
        v.push_back(make("meta-llama/Llama-3.3-70B-Instruct",             "llama", "deepinfra",  131072,  65536, true, true, false, 0.10f, 75.0f));
        v.push_back(make("meta-llama/Llama-3.1-8B-Instruct",              "llama", "local",      131072,  24576, true, true, false, 0.10f, 70.0f));

        v.push_back(make("moonshotai/Kimi-K2-Instruct", "kimi", "openrouter", 131072, 65536, true, true, false, 0.10f, 75.0f));
        v.push_back(make("moonshotai/Kimi-K2-Thinking", "kimi", "openrouter", 262144, 98304, true, true, true,  0.10f, 75.0f));

        v.push_back(make("zai-org/GLM-4.5",     "glm", "openrouter", 131072, 65536, true, true, true, 0.10f, 75.0f));
        v.push_back(make("zai-org/GLM-4.5-Air", "glm", "openrouter", 131072, 49152, true, true, true, 0.10f, 72.0f));

        v.push_back(make("mistralai/Mistral-Large-2411",  "mistral", "openrouter", 131072, 65536, true, true, false, 0.10f, 75.0f));
        v.push_back(make("mistralai/Devstral-Small-2505", "mistral", "openrouter", 131072, 49152, true, true, false, 0.10f, 72.0f));

        v.push_back(make("google/gemma-3-27b-it", "gemma", "deepinfra", 131072, 49152, true, true, false, 0.25f, 72.0f));
        v.push_back(make("google/gemma-3-12b-it", "gemma", "local",     131072, 32768, true, true, false, 0.25f, 70.0f));

        v.push_back(make("microsoft/phi-4",           "phi", "local", 16384, 12288, true, false, false, 0.10f, 70.0f));
        v.push_back(make("microsoft/Phi-4-reasoning", "phi", "local", 32768, 16384, true, true,  true,  0.10f, 70.0f));

        return v;
    }();
    return kCatalog;
}

ModelSpec lookup_model_spec(const std::string& model_name) {
    const ParsedModelName q = parse_model_name(model_name);
    if (q.bare_norm.empty()) {
        return make_family_fallback_spec(q);
    }

    const auto& catalog = builtin_model_catalog();
    struct IndexedEntry {
        ParsedModelName parsed;
    };
    static const std::vector<IndexedEntry> kIndex = [&]() {
        std::vector<IndexedEntry> idx;
        idx.reserve(catalog.size());
        for (const auto& m : catalog) {
            idx.push_back(IndexedEntry{parse_model_name(m.id)});
        }
        return idx;
    }();

    int    best_score = 0;
    size_t best_idx   = 0;
    bool   found      = false;

    const std::string q_prov_alias = canonical_provider_alias(q.provider_prefix);

    for (size_t i = 0; i < catalog.size(); ++i) {
        const auto& c = kIndex[i].parsed;
        int score = 0;

        if (!q.provider_prefix.empty() && q.full_norm == c.full_norm) {
            score = 10000;
        } else if (q.bare_norm == c.bare_norm) {
            score = 9000;
        } else if (!q.bare_compact.empty() && q.bare_compact == c.bare_compact) {
            score = 8500;
        } else if (q.bare_norm.size() >= 3 && is_token_boundary_prefix(c.bare_norm, q.bare_norm)) {
            const int extra_len = static_cast<int>(c.bare_norm.size() - q.bare_norm.size());
            score = 7800 + static_cast<int>(q.bare_norm.size()) * 10 - extra_len;
        } else if (q.bare_compact.size() >= 4 &&
                   c.bare_compact.size() > q.bare_compact.size() &&
                   c.bare_compact.compare(0, q.bare_compact.size(), q.bare_compact) == 0 &&
                   !std::isdigit(static_cast<unsigned char>(c.bare_compact[q.bare_compact.size()]))) {
            const int extra_len = static_cast<int>(c.bare_compact.size() - q.bare_compact.size());
            score = 7600 + static_cast<int>(q.bare_compact.size()) * 10 - extra_len;
        } else {
            if (q.tokens.size() >= 2) {
                size_t ci = 0;
                size_t matched = 0;
                for (const auto& qt : q.tokens) {
                    while (ci < c.tokens.size() && c.tokens[ci] != qt) {
                        ++ci;
                    }
                    if (ci < c.tokens.size()) {
                        ++matched;
                        ++ci;
                    }
                }
                if (matched == q.tokens.size()) {
                    const int extra_toks = static_cast<int>(c.tokens.size() - matched);
                    score = 7300 + static_cast<int>(matched) * 120 - extra_toks * 20;
                }
            }
            if (score == 0 && c.bare_norm.size() >= 3 && is_token_boundary_prefix(q.bare_norm, c.bare_norm)) {
                const int extra_toks = static_cast<int>(q.tokens.size() > c.tokens.size() ? q.tokens.size() - c.tokens.size() : 0);
                score = 7000 + static_cast<int>(c.tokens.size()) * 120 - extra_toks * 150;
            } else if (score == 0 && c.bare_norm.size() == 2 && is_token_boundary_prefix(q.bare_norm, c.bare_norm)) {
                score = 6800 - static_cast<int>(q.bare_norm.size() - c.bare_norm.size());
            }
        }

        if (score > 0) {
            if (!q_prov_alias.empty() && q_prov_alias == catalog[i].provider_hint) {
                score += 50;
            }
            if (!found || score > best_score) {
                best_score = score;
                best_idx = i;
                found = true;
            }
        }
    }

    if (found) {
        return catalog[best_idx];
    }
    return make_family_fallback_spec(q);
}

TokenBudgetPlan compute_optimal_token_budget(const std::string& model_name,
                                             uint32_t user_hard_override,
                                             uint32_t user_eff_override) {
    const ModelSpec spec = lookup_model_spec(model_name);

    TokenBudgetPlan plan;
    plan.hard_ctx = (user_hard_override > 0) ? user_hard_override : spec.context_window;
    plan.hard_ctx = std::max<uint32_t>(plan.hard_ctx, 4096);

    if (user_eff_override > 0) {
        plan.effective_ctx = std::min<uint32_t>(user_eff_override, plan.hard_ctx);
        plan.effective_ctx = std::max<uint32_t>(plan.effective_ctx, std::min<uint32_t>(2048, plan.hard_ctx));
    } else {
        uint32_t sweet = spec.effective_sweet_spot;
        if (sweet > plan.hard_ctx) {
            sweet = std::max<uint32_t>(2048, (plan.hard_ctx * 3u) / 4u);
        }
        plan.effective_ctx = std::min<uint32_t>(sweet, plan.hard_ctx);
    }

    if (plan.effective_ctx <= 24576) {
        plan.prune_threshold = 900;
    } else if (plan.effective_ctx <= 49152) {
        plan.prune_threshold = 1200;
    } else if (plan.effective_ctx <= 98304) {
        plan.prune_threshold = 1800;
    } else {
        plan.prune_threshold = 2400;
    }

    plan.auto_handoff_pct = std::clamp(spec.compact_trigger_pct, 60.0f, 85.0f);
    if (plan.effective_ctx <= 24576) {
        plan.auto_handoff_pct = std::min(plan.auto_handoff_pct, 70.0f);
    }

    uint32_t target = plan.effective_ctx / 5u;
    target = std::clamp<uint32_t>(target, 2048u, 24576u);
    if (target >= plan.effective_ctx / 2u) {
        target = std::max<uint32_t>(1024u, plan.effective_ctx / 3u);
    }
    plan.target_post_compact_tokens = target;

    std::ostringstream oss;
    oss << spec.id << " (family=" << spec.family
        << ", hard=" << plan.hard_ctx
        << ", effective=" << plan.effective_ctx
        << ", trigger=" << static_cast<int>(std::round(plan.auto_handoff_pct)) << "%"
        << ", prune>" << plan.prune_threshold << "t)";
    if (user_hard_override > 0 || user_eff_override > 0) {
        oss << " [user override applied]";
    } else if (plan.effective_ctx < plan.hard_ctx) {
        oss << " [cost-saving sweet spot prevents context rot]";
    }
    plan.rationale = oss.str();
    return plan;
}

std::vector<ModelSpec> parse_openai_models_json(const std::string& json_body,
                                                const std::string& provider_hint) {
    std::vector<ModelSpec> out;
    Json root;
    if (!Json::try_parse(json_body, root)) {
        return out;
    }

    const std::vector<Json>* list = nullptr;
    if (root.is_object()) {
        if (root.get("data").is_array()) {
            list = &root.get("data").as_arr();
        } else if (root.get("models").is_array()) {
            list = &root.get("models").as_arr();
        }
    } else if (root.is_array()) {
        list = &root.as_arr();
    }
    if (!list) return out;

    std::set<std::string> seen;
    out.reserve(list->size());

    auto extract_ctx = [](const Json& item) -> uint32_t {
        const char* direct_keys[] = {"context_length", "context_window", "max_model_len", "max_context_length"};
        for (const char* k : direct_keys) {
            if (item.get(k).is_number()) {
                int64_t v = item.get(k).as_int(0);
                if (v > 0) return static_cast<uint32_t>(v);
            }
        }
        if (item.get("top_provider").is_object()) {
            int64_t v = item.get("top_provider").get("context_length").as_int(0);
            if (v > 0) return static_cast<uint32_t>(v);
        }
        if (item.get("metadata").is_object()) {
            const auto& md = item.get("metadata");
            for (const char* k : direct_keys) {
                if (md.get(k).is_number()) {
                    int64_t v = md.get(k).as_int(0);
                    if (v > 0) return static_cast<uint32_t>(v);
                }
            }
        }
        return 0;
    };

    for (const auto& item : *list) {
        if (!item.is_object()) continue;
        std::string id = item.get("id").as_str();
        if (id.empty()) id = item.get("name").as_str();
        if (id.empty() || !seen.insert(id).second) continue;

        ModelSpec spec = lookup_model_spec(id);
        spec.id = id;
        if (!provider_hint.empty()) {
            spec.provider_hint = provider_hint;
        }

        const uint32_t reported_ctx = extract_ctx(item);
        if (reported_ctx > 0) {
            spec.context_window = reported_ctx;
            if (spec.effective_sweet_spot > spec.context_window) {
                spec.effective_sweet_spot = std::max<uint32_t>(4096u, (spec.context_window * 3u) / 4u);
                if (spec.effective_sweet_spot > spec.context_window) {
                    spec.effective_sweet_spot = spec.context_window;
                }
            } else if (spec.family == "generic") {
                uint32_t cap = (reported_ctx >= 262144u) ? 131072u
                             : (reported_ctx >= 131072u) ? 65536u
                                                         : (reported_ctx * 3u) / 4u;
                spec.effective_sweet_spot = std::clamp<uint32_t>(cap, std::min<uint32_t>(4096u, reported_ctx), reported_ctx);
            }
        }

        if (item.get("supported_parameters").is_array() && !item.get("supported_parameters").as_arr().empty()) {
            bool has_tools = false;
            bool has_thinking = false;
            for (const auto& p : item.get("supported_parameters").as_arr()) {
                const std::string ps = to_lower_ascii(p.as_str());
                if (ps == "tools" || ps == "tool_choice") has_tools = true;
                if (ps == "reasoning" || ps == "include_reasoning") has_thinking = true;
            }
            spec.supports_tools = has_tools;
            if (has_thinking) spec.supports_thinking = true;
            spec.supported_commands = default_commands(spec.supports_thinking);
        }

        out.push_back(std::move(spec));
    }
    return out;
}

} // namespace wh
