#include "cli_providers_internal.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <cstdlib>

namespace wh {

using namespace cloud_detail;

namespace {

std::string sanitize_tool_args_json_for_wire(const std::string& raw_args) {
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

} // namespace

// =============================================================================
// 2. OpenAIResponsesNativeProvider (/v1/responses & /v1/chat/completions)
// =============================================================================
std::string OpenAIResponsesNativeProvider::resolve_key(const HarnessConfig& cfg) const {
    std::string key = resolve_profile_api_key(profile_);
    if (key.empty() && profile_.api_key.empty() && profile_.api_key_env.empty()) {
        auto it = profile_.env_overrides.find("OPENAI_API_KEY");
        if (it != profile_.env_overrides.end() && !it->second.empty()) {
            key = it->second;
        } else if (const char* v = std::getenv("OPENAI_API_KEY"); v && *v) {
            key = v;
        } else {
            key = cfg.api_key;
        }
    }
    return key;
}

std::string OpenAIResponsesNativeProvider::normalize_endpoint(const std::string& ep) {
    if (ep.empty()) return kDefaultOpenAIResponsesEndpoint;
    std::string base = ep;
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (ends_with_str(base, "/v1/responses") || ends_with_str(base, "/responses") ||
        ends_with_str(base, "/v1/chat/completions") || ends_with_str(base, "/chat/completions")) {
        return base;
    }
    if (ends_with_str(base, "/v1")) return base + "/responses";
    return base + "/v1/responses";
}

std::string OpenAIResponsesNativeProvider::derive_prompt_cache_key(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const std::string& model) {
    Sha256 h;
    h.update("mako-v4-oai-prefix\n");
    h.update(model);
    h.update("\n");
    for (const auto& m : messages) {
        if (m.role == Role::System) {
            h.update("SYS:");
            h.update(m.content);
            h.update("\n");
        }
    }
    auto sorted = tool_schemas_json;
    std::sort(sorted.begin(), sorted.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [name, schema] : sorted) {
        h.update("TOOL:");
        h.update(name);
        h.update(":");
        h.update(schema);
        h.update("\n");
    }
    return "mako-pfx-" + Sha256::hex(h.finalize(), 32);
}

Json OpenAIResponsesNativeProvider::build_responses_request_json(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    bool stream,
    bool store,
    const CompletionOptions& opts,
    const std::string& endpoint_hint) {
    const std::string model =
        cfg.model_name.empty() ? std::string(kDefaultOpenAIModel) : cfg.model_name;
    const bool use_chat_completions = ends_with_str(endpoint_hint, "/chat/completions");

    std::string cache_key;
    if (opts.cache_write) {
        cache_key = opts.cache_key.empty()
                        ? derive_prompt_cache_key(messages, tool_schemas_json, model)
                        : opts.cache_key;
    }

    if (use_chat_completions) {
        HarnessConfig c = cfg;
        c.model_name = model;
        CompletionOptions co = opts;
        co.cache_key = cache_key;
        Json req = OpenAICompatProvider::build_chat_request_json(messages, tool_schemas_json, c, stream, co);
        req["store"] = store;
        if (!cache_key.empty()) req["prompt_cache_key"] = cache_key;
        return req;
    }

    Json req = Json::object();
    req["model"]             = model;
    req["stream"]            = stream;
    req["store"]             = store;
    req["temperature"]       = static_cast<double>(cfg.temperature);
    req["max_output_tokens"] = cfg.max_output_tokens > 0 ? cfg.max_output_tokens : 8192u;
    if (!cache_key.empty()) {
        req["prompt_cache_key"] = cache_key;
    }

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
        Json item = Json::object();
        item["role"]    = (m.role == Role::System) ? "developer" : role_name(m.role);
        item["content"] = m.content;
        input.push(std::move(item));

        if (m.role == Role::Assistant && !m.tool_calls.empty()) {
            for (const auto& tc : m.tool_calls) {
                Json fc = Json::object();
                fc["type"]      = "function_call";
                fc["call_id"]   = tc.id;
                fc["name"]      = tc.name;
                fc["arguments"] = sanitize_tool_args_json_for_wire(tc.arguments_json);
                input.push(std::move(fc));
            }
        }
    }
    req["input"] = std::move(input);

