#include "cli_providers_internal.hpp"

#include <algorithm>
#include <cstdlib>

namespace wh {

using namespace cloud_detail;

namespace {

uint32_t clamp_u32_cloud(int64_t v) {
    return v <= 0 ? 0u : static_cast<uint32_t>(v);
}

} // namespace

// =============================================================================
// 1. AnthropicNativeProvider (https://api.anthropic.com/v1/messages)
// =============================================================================
std::string AnthropicNativeProvider::resolve_key(const HarnessConfig& cfg) const {
    std::string key = resolve_profile_api_key(profile_);
    if (key.empty() && profile_.api_key.empty() && profile_.api_key_env.empty()) {
        auto it = profile_.env_overrides.find("ANTHROPIC_API_KEY");
        if (it != profile_.env_overrides.end() && !it->second.empty()) {
            key = it->second;
        } else if (const char* v = std::getenv("ANTHROPIC_API_KEY"); v && *v) {
            key = v;
        } else {
            key = cfg.api_key;
        }
    }
    return key;
}

std::string AnthropicNativeProvider::resolve_endpoint() const {
    if (profile_.endpoint.empty()) return kDefaultAnthropicEndpoint;
    std::string ep = profile_.endpoint;
    while (!ep.empty() && ep.back() == '/') ep.pop_back();
    if (ends_with_str(ep, "/v1/messages") || ends_with_str(ep, "/messages")) return ep;
    if (ends_with_str(ep, "/v1")) return ep + "/messages";
    return ep + "/v1/messages";
}

Json AnthropicNativeProvider::build_messages_request_json(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    bool stream,
    const CompletionOptions& opts) {
    auto make_ephemeral_cc = []() {
        Json cc = Json::object();
        cc["type"] = "ephemeral";
        return cc;
    };

    Json req = Json::object();
    req["model"]       = cfg.model_name.empty() ? std::string(kDefaultAnthropicModel) : cfg.model_name;
    req["max_tokens"]  = cfg.max_output_tokens > 0 ? cfg.max_output_tokens : 8192u;
    req["temperature"] = static_cast<double>(cfg.temperature);
    req["stream"]      = stream;

    // Zone 1 frozen system prefix blocks.
    std::vector<std::string> sys_texts;
    std::vector<const Message*> conv_msgs;
    for (const auto& m : messages) {
        if (m.role == Role::System) {
            if (!m.content.empty()) {
                sys_texts.push_back(m.content);
            }
        } else {
            conv_msgs.push_back(&m);
        }
    }

    if (!sys_texts.empty()) {
        Json sys_blocks = Json::array();
        for (size_t i = 0; i < sys_texts.size(); ++i) {
            Json blk = Json::object();
            blk["type"] = "text";
            blk["text"] = sys_texts[i];
            if (opts.cache_write && i + 1 == sys_texts.size()) {
                blk["cache_control"] = make_ephemeral_cc();
            }
            sys_blocks.push(std::move(blk));
        }
        req["system"] = std::move(sys_blocks);
    }

    // Tools sorted deterministically by name; cache_control breakpoint on last tool when cache_write == true.
    if (!tool_schemas_json.empty()) {
        auto tools_norm = normalize_sorted_tools(tool_schemas_json);
        Json tools_arr = Json::array();
        for (size_t i = 0; i < tools_norm.size(); ++i) {
            Json jt = Json::object();
            jt["name"]         = tools_norm[i].name;
            jt["description"]  = tools_norm[i].description;
            jt["input_schema"] = std::move(tools_norm[i].parameters);
            if (opts.cache_write && i + 1 == tools_norm.size()) {
                jt["cache_control"] = make_ephemeral_cc();
            }
            tools_arr.push(std::move(jt));
        }
        req["tools"] = std::move(tools_arr);
    }

    // Conversation messages (Anthropic Messages API format).
    Json msg_arr = Json::array();
    const int rolling_bp_idx = (opts.cache_write && conv_msgs.size() >= 2)
                                   ? static_cast<int>(conv_msgs.size() - 2)
                                   : -1;

    for (size_t i = 0; i < conv_msgs.size(); ++i) {
        const Message& m = *conv_msgs[i];
        const bool mark_bp = (static_cast<int>(i) == rolling_bp_idx);

        Json jm = Json::object();
        if (m.role == Role::Tool) {
            jm["role"] = "user";
            Json blocks = Json::array();
            Json tr = Json::object();
            tr["type"]        = "tool_result";
            tr["tool_use_id"] = m.tool_call_id;
            tr["content"]     = m.content;
            if (mark_bp) tr["cache_control"] = make_ephemeral_cc();
            blocks.push(std::move(tr));
            jm["content"] = std::move(blocks);
        } else if (m.role == Role::Assistant && !m.tool_calls.empty()) {
            jm["role"] = "assistant";
            Json blocks = Json::array();
            if (!m.content.empty()) {
                Json tb = Json::object();
                tb["type"] = "text";
                tb["text"] = m.content;
                blocks.push(std::move(tb));
            }
            for (size_t ti = 0; ti < m.tool_calls.size(); ++ti) {
                const auto& tc = m.tool_calls[ti];
                Json tu = Json::object();
                tu["type"]  = "tool_use";
                tu["id"]    = tc.id;
                tu["name"]  = tc.name;
                tu["input"] = sanitize_tool_args_object_for_wire(tc.arguments_json);
                if (mark_bp && ti + 1 == m.tool_calls.size()) {
                    tu["cache_control"] = make_ephemeral_cc();
                }
                blocks.push(std::move(tu));
            }
            jm["content"] = std::move(blocks);
        } else {
            jm["role"] = (m.role == Role::Assistant) ? "assistant" : "user";
            if (mark_bp) {
                Json blocks = Json::array();
                Json tb = Json::object();
                tb["type"]          = "text";
                tb["text"]          = m.content;
                tb["cache_control"] = make_ephemeral_cc();
                blocks.push(std::move(tb));
                jm["content"] = std::move(blocks);
            } else {
                jm["content"] = m.content;
            }
        }
        msg_arr.push(std::move(jm));
    }
    req["messages"] = std::move(msg_arr);
    return req;
}

bool AnthropicNativeProvider::stream_chat_with_options(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const CompletionOptions& opts,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    err_out.clear();
    const std::string key = resolve_key(cfg);
    if (key.empty()) {
        err_out = "Anthropic Native API key is missing (set ANTHROPIC_API_KEY or configure api_key_env). "
                  "Note: Anthropic Terms of Service prohibit third-party harnesses from using Claude Pro/Max "
                  "consumer OAuth sessions — use an official ANTHROPIC_API_KEY or OpenRouter.";
        return false;
    }

    HarnessConfig req_cfg = apply_profile_to_config(cfg, profile_);
    if (!cfg.model_name.empty() && cfg.model_name != "local-slm") {
        req_cfg.model_name = cfg.model_name;
    }
    if (req_cfg.model_name.rfind("anthropic/", 0) == 0) {
        req_cfg.model_name = req_cfg.model_name.substr(10);
    }
    if (req_cfg.model_name.empty() || req_cfg.model_name == "local-slm") {
        req_cfg.model_name = kDefaultAnthropicModel;
    }
    const std::string url  = resolve_endpoint();
    const std::string body = build_messages_request_json(
                                 messages, tool_schemas_json, req_cfg, true, opts)
                                 .dump();

    const std::vector<std::pair<std::string, std::string>> headers = {
        {"x-api-key", key},
        {"anthropic-version", kDefaultAnthropicVersion}
    };

    AnthropicCacheUsage acc{};
    std::optional<double> billed_usd;
    bool saw_usage = false;
    bool emitted_usage = false;
    bool emitted_done = false;
    std::string sse_err;
    std::map<int, ToolCall> pending_calls;

    auto update_usage_from_obj = [&](const Json& u) {
        if (!u.is_object()) return;
        if (auto amount = provider_billed_usd(u)) {
            billed_usd = amount;
            saw_usage = true;
        }
        if (u.has("input_tokens")) {
            acc.input_tokens = clamp_u32_cloud(u.get("input_tokens").as_int(0));
            saw_usage = true;
        }
        if (u.has("cache_creation_input_tokens")) {
            acc.cache_creation_input_tokens = clamp_u32_cloud(u.get("cache_creation_input_tokens").as_int(0));
            saw_usage = true;
        }
        if (u.has("cache_read_input_tokens")) {
            acc.cache_read_input_tokens = clamp_u32_cloud(u.get("cache_read_input_tokens").as_int(0));
            saw_usage = true;
        }
        if (u.has("output_tokens")) {
            acc.output_tokens = clamp_u32_cloud(u.get("output_tokens").as_int(0));
            saw_usage = true;
        }
    };

    auto to_usage_stats = [&]() -> UsageStats {
        UsageStats u;
        u.billed_usd = billed_usd;
        u.prompt_tokens     = acc.input_tokens + acc.cache_creation_input_tokens + acc.cache_read_input_tokens;
        u.cached_tokens     = acc.cache_read_input_tokens;
        u.completion_tokens = acc.output_tokens;
        return u;
    };

    bool truncated_finish = false;
    auto flush_tools = [&](ProviderChunk& chunk, bool is_truncated = false) {
        const bool truncated_now = is_truncated || truncated_finish;
        for (auto& [idx, tc] : pending_calls) {
            if (tc.id.empty()) {
                tc.id = "toolu_" + std::to_string(idx);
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
            Json obj;
            if (!Json::try_parse(data_line, obj) || !obj.is_object()) return true;

            std::string ev = obj.get("type").as_str();
            if (ev.empty()) ev = event_name;

            if (ev == "error") {
                if (obj.get("error").is_object()) {
                    sse_err = obj.get("error").get("message").as_str("Anthropic SSE error");
                } else {
                    sse_err = "Anthropic SSE error";
                }
                return false;
            }
            if (ev == "message_start") {
                if (obj.get("message").is_object() && obj.get("message").get("usage").is_object()) {
                    update_usage_from_obj(obj.get("message").get("usage"));
                }
                return true;
            }
            if (ev == "content_block_start") {
                const int idx = static_cast<int>(obj.get("index").as_int(0));
                if (obj.get("content_block").is_object()) {
                    const Json& cb = obj.get("content_block");
                    if (cb.get("type").as_str() == "tool_use") {
                        ToolCall& tc = pending_calls[idx];
                        tc.id   = cb.get("id").as_str();
                        tc.name = cb.get("name").as_str();
                    }
                }
                return true;
            }
            if (ev == "content_block_delta") {
                if (!obj.get("delta").is_object()) return true;
                const Json& delta = obj.get("delta");
                const std::string dtype = delta.get("type").as_str();
                if (dtype == "text_delta") {
                    ProviderChunk c;
                    c.content_delta = delta.get("text").as_str();
                    if (!c.content_delta.empty() && on_chunk) on_chunk(c);
                } else if (dtype == "thinking_delta") {
                    ProviderChunk c;
                    c.reasoning_delta = delta.get("thinking").as_str();
                    if (!c.reasoning_delta.empty() && on_chunk) on_chunk(c);
                } else if (dtype == "input_json_delta") {
                    const int idx = static_cast<int>(obj.get("index").as_int(0));
                    pending_calls[idx].arguments_json += delta.get("partial_json").as_str();
                }
                return true;
            }
            if (ev == "message_delta") {
                if (obj.get("usage").is_object()) {
                    update_usage_from_obj(obj.get("usage"));
                }
                ProviderChunk c;
                bool emit = false;
                if (obj.get("delta").is_object()) {
                    std::string sr = obj.get("delta").get("stop_reason").as_str();
                    if (!sr.empty()) {
                        const bool is_trunc = (sr == "max_tokens" || sr == "length");
                        if (is_trunc) truncated_finish = true;
                        if (sr == "end_turn") sr = "stop";
                        else if (sr == "tool_use") sr = "tool_calls";
                        c.finish_reason = std::move(sr);
                        flush_tools(c, is_trunc);
                        emit = true;
                    }
                }
                if (saw_usage) {
                    c.has_usage = true;
                    c.usage = to_usage_stats();
                    emitted_usage = true;
                    emit = true;
                }
                if (emit && on_chunk) on_chunk(c);
                return true;
            }
            if (ev == "message_stop") {
                ProviderChunk fin;
                flush_tools(fin);
                if (saw_usage && !emitted_usage) {
                    fin.has_usage = true;
                    fin.usage = to_usage_stats();
                    emitted_usage = true;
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

    {
        std::lock_guard<std::mutex> lk(mu_);
        last_usage_ = acc;
    }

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
        if (saw_usage && !emitted_usage) {
            fin.has_usage = true;
            fin.usage = to_usage_stats();
        }
        fin.done = true;
        if (on_chunk) on_chunk(fin);
    }
    return true;
}

bool AnthropicNativeProvider::stream_chat(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    return stream_chat_with_options(
        messages, tool_schemas_json, cfg, CompletionOptions{}, on_chunk, err_out);
}

std::string AnthropicNativeProvider::complete_smol(
    const std::string& prompt,
    const HarnessConfig& cfg,
    std::string& err_out) {
    err_out.clear();
    const std::string key = resolve_key(cfg);
    if (key.empty()) {
        err_out = "Anthropic Native API key is missing (set ANTHROPIC_API_KEY or configure api_key_env). "
                  "Note: Anthropic Terms of Service prohibit third-party harnesses from using Claude Pro/Max "
                  "consumer OAuth sessions — use an official ANTHROPIC_API_KEY or OpenRouter.";
        return "";
    }

    HarnessConfig req_cfg = apply_profile_to_config(cfg, profile_);
    if (!req_cfg.smol_model.empty()) req_cfg.model_name = req_cfg.smol_model;
    if (req_cfg.model_name.empty() || req_cfg.model_name == "local-slm") {
        req_cfg.model_name = kDefaultAnthropicModel;
    }
    req_cfg.temperature = 0.1f;
    req_cfg.max_output_tokens = std::min<uint32_t>(req_cfg.max_output_tokens, 1024u);

    Message u;
    u.role = Role::User;
    u.content = prompt;

    // Auxiliary/smol call: cache_write = false so no cache_control breakpoint is emitted!
    CompletionOptions smol_opts = CompletionOptions::background_no_cache_write();
    const std::string body = build_messages_request_json({u}, {}, req_cfg, false, smol_opts).dump();
    const std::string url  = resolve_endpoint();
    const std::vector<std::pair<std::string, std::string>> headers = {
        {"x-api-key", key},
        {"anthropic-version", kDefaultAnthropicVersion}
    };

    std::string resp_body;
    if (!execute_native_json_request(profile_, url, headers, body, resp_body, err_out, 60000)) {
        return "";
    }
    Json j;
    if (!Json::try_parse(resp_body, j) || !j.is_object()) {
        err_out = "invalid JSON response from Anthropic smol completion";
        return "";
    }
    if (j.get("content").is_array()) {
        std::string out;
        for (const auto& blk : j.get("content").as_arr()) {
            if (blk.is_object() && blk.get("type").as_str() == "text") {
                out += blk.get("text").as_str();
            }
        }
        if (!out.empty()) return out;
    }
    err_out = "Anthropic smol completion response missing text content";
    return "";
}

bool AnthropicNativeProvider::poll_status(const HarnessConfig& cfg, std::string& status_json_out) {
    Json j = Json::object();
    j["backend"] = "anthropic-native";
    std::string mdl = profile_.model;
    if (mdl.empty()) {
        mdl = (!cfg.model_name.empty() && cfg.model_name != "local-slm")
                  ? cfg.model_name
                  : std::string(kDefaultAnthropicModel);
    }
    j["model"] = mdl;
    if (!profile_.id.empty()) j["profile"] = profile_.id;
    if (resolve_key(cfg).empty()) {
        j["auth_note"] = "Missing ANTHROPIC_API_KEY. Anthropic ToS prohibits third-party harnesses from using "
                         "Claude Pro/Max consumer OAuth sessions — use ANTHROPIC_API_KEY or OpenRouter.";
    }
    status_json_out = j.dump();
    return true;
}

} // namespace wh
