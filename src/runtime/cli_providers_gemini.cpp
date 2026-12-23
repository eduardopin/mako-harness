#include "cli_providers_internal.hpp"
#include "harness/config.hpp"
#include "harness/http_client.hpp"
#include "harness/platform.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>

namespace wh {

using namespace cloud_detail;

// =============================================================================
// 3. GoogleVertexGeminiNativeProvider (Gemini API key OR Official Vertex AI ADC)
// =============================================================================
std::string GoogleVertexGeminiNativeProvider::lookup_setting(const std::string& key) const {
    auto it = profile_.env_overrides.find(key);
    if (it != profile_.env_overrides.end() && !it->second.empty()) {
        return it->second;
    }
    const char* v = std::getenv(key.c_str());
    return (v && *v) ? std::string(v) : std::string{};
}

std::string GoogleVertexGeminiNativeProvider::resolve_api_key(const HarnessConfig& cfg) const {
    std::string key = resolve_profile_api_key(profile_);
    if (key.empty() && profile_.api_key.empty() && profile_.api_key_env.empty()) {
        key = lookup_setting("GEMINI_API_KEY");
        if (key.empty()) key = lookup_setting("GOOGLE_API_KEY");
        if (key.empty()) key = cfg.api_key;
    }
    return key;
}

GoogleAuthMode GoogleVertexGeminiNativeProvider::resolve_auth_mode(const HarnessConfig& cfg) const {
    if (auth_mode_ != GoogleAuthMode::Auto) return auth_mode_;

    const std::string ep_low = to_lower_str(profile_.endpoint);
    if (ep_low.find("aiplatform.googleapis.com") != std::string::npos) {
        return GoogleAuthMode::VertexAIAdc;
    }
    const std::string tag = to_lower_str(lookup_setting("MAKO_NATIVE_PROVIDER"));
    if (tag == "vertex-gemini" || tag == "google-vertex") {
        return GoogleAuthMode::VertexAIAdc;
    }
    const bool has_project = !lookup_setting("GOOGLE_CLOUD_PROJECT").empty() ||
                             !lookup_setting("VERTEX_PROJECT").empty();
    if (adc_token_provider_ && has_project) {
        return GoogleAuthMode::VertexAIAdc;
    }
    if (!resolve_api_key(cfg).empty()) {
        return GoogleAuthMode::GeminiApiKey;
    }
    if (has_project || !lookup_setting("GOOGLE_APPLICATION_CREDENTIALS").empty()) {
        return GoogleAuthMode::VertexAIAdc;
    }
    return GoogleAuthMode::GeminiApiKey;
}

std::string GoogleVertexGeminiNativeProvider::resolve_official_adc_access_token(
    const AccountProfile& profile,
    std::string& err_out) {
    err_out.clear();

    // Verify official documented Google Application Default Credentials exist before invoking gcloud.
    std::string gac_path;
    if (auto it = profile.env_overrides.find("GOOGLE_APPLICATION_CREDENTIALS");
        it != profile.env_overrides.end() && !it->second.empty()) {
        gac_path = expand_home_dir(it->second);
    } else if (const char* v = std::getenv("GOOGLE_APPLICATION_CREDENTIALS"); v && *v) {
        gac_path = expand_home_dir(v);
    }

    const std::string default_adc = expand_home_dir("~/.config/gcloud/application_default_credentials.json");
    std::error_code ec;
    const bool has_adc_file =
        (!gac_path.empty() && std::filesystem::exists(gac_path, ec)) ||
        (!default_adc.empty() && std::filesystem::exists(default_adc, ec));

    std::string gcloud_bin;
    if (auto it = profile.env_overrides.find("MAKO_GCLOUD_BIN");
        it != profile.env_overrides.end() && !it->second.empty()) {
        gcloud_bin = it->second;
    } else {
        gcloud_bin = find_executable_in_path("gcloud");
    }

    if (gcloud_bin.empty()) {
        err_out = "Google Vertex AI ADC requires 'gcloud' CLI (run 'gcloud auth application-default login') "
                  "or configure GEMINI_API_KEY for Gemini AI Studio API";
        return "";
    }
    if (!has_adc_file) {
        err_out = "Google Application Default Credentials not found "
                  "(set GOOGLE_APPLICATION_CREDENTIALS or run 'gcloud auth application-default login')";
        return "";
    }

    IsolatedEnv env = build_isolated_env(profile);
    if (!gac_path.empty()) {
        env.set_vars["GOOGLE_APPLICATION_CREDENTIALS"] = gac_path;
    }

    std::string token;
    auto res = run_subprocess_streaming(
        gcloud_bin,
        {"auth", "application-default", "print-access-token"},
        env,
        "",
        [&](const std::string& line) -> bool {
            std::string t = trim_ws(line);
            if (!t.empty() && token.empty()) token = std::move(t);
            return true;
        },
        15000);

    if (!res.error.empty() || token.empty()) {
        err_out = "Failed to obtain Google Vertex AI ADC access token via "
                  "'gcloud auth application-default print-access-token': " +
                  (res.error.empty() ? std::string("empty token") : res.error);
        return "";
    }
    return token;
}

namespace {

std::string extract_gemini_part_thought_signature(const Json& part) {
    if (!part.is_object()) return {};
    if (part.get("thoughtSignature").is_string() && !part.get("thoughtSignature").as_str().empty()) {
        return part.get("thoughtSignature").as_str();
    }
    if (part.get("thought_signature").is_string() && !part.get("thought_signature").as_str().empty()) {
        return part.get("thought_signature").as_str();
    }
    return {};
}

// Unified Gemini GenerateContentResponse parser for both streaming SSE chunks and non-streaming JSON.
// Captures thoughtSignature (or thought_signature) from functionCall parts and sibling thought parts.
bool parse_gemini_generate_content_response(
    const Json& obj,
    int& call_seq,
    std::string& pending_thought_sig,
    bool& saw_any_tool_call,
    ProviderChunk& chunk,
    bool& should_emit,
    std::string& err_out) {
    should_emit = false;
    if (!obj.is_object()) return true;

    if (obj.get("error").is_object()) {
        int code = static_cast<int>(obj.get("error").get("code").as_int(0));
        err_out = extract_http_error_message(code, obj.dump());
        return false;
    }

    if (obj.get("candidates").is_array() && !obj.get("candidates").as_arr().empty()) {
        const Json& c0 = obj.get("candidates").as_arr()[0];
        if (c0.get("content").is_object() && c0.get("content").get("parts").is_array()) {
            const auto& parts_arr = c0.get("content").get("parts").as_arr();
            // Pre-scan non-functionCall parts (e.g. sibling thought part) for thoughtSignature
            for (const auto& part : parts_arr) {
                if (!part.is_object() || part.get("functionCall").is_object()) continue;
                std::string sig = extract_gemini_part_thought_signature(part);
                if (!sig.empty()) {
                    pending_thought_sig = std::move(sig);
                }
            }
            for (const auto& part : parts_arr) {
                if (!part.is_object()) continue;
                if (part.get("text").is_string()) {
                    if (part.get("thought").as_bool(false)) {
                        chunk.reasoning_delta += part.get("text").as_str();
                    } else {
                        chunk.content_delta += part.get("text").as_str();
                    }
                    should_emit = true;
                }
                if (part.get("functionCall").is_object()) {
                    const Json& fc = part.get("functionCall");
                    ToolCall tc;
                    if (fc.get("id").is_string() && !fc.get("id").as_str().empty()) {
                        tc.id = fc.get("id").as_str();
                    } else {
                        tc.id = "gemini_call_" + std::to_string(++call_seq);
                    }
                    tc.name = fc.get("name").as_str();
                    tc.arguments_json = fc.has("args") ? fc.get("args").dump() : "{}";
                    std::string part_sig = extract_gemini_part_thought_signature(part);
                    if (!part_sig.empty()) {
                        tc.thought_signature = std::move(part_sig);
                    } else if (!pending_thought_sig.empty()) {
                        tc.thought_signature = pending_thought_sig;
                        pending_thought_sig.clear();
                    }
                    chunk.tool_calls.push_back(std::move(tc));
                    saw_any_tool_call = true;
                    should_emit = true;
                }
            }
        }
        if (c0.get("finishReason").is_string() && !c0.get("finishReason").as_str().empty()) {
            std::string fr = c0.get("finishReason").as_str();
            if (fr == "MAX_TOKENS") {
                for (auto& tc : chunk.tool_calls) {
                    if (tc.name.empty()) tc.name = "unknown_tool";
                    tag_truncated_tool_call(tc);
                }
                fr = "length";
            } else if (fr == "STOP") {
                fr = (chunk.tool_calls.empty() && !saw_any_tool_call) ? "stop" : "tool_calls";
            }
            chunk.finish_reason = std::move(fr);
            should_emit = true;
        }
    }

    if (obj.get("usageMetadata").is_object()) {
        if (cli_detail::parse_usage_json(obj.get("usageMetadata"), chunk.usage, false)) {
            chunk.has_usage = true;
            should_emit = true;
        }
    }
    return true;
}

} // namespace

Json GoogleVertexGeminiNativeProvider::build_generate_content_request_json(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const CompletionOptions& opts) {
    Json req = Json::object();

    std::string sys_text;
    Json contents = Json::array();
    std::map<std::string, std::string> call_id_to_name;

    for (size_t i = 0; i < messages.size(); ++i) {
        const Message& m = messages[i];
        if (m.role == Role::System) {
            if (!m.content.empty()) {
                if (!sys_text.empty()) sys_text += "\n\n";
                sys_text += m.content;
            }
            continue;
        }
        Json entry = Json::object();
        Json parts = Json::array();
        if (m.role == Role::Tool) {
            // Gemini 3.5+: Group consecutive Role::Tool results into ONE "role": "user" entry!
            entry["role"] = "user";
            for (size_t j = i; j < messages.size() && messages[j].role == Role::Tool; ++j) {
                const Message& tm = messages[j];
                std::string fn_name = tm.tool_name;
                if (fn_name.empty() && !tm.tool_call_id.empty()) {
                    auto it = call_id_to_name.find(tm.tool_call_id);
                    if (it != call_id_to_name.end()) fn_name = it->second;
                }
                Json fr_part = Json::object();
                Json fr = Json::object();
                fr["name"] = fn_name.empty() ? std::string("tool") : fn_name;
                Json resp = Json::object();
                resp["output"] = tm.content;
                fr["response"] = std::move(resp);
                fr_part["functionResponse"] = std::move(fr);
                parts.push(std::move(fr_part));
                i = j;
            }
        } else if (m.role == Role::Assistant) {
            entry["role"] = "model";
            if (!m.content.empty()) {
                Json tp = Json::object();
                tp["text"] = m.content;
                parts.push(std::move(tp));
            }
            for (const auto& tc : m.tool_calls) {
                if (!tc.id.empty() && !tc.name.empty()) {
                    call_id_to_name[tc.id] = tc.name;
                }
                Json fcp = Json::object();
                Json fc = Json::object();
                fc["name"] = tc.name;
                fc["args"] = sanitize_tool_args_object_for_wire(tc.arguments_json);
                fcp["functionCall"] = std::move(fc);
                // Gemini 3.5+: Re-emit thoughtSignature verbatim on the functionCall part!
                if (!tc.thought_signature.empty()) {
                    fcp["thoughtSignature"] = tc.thought_signature;
                }
                parts.push(std::move(fcp));
            }
        } else {
            entry["role"] = "user";
            Json tp = Json::object();
            tp["text"] = m.content;
            parts.push(std::move(tp));
        }
        if (!parts.as_arr().empty()) {
            entry["parts"] = std::move(parts);
            contents.push(std::move(entry));
        }
    }

    if (!sys_text.empty()) {
        Json si = Json::object();
        Json sp = Json::array();
        Json p0 = Json::object();
        p0["text"] = sys_text;
        sp.push(std::move(p0));
        si["parts"] = std::move(sp);
        req["systemInstruction"] = std::move(si);
    }

    req["contents"] = std::move(contents);

    if (!tool_schemas_json.empty()) {
        auto tools_norm = normalize_sorted_tools(tool_schemas_json);
        Json decls = Json::array();
        for (auto& td : tools_norm) {
            Json d = Json::object();
            d["name"]        = td.name;
            d["description"] = td.description;
            d["parameters"]  = std::move(td.parameters);
            decls.push(std::move(d));
        }
        Json tool_wrapper = Json::object();
        tool_wrapper["functionDeclarations"] = std::move(decls);
        Json tools_arr = Json::array();
        tools_arr.push(std::move(tool_wrapper));
        req["tools"] = std::move(tools_arr);
    }

    Json gen = Json::object();
    gen["temperature"]     = static_cast<double>(cfg.temperature);
    gen["maxOutputTokens"] = cfg.max_output_tokens > 0 ? cfg.max_output_tokens : 8192u;
    req["generationConfig"] = std::move(gen);

    if (opts.cache_write && opts.cache_key.rfind("cachedContents/", 0) == 0) {
        req["cachedContent"] = opts.cache_key;
    }

    return req;
}

bool GoogleVertexGeminiNativeProvider::build_request_spec(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    bool stream,
    const CompletionOptions& opts,
    GoogleRequestSpec& spec_out,
    std::string& err_out) const {
    err_out.clear();
    spec_out = GoogleRequestSpec{};

    HarnessConfig req_cfg = apply_profile_to_config(cfg, profile_);
    if (!cfg.model_name.empty() && cfg.model_name != "local-slm") {
        req_cfg.model_name = cfg.model_name;
    }
    std::string model = req_cfg.model_name;
    if (model.empty() || model == "local-slm") model = kDefaultVertexGeminiModel;
    if (model.rfind("google/", 0) == 0) model = model.substr(7);

    const GoogleAuthMode mode = resolve_auth_mode(cfg);
    spec_out.auth_mode = mode;

    const std::string action = stream ? ":streamGenerateContent?alt=sse" : ":generateContent";
    const std::string custom_ep = profile_.endpoint;

    if (mode == GoogleAuthMode::VertexAIAdc) {
        std::string project = lookup_setting("GOOGLE_CLOUD_PROJECT");
        if (project.empty()) project = lookup_setting("VERTEX_PROJECT");
        if (project.empty()) project = lookup_setting("GCLOUD_PROJECT");
        if (project.empty() && custom_ep.find("/projects/") == std::string::npos) {
            err_out = "Google Vertex AI ADC requires GOOGLE_CLOUD_PROJECT (or VERTEX_PROJECT)";
            return false;
        }
        std::string location = lookup_setting("GOOGLE_CLOUD_LOCATION");
        if (location.empty()) location = lookup_setting("VERTEX_LOCATION");
        if (location.empty()) location = kDefaultVertexAILocation;

        std::string token;
        if (adc_token_provider_) {
            token = adc_token_provider_(err_out);
            if (token.empty()) {
                if (err_out.empty()) err_out = "Vertex AI ADC token provider returned empty token";
                return false;
            }
        } else {
            token = resolve_official_adc_access_token(profile_, err_out);
            if (token.empty()) return false;
        }

        if (!custom_ep.empty()) {
            std::string base = custom_ep;
            while (!base.empty() && base.back() == '/') base.pop_back();
            if (base.find(":streamGenerateContent") != std::string::npos ||
                base.find(":generateContent") != std::string::npos) {
                spec_out.url = base;
            } else {
                spec_out.url = base + "/v1/projects/" + project + "/locations/" + location +
                               "/publishers/google/models/" + model + action;
            }
        } else {
            spec_out.url = "https://" + location + "-aiplatform.googleapis.com/v1/projects/" +
                           project + "/locations/" + location +
                           "/publishers/google/models/" + model + action;
        }
        spec_out.headers.emplace_back("Authorization", "Bearer " + token);
    } else {
        const std::string key = resolve_api_key(cfg);
        if (key.empty()) {
            err_out = "Gemini Native API key is missing (set GEMINI_API_KEY or configure Google Vertex AI ADC)";
            return false;
        }
        if (!custom_ep.empty()) {
            std::string base = custom_ep;
            while (!base.empty() && base.back() == '/') base.pop_back();
            if (base.find(":streamGenerateContent") != std::string::npos ||
                base.find(":generateContent") != std::string::npos) {
                spec_out.url = base;
            } else if (ends_with_str(base, "/v1beta") || ends_with_str(base, "/v1")) {
                spec_out.url = base + "/models/" + model + action;
            } else {
                spec_out.url = base + "/v1beta/models/" + model + action;
            }
        } else {
            spec_out.url = std::string(kDefaultGoogleGeminiNativeEndpoint) +
                           "/models/" + model + action;
        }
        spec_out.headers.emplace_back("x-goog-api-key", key);
    }

    spec_out.body = build_generate_content_request_json(messages, tool_schemas_json, req_cfg, opts);
    return true;
}

bool GoogleVertexGeminiNativeProvider::stream_chat_with_options(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const CompletionOptions& opts,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    GoogleRequestSpec spec;
    if (!build_request_spec(messages, tool_schemas_json, cfg, true, opts, spec, err_out)) {
        return false;
    }

    bool emitted_done = false;
    int call_seq = 0;
    std::string pending_thought_sig;
    bool saw_any_tool_call = false;
    std::string sse_err;

    bool ok = execute_native_sse_request(
        profile_, spec.url, spec.headers, spec.body.dump(),
        [&](const std::string& /*event_name*/, const std::string& data_line) -> bool {
            if (data_line.empty() || data_line == "[DONE]") return true;
            Json obj;
            if (!Json::try_parse(data_line, obj) || !obj.is_object()) return true;

            ProviderChunk chunk;
            bool should_emit = false;
            if (!parse_gemini_generate_content_response(
                    obj, call_seq, pending_thought_sig, saw_any_tool_call, chunk, should_emit, sse_err)) {
                return false;
            }
            if (should_emit && on_chunk) on_chunk(chunk);
            return true;
        },
        err_out,
        120000);

    if (!sse_err.empty()) {
        err_out = sse_err;
        return false;
    }
    if (ok && !emitted_done) {
        ProviderChunk fin;
        fin.done = true;
        if (on_chunk) on_chunk(fin);
    }
    return ok;
}

bool GoogleVertexGeminiNativeProvider::stream_chat(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    return stream_chat_with_options(
        messages, tool_schemas_json, cfg, CompletionOptions{}, on_chunk, err_out);
}

std::string GoogleVertexGeminiNativeProvider::complete_smol(
    const std::string& prompt,
    const HarnessConfig& cfg,
    std::string& err_out) {
    HarnessConfig smol_cfg = cfg;
    if (!smol_cfg.smol_model.empty()) smol_cfg.model_name = smol_cfg.smol_model;
    smol_cfg.temperature = 0.1f;
    smol_cfg.max_output_tokens = std::min<uint32_t>(smol_cfg.max_output_tokens, 1024u);

    Message u;
    u.role = Role::User;
    u.content = prompt;

    GoogleRequestSpec spec;
    if (!build_request_spec({u}, {}, smol_cfg, false,
                            CompletionOptions::background_no_cache_write(), spec, err_out)) {
        return "";
    }

    std::string resp_body;
    if (!execute_native_json_request(profile_, spec.url, spec.headers, spec.body.dump(), resp_body, err_out, 60000)) {
        return "";
    }
    Json j;
    if (!Json::try_parse(resp_body, j) || !j.is_object()) {
        err_out = "invalid JSON response from Google Gemini smol completion";
        return "";
    }
    int call_seq = 0;
    std::string pending_thought_sig;
    bool saw_tool = false;
    ProviderChunk parsed;
    bool should_emit = false;
    std::string parse_err;
    if (!parse_gemini_generate_content_response(
            j, call_seq, pending_thought_sig, saw_tool, parsed, should_emit, parse_err)) {
        err_out = parse_err;
        return "";
    }
    if (!parsed.content_delta.empty()) {
        return parsed.content_delta;
    }
    err_out = "Google Gemini smol completion missing candidates[0].content.parts text";
    return "";
}

bool GoogleVertexGeminiNativeProvider::poll_status(const HarnessConfig& cfg, std::string& status_json_out) {
    Json j = Json::object();
    j["backend"]   = "google-vertex-gemini-native";
    j["auth_mode"] = (resolve_auth_mode(cfg) == GoogleAuthMode::VertexAIAdc)
                         ? "vertex-adc"
                         : "gemini-api-key";
    std::string mdl = profile_.model;
    if (mdl.empty()) {
        mdl = (!cfg.model_name.empty() && cfg.model_name != "local-slm")
                  ? cfg.model_name
                  : std::string(kDefaultVertexGeminiModel);
    }
    j["model"] = mdl;
    if (!profile_.id.empty()) j["profile"] = profile_.id;
    status_json_out = j.dump();
    return true;
}

} // namespace wh