    if (!tool_schemas_json.empty()) {
        auto tools_norm = normalize_sorted_tools(tool_schemas_json);
        Json tools_arr = Json::array();
        for (auto& td : tools_norm) {
            Json jt = Json::object();
            jt["type"]        = "function";
            jt["name"]        = td.name;
            jt["description"] = td.description;
            jt["parameters"]  = std::move(td.parameters);
            tools_arr.push(std::move(jt));
        }
        req["tools"] = std::move(tools_arr);
    }
    return req;
}

bool OpenAIResponsesNativeProvider::stream_chat_with_options(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const CompletionOptions& opts,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    err_out.clear();
    const std::string key = resolve_key(cfg);
    if (key.empty()) {
        err_out = "OpenAI Native API key is missing (set OPENAI_API_KEY or configure api_key_env)";
        return false;
    }

    HarnessConfig req_cfg = apply_profile_to_config(cfg, profile_);
    if (!cfg.model_name.empty() && cfg.model_name != "local-slm") {
        req_cfg.model_name = cfg.model_name;
    }
    if (req_cfg.model_name.rfind("openai/", 0) == 0) {
        req_cfg.model_name = req_cfg.model_name.substr(7);
    }
    if (req_cfg.model_name.empty() || req_cfg.model_name == "local-slm") {
        req_cfg.model_name = kDefaultOpenAIModel;
    }
    const std::string url  = normalize_endpoint(profile_.endpoint);
    const std::string body = build_responses_request_json(
                                 messages, tool_schemas_json, req_cfg, true, store_, opts, url)
                                 .dump();

    const std::vector<std::pair<std::string, std::string>> headers = {
        {"Authorization", "Bearer " + key}
    };

    std::map<int, ToolCall> pending_calls;
    std::map<std::string, int> call_item_to_idx;
    int next_call_idx = 0;
    bool emitted_done = false;
    std::string sse_err;

    bool truncated_finish = false;
    auto flush_tools = [&](ProviderChunk& chunk, bool is_truncated = false) {
        const bool truncated_now = is_truncated || truncated_finish;
        for (auto& [idx, tc] : pending_calls) {
            if (tc.id.empty()) {
                tc.id = "call_" + std::to_string(idx);
            }
            if (tc.name.empty()) {
                if (tc.arguments_json.empty()) continue;
                tc.name = "unknown_tool";
            }
            if (truncated_now || !is_valid_streamed_tool_call(tc)) {
                tag_truncated_tool_call(tc);
            }
            chunk.tool_calls.push_back(std::move(tc));
        }
        pending_calls.clear();
    };

    bool ok = execute_native_sse_request(
        profile_, url, headers, body,
        [&](const std::string& event_name, const std::string& data_line) -> bool {
            if (data_line.empty()) return true;
            if (data_line == "[DONE]") {
                ProviderChunk fin;
                flush_tools(fin);
                fin.done = true;
                emitted_done = true;
                if (on_chunk) on_chunk(fin);
                return false;
            }

            Json obj;
            if (!Json::try_parse(data_line, obj) || !obj.is_object()) return true;

            // Chat Completions SSE fallback if endpoint is /chat/completions
            if (obj.has("choices")) {
                return cli_detail::parse_openai_sse_data_line(data_line, pending_calls, emitted_done, on_chunk);
            }

            std::string ev = obj.get("type").as_str();
            if (ev.empty()) ev = event_name;

            if (ev == "error" || ev == "response.failed") {
                if (obj.get("error").is_object()) {
                    sse_err = obj.get("error").get("message").as_str("OpenAI Responses SSE error");
                } else if (obj.get("response").is_object() && obj.get("response").get("error").is_object()) {
                    sse_err = obj.get("response").get("error").get("message").as_str("OpenAI Responses failed");
                } else {
                    sse_err = "OpenAI Responses SSE error";
                }
                return false;
            }
            if (ev == "response.output_text.delta") {
                ProviderChunk c;
                c.content_delta = obj.get("delta").as_str();
                if (!c.content_delta.empty() && on_chunk) on_chunk(c);
                return true;
            }
            if (ev == "response.reasoning_summary_text.delta" || ev == "response.reasoning.delta") {
                ProviderChunk c;
                c.reasoning_delta = obj.get("delta").as_str();
                if (!c.reasoning_delta.empty() && on_chunk) on_chunk(c);
                return true;
            }
            if (ev == "response.output_item.added") {
                if (obj.get("item").is_object() && obj.get("item").get("type").as_str() == "function_call") {
                    const Json& item = obj.get("item");
                    const std::string item_id = item.get("id").as_str();
                    int idx = next_call_idx++;
                    if (!item_id.empty()) call_item_to_idx[item_id] = idx;
                    ToolCall& tc = pending_calls[idx];
                    tc.id   = item.get("call_id").as_str(item_id);
                    tc.name = item.get("name").as_str();
                }
                return true;
            }
            if (ev == "response.function_call_arguments.delta") {
                const std::string item_id = obj.get("item_id").as_str();
                int idx = 0;
                auto it = call_item_to_idx.find(item_id);
                if (it != call_item_to_idx.end()) {
                    idx = it->second;
                } else {
                    idx = static_cast<int>(obj.get("output_index").as_int(0));
                }
                pending_calls[idx].arguments_json += obj.get("delta").as_str();
                return true;
            }
            if (ev == "response.incomplete") {
                truncated_finish = true;
                ProviderChunk fin;
                flush_tools(fin, true);
                fin.finish_reason = "length";
                const Json* usage_obj = nullptr;
                if (obj.get("response").is_object() && obj.get("response").get("usage").is_object()) {
                    usage_obj = &obj.get("response").get("usage");
                } else if (obj.get("usage").is_object()) {
                    usage_obj = &obj.get("usage");
                }
                if (usage_obj && cli_detail::parse_usage_json(*usage_obj, fin.usage, false)) {
                    fin.has_usage = true;
                }
                fin.done = true;
                emitted_done = true;
                if (on_chunk) on_chunk(fin);
                return false;
            }
            if (ev == "response.completed") {
                bool is_max_out = false;
                if (obj.get("response").is_object()) {
                    const Json& resp = obj.get("response");
                    if (resp.get("status").as_str() == "incomplete") is_max_out = true;
                    if (resp.get("incomplete_details").is_object() &&
                        resp.get("incomplete_details").get("reason").as_str() == "max_output_tokens") {
                        is_max_out = true;
                    }
                }
                if (is_max_out) truncated_finish = true;
                ProviderChunk fin;
                flush_tools(fin, is_max_out);
                fin.finish_reason = is_max_out ? "length" : (!fin.tool_calls.empty() ? "tool_calls" : "stop");
                const Json* usage_obj = nullptr;
                if (obj.get("response").is_object() && obj.get("response").get("usage").is_object()) {
                    usage_obj = &obj.get("response").get("usage");
                } else if (obj.get("usage").is_object()) {
                    usage_obj = &obj.get("usage");
                }
                if (usage_obj && cli_detail::parse_usage_json(*usage_obj, fin.usage, false)) {
                    fin.has_usage = true;
                }
                fin.done = true;
                emitted_done = true;
                if (on_chunk) on_chunk(fin);
                return false;
            }
            return true;
        },
        err_out,
        120000);

    if (!sse_err.empty()) {
        err_out = sse_err;
        return false;
    }
    if (!ok) return false;
    if (!emitted_done) {
        ProviderChunk fin;
        const bool had_pending = !pending_calls.empty();
        flush_tools(fin, had_pending);
        if (had_pending && !fin.tool_calls.empty()) {
            fin.finish_reason = "length";
        }
        fin.done = true;
        if (on_chunk) on_chunk(fin);
    }
    return true;
}

bool OpenAIResponsesNativeProvider::stream_chat(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    return stream_chat_with_options(
        messages, tool_schemas_json, cfg, CompletionOptions{}, on_chunk, err_out);
}

std::string OpenAIResponsesNativeProvider::complete_smol(
    const std::string& prompt,
    const HarnessConfig& cfg,
    std::string& err_out) {
    err_out.clear();
    const std::string key = resolve_key(cfg);
    if (key.empty()) {
        err_out = "OpenAI Native API key is missing (set OPENAI_API_KEY or configure api_key_env)";
        return "";
    }

    HarnessConfig req_cfg = apply_profile_to_config(cfg, profile_);
    if (!req_cfg.smol_model.empty()) req_cfg.model_name = req_cfg.smol_model;
    if (req_cfg.model_name.empty() || req_cfg.model_name == "local-slm") {
        req_cfg.model_name = kDefaultOpenAIModel;
    }
    req_cfg.temperature = 0.1f;
    req_cfg.max_output_tokens = std::min<uint32_t>(req_cfg.max_output_tokens, 1024u);

    Message u;
    u.role = Role::User;
    u.content = prompt;

    const std::string url = normalize_endpoint(profile_.endpoint);
    const std::string body = build_responses_request_json(
                                 {u}, {}, req_cfg, false, /*store=*/false,
                                 CompletionOptions::background_no_cache_write(), url)
                                 .dump();
    const std::vector<std::pair<std::string, std::string>> headers = {
        {"Authorization", "Bearer " + key}
    };

    std::string resp_body;
    if (!execute_native_json_request(profile_, url, headers, body, resp_body, err_out, 60000)) {
        return "";
    }
    Json j;
    if (!Json::try_parse(resp_body, j) || !j.is_object()) {
        err_out = "invalid JSON response from OpenAI Responses smol completion";
        return "";
    }
    if (j.get("output_text").is_string() && !j.get("output_text").as_str().empty()) {
        return j.get("output_text").as_str();
    }
    if (j.get("output").is_array()) {
        std::string out;
        for (const auto& item : j.get("output").as_arr()) {
            if (!item.is_object()) continue;
            if (item.get("content").is_array()) {
                for (const auto& c : item.get("content").as_arr()) {
                    if (c.is_object() && c.get("text").is_string()) {
                        out += c.get("text").as_str();
                    }
                }
            } else if (item.get("text").is_string()) {
                out += item.get("text").as_str();
            }
        }
        if (!out.empty()) return out;
    }
    if (j.get("choices").is_array() && !j.get("choices").as_arr().empty()) {
        const Json& c0 = j.get("choices").as_arr()[0];
        if (c0.get("message").is_object()) return c0.get("message").get("content").as_str();
    }
    err_out = "OpenAI Responses smol completion response missing text output";
    return "";
}

bool OpenAIResponsesNativeProvider::poll_status(const HarnessConfig& cfg, std::string& status_json_out) {
    Json j = Json::object();
    j["backend"] = "openai-responses-native";
    std::string mdl = profile_.model;
    if (mdl.empty()) {
        mdl = (!cfg.model_name.empty() && cfg.model_name != "local-slm")
                  ? cfg.model_name
                  : std::string(kDefaultOpenAIModel);
    }
    j["model"] = mdl;
    j["store"] = store_;
    if (!profile_.id.empty()) j["profile"] = profile_.id;
    status_json_out = j.dump();
    return true;
}

} // namespace wh
