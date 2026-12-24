#include "harness/provider.hpp"
#include "cli_providers_internal.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <unordered_map>
#include <utility>

namespace wh {

std::optional<double> provider_billed_usd(const Json& usage) {
    for (auto key : {"billed_usd", "billed_cost_usd", "cost_usd"}) {
        const double amount = usage.get(key).as_num(-1);
        if (amount >= 0 && std::isfinite(amount)) return amount;
    }
    return std::nullopt;
}

std::string OpenAICompatProvider::chat_completions_url(const std::string& endpoint) {
    std::string base = endpoint;
    while (!base.empty() && base.back() == '/') base.pop_back();
    auto ends_with = [](const std::string& s, const std::string& suffix) {
        return s.size() >= suffix.size() &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    if (ends_with(base, "/v1/chat/completions") || ends_with(base, "/chat/completions")) {
        return base;
    }
    if (ends_with(base, "/v1")) {
        return base + "/chat/completions";
    }
    return base + "/v1/chat/completions";
}

std::string OpenAICompatProvider::status_url(const std::string& endpoint) {
    std::string base = endpoint;
    while (!base.empty() && base.back() == '/') base.pop_back();
    auto strip_suffix = [&](const std::string& suffix) {
        if (base.size() >= suffix.size() &&
            base.compare(base.size() - suffix.size(), suffix.size(), suffix) == 0) {
            base.resize(base.size() - suffix.size());
        }
    };
    strip_suffix("/v1/chat/completions");
    strip_suffix("/chat/completions");
    strip_suffix("/v1");
    while (!base.empty() && base.back() == '/') base.pop_back();
    return base + "/status";
}

namespace {

bool post_chat_sse(const std::string& url, const std::string& body,
                   const std::function<bool(const std::string&)>& on_data,
                   std::string& error, const std::string& key) {
    if (!cli_detail::is_https_url(url))
        return http_post_sse(url, body, on_data, error, 120000, key);
    std::vector<std::pair<std::string, std::string>> headers;
    if (!key.empty()) headers.emplace_back("Authorization", "Bearer " + key);
    return cloud_detail::execute_native_sse_request({}, url, headers, body,
        [&](const std::string&, const std::string& data) { return on_data(data); }, error);
}

Json build_warpgrid_options_json(const CompletionOptions& opts) {
    Json wg = Json::object();
    wg["cache_write"] = opts.cache_write;
    wg["priority"]    = opts.priority.empty() ? std::string("interactive") : opts.priority;
    if (!opts.slot_hint.empty()) wg["slot_hint"] = opts.slot_hint;
    if (!opts.cache_key.empty()) wg["cache_key"] = opts.cache_key;
    return wg;
}

} // namespace

Json OpenAICompatProvider::build_chat_request_json(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    bool stream,
    const CompletionOptions& opts) {
    Json req = Json::object();
    req["model"] = cfg.model_name;
    req["stream"] = stream;
    req["temperature"] = static_cast<double>(cfg.temperature);
    if (cfg.max_output_tokens > 0) {
        req["max_tokens"] = cfg.max_output_tokens;
    }
    if (stream) {
        Json opts_j = Json::object();
        opts_j["include_usage"] = true;
        req["stream_options"] = std::move(opts_j);
    }

    const bool has_non_default_opts =
        !opts.cache_write ||
        (!opts.priority.empty() && opts.priority != "interactive") ||
        !opts.slot_hint.empty() ||
        !opts.cache_key.empty();
    if (cfg.provider == "warpgrid" || has_non_default_opts) {
        req["warpgrid"] = build_warpgrid_options_json(opts);
    }
    if (cfg.provider == "warpgrid") {
        // Keep DRY explicitly disabled (0.0) by default on coding/tool-calling turns: short
        // dry_allowed_length (e.g. 4) penalizes legitimate repeated code idioms (fillRect(0, 0, TILE, TILE))
        // and edit_file target quotes, causing undefined-identifier hallucinations and edit loops.
        // Sending dry_multiplier=0.0 explicitly also overrides any server-side CLI --dry-multiplier default.
        // Only enable DRY when explicitly requested (e.g. auto loop recovery), with code-safe allowed_length=12.
        if (cfg.temperature > 0.0f) {
            req["top_p"] = 0.95;
        }
        const float eff_dry = (opts.dry_multiplier >= 0.0f) ? opts.dry_multiplier : 0.0f;
        req["dry_multiplier"] = static_cast<double>(eff_dry);
        if (eff_dry > 0.0f) {
            req["dry_base"] = 1.75;
            req["dry_allowed_length"] = 12;
            req["dry_penalty_last_n"] = 1024;
        }
        const int eff_reserve = (opts.reserve_answer_tokens > 0)
            ? opts.reserve_answer_tokens
            : (cfg.max_output_tokens > 0
                   ? std::min<int>(4096, std::max<int>(512, static_cast<int>(cfg.max_output_tokens) / 3))
                   : 0);
        if (eff_reserve > 0) {
            req["reserve_answer_tokens"] = eff_reserve;
        }
        const int eff_think = (opts.thinking_budget > 0)
            ? opts.thinking_budget
            : (cfg.max_output_tokens >= 4096u
                   ? std::min<int>(4096, static_cast<int>(cfg.max_output_tokens) / 2)
                   : 0);
        if (eff_think > 0) {
            req["thinking_budget"] = eff_think;
        }
    }
    if (!opts.cache_key.empty()) {
        req["prompt_cache_key"] = opts.cache_key;
    }

    Json arr = Json::array();
    for (const auto& m : messages) {
        Json jm = Json::object();
        jm["role"] = role_name(m.role);
        if (m.role == Role::User && cfg.vision_input_disabled) {
            // Pre-flight vision guard: a text-only checkpoint rejects any image_url part with
            // HTTP 400, so never build multimodal content for it.
            jm["content"] = strip_vision_media_from_text(m.content);
        } else if (m.role == Role::User) {
            auto media_refs = extract_media_refs_from_text(m.content);
            if (!media_refs.empty()) {
                jm["content"] = build_multimodal_user_content(m.content, media_refs);
            } else {
                jm["content"] = m.content;
            }
        } else {
            jm["content"] = m.content;
        }
        if (m.role == Role::Tool) {
            if (!m.tool_call_id.empty()) jm["tool_call_id"] = m.tool_call_id;
            if (!m.tool_name.empty()) jm["name"] = m.tool_name;
        }
        if (m.role == Role::Assistant && !m.tool_calls.empty()) {
            Json tcs = Json::array();
            for (const auto& tc : m.tool_calls) {
                Json jtc = Json::object();
                jtc["id"] = tc.id;
                jtc["type"] = "function";
                Json fn = Json::object();
                fn["name"] = tc.name;
                std::string wire_args = tc.arguments_json.empty() ? std::string("{}") : tc.arguments_json;
                Json check_args;
                if (wire_args.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0 ||
                    !Json::try_parse(wire_args, check_args) || !check_args.is_object()) {
                    Json fallback = Json::object();
                    fallback["_truncated_or_invalid_arguments"] = true;
                    wire_args = fallback.dump();
                }
                fn["arguments"] = std::move(wire_args);
                jtc["function"] = std::move(fn);
                if (!tc.thought_signature.empty()) {
                    Json g = Json::object();
                    g["thought_signature"] = tc.thought_signature;
                    Json ec = Json::object();
                    ec["google"] = std::move(g);
                    jtc["extra_content"] = std::move(ec);
                }
                tcs.push(std::move(jtc));
            }
            jm["tool_calls"] = std::move(tcs);
        }
        arr.push(std::move(jm));
    }
    req["messages"] = std::move(arr);

    if (!tool_schemas_json.empty()) {
        // Sort deterministically by tool name so the frozen prefix never shifts.
        auto sorted = tool_schemas_json;
        std::sort(sorted.begin(), sorted.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        Json tools = Json::array();
        for (const auto& [name, schema_str] : sorted) {
            Json parsed;
            if (Json::try_parse(schema_str, parsed) && parsed.is_object()) {
                if (parsed.get("type").as_str() == "function" && parsed.get("function").is_object()) {
                    tools.push(std::move(parsed));
                } else if (parsed.has("parameters")) {
                    if (!parsed.has("name")) parsed["name"] = name;
                    Json wrapper = Json::object();
                    wrapper["type"] = "function";
                    wrapper["function"] = std::move(parsed);
                    tools.push(std::move(wrapper));
                } else {
                    Json fn = Json::object();
                    fn["name"] = name;
                    fn["description"] = "";
                    fn["parameters"] = std::move(parsed);
                    Json wrapper = Json::object();
                    wrapper["type"] = "function";
                    wrapper["function"] = std::move(fn);
                    tools.push(std::move(wrapper));
                }
            } else {
                Json fn = Json::object();
                fn["name"] = name;
                fn["description"] = schema_str;
                Json params = Json::object();
                params["type"] = "object";
                params["properties"] = Json::object();
                fn["parameters"] = std::move(params);
                Json wrapper = Json::object();
                wrapper["type"] = "function";
                wrapper["function"] = std::move(fn);
                tools.push(std::move(wrapper));
            }
        }
        req["tools"] = std::move(tools);
        if (!opts.tool_choice.empty()) {
            req["tool_choice"] = opts.tool_choice;
        }
    }
    return req;
}

Json OpenAICompatProvider::build_smol_request_json(
    const std::string& prompt,
    const HarnessConfig& cfg,
    const CompletionOptions& opts) {
    const std::string& model = cfg.smol_model.empty() ? cfg.model_name : cfg.smol_model;

    // Fix B4: Auxiliary/smol calls MUST NEVER write into or evict the main session's hot KV cache.
    CompletionOptions enforced = opts;
    enforced.cache_write = false;
    enforced.priority    = "background";

    Json req = Json::object();
    req["model"]       = model;
    req["stream"]      = false;
    req["temperature"] = 0.1;
    req["max_tokens"]  = std::min<uint32_t>(cfg.max_output_tokens, 1024u);
    req["warpgrid"]    = build_warpgrid_options_json(enforced);

    Json msgs = Json::array();
    Json m = Json::object();
    m["role"]    = "user";
    m["content"] = prompt;
    msgs.push(std::move(m));
    req["messages"] = std::move(msgs);
    return req;
}

bool OpenAICompatProvider::stream_chat_with_options(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const CompletionOptions& opts,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    std::string url = chat_completions_url(cfg.endpoint);
    std::string body = build_chat_request_json(messages, tool_schemas_json, cfg, true, opts).dump();

    struct SseToolReassemblyState {
        std::unordered_map<std::string, int> id_to_slot;
        std::map<int, int>                   wire_index_to_slot;
        std::map<std::pair<int, int>, int>   wire_ordinal_to_slot;
        int                                  next_slot = 0;

        void clear() {
            id_to_slot.clear();
            wire_index_to_slot.clear();
            wire_ordinal_to_slot.clear();
            next_slot = 0;
        }
    };

    std::map<int, ToolCall> pending_calls;
    SseToolReassemblyState reasm;
    bool emitted_done = false;
    bool saw_finish = false;
    bool stream_error = false;
    int next_ready = 0;
    bool preview_open = static_cast<bool>(opts.on_tool_call_ready);
    bool truncated_finish = false;
    bool cancelled = false;

    auto is_valid_tool_call = [](const ToolCall& tc) -> bool {
        if (tc.name.empty()) return false;
        if (tc.arguments_json.empty()) return true;
        Json parsed;
        return Json::try_parse(tc.arguments_json, parsed) && parsed.is_object();
    };

    auto flush_tool_calls = [&](ProviderChunk& chunk, bool is_truncated) {
        if (!pending_calls.empty()) {
            const bool truncated_now = is_truncated || truncated_finish;
            for (auto& [idx, tc] : pending_calls) {
                if (tc.id.empty()) {
                    tc.id = "call_" + std::to_string(idx);
                }
                if (tc.name.empty()) {
                    if (tc.arguments_json.empty()) continue;
                    tc.name = "unknown_tool";
                }
                const bool valid_json = is_valid_tool_call(tc);
                if ((truncated_now || !valid_json) &&
                    tc.arguments_json.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) != 0) {
                    // Mark length-truncated / invalid calls explicitly so AgentEngine never executes a
                    // half-emitted call (e.g. empty arguments) and feeds a retry error to the LLM.
                    tc.arguments_json = "__MAKO_TRUNCATED_TOOL_CALL__:" + tc.arguments_json;
                }
                // Preserve valid AND malformed/truncated calls so AgentEngine returns an explicit
                // Role::Tool error to the LLM instead of silently dropping the call.
                chunk.tool_calls.push_back(std::move(tc));
            }
            pending_calls.clear();
            reasm.clear();
        }
    };

    if (StreamCancelScope::is_cancelled()) {
        err_out = "Cancelled by user";
        return false;
    }

    bool ok = post_chat_sse(
        url, body,
        [&](const std::string& data_line) -> bool {
            if (StreamCancelScope::is_cancelled()) {
                cancelled = true;
                return false;
            }
            if (data_line.empty()) return true;
            if (data_line == "[DONE]") {
                ProviderChunk done_chunk;
                flush_tool_calls(done_chunk, false);
                done_chunk.done = true;
                emitted_done = true;
                if (on_chunk) on_chunk(done_chunk);
                return false;
            }

            Json obj;
            if (!Json::try_parse(data_line, obj) || !obj.is_object()) {
                return true; // Ignore non-JSON SSE keepalive/comments.
            }
            if (!obj.get("error").is_null() || obj.get("type").as_str() == "error") {
                stream_error = true;
                return false;
            }

            ProviderChunk chunk;
            bool should_emit = false;

            if (obj.has("choices") && obj.get("choices").is_array() && !obj.get("choices").as_arr().empty()) {
                const Json& choice = obj.get("choices").as_arr()[0];
                if (choice.has("delta") && choice.get("delta").is_object()) {
                    const Json& delta = choice.get("delta");
                    if (delta.get("content").is_string()) {
                        chunk.content_delta = delta.get("content").as_str();
                        if (!chunk.content_delta.empty()) should_emit = true;
                    }
                    if (delta.get("reasoning_content").is_string()) {
                        chunk.reasoning_delta = delta.get("reasoning_content").as_str();
                        if (!chunk.reasoning_delta.empty()) should_emit = true;
                    } else if (delta.get("reasoning").is_string()) {
                        chunk.reasoning_delta = delta.get("reasoning").as_str();
                        if (!chunk.reasoning_delta.empty()) should_emit = true;
                    }
                    if (delta.has("tool_calls") && delta.get("tool_calls").is_array()) {
                        const auto& tc_arr = delta.get("tool_calls").as_arr();
                        std::map<int, int> event_idx_count;
                        int fallback_idx = 0;

                        auto alloc_fresh_slot = [&](int preferred) -> int {
                            int slot = preferred;
                            if (slot < 0 || pending_calls.find(slot) != pending_calls.end()) {
                                slot = reasm.next_slot;
                                if (!pending_calls.empty() && pending_calls.rbegin()->first >= slot) {
                                    slot = pending_calls.rbegin()->first + 1;
                                }
                            }
                            if (slot >= reasm.next_slot) {
                                reasm.next_slot = slot + 1;
                            }
                            return slot;
                        };

                        for (const auto& jtc : tc_arr) {
                            const int raw_idx =
                                jtc.has("index")
                                    ? static_cast<int>(jtc.get("index").as_int(fallback_idx))
                                    : fallback_idx;
                            ++fallback_idx;
                            const int ordinal = event_idx_count[raw_idx]++;
                            const std::string jtc_id =
                                (jtc.get("id").is_string() && !jtc.get("id").as_str().empty())
                                    ? jtc.get("id").as_str()
                                    : std::string();
                            const bool has_fn_name =
                                (jtc.has("function") && jtc.get("function").is_object() &&
                                 jtc.get("function").get("name").is_string() &&
                                 !jtc.get("function").get("name").as_str().empty());

                            int slot = -1;
                            if (!jtc_id.empty()) {
                                auto id_it = reasm.id_to_slot.find(jtc_id);
                                if (id_it != reasm.id_to_slot.end()) {
                                    slot = id_it->second;
                                } else {
                                    auto ex_it = pending_calls.find(raw_idx);
                                    const bool occupied =
                                        (ex_it != pending_calls.end() &&
                                         (!ex_it->second.id.empty() || !ex_it->second.name.empty() ||
                                          !ex_it->second.arguments_json.empty()));
                                    slot = occupied ? alloc_fresh_slot(-1) : alloc_fresh_slot(raw_idx);
                                    reasm.id_to_slot[jtc_id] = slot;
                                }
                                reasm.wire_index_to_slot[raw_idx] = slot;
                                reasm.wire_ordinal_to_slot[{raw_idx, ordinal}] = slot;
                            } else if (has_fn_name) {
                                bool need_new = false;
                                if (tc_arr.size() > 1) {
                                    auto ord_it = reasm.wire_ordinal_to_slot.find({raw_idx, ordinal});
                                    if (ord_it != reasm.wire_ordinal_to_slot.end()) {
                                        auto pc_it = pending_calls.find(ord_it->second);
                                        if (pc_it != pending_calls.end() && !pc_it->second.name.empty()) {
                                            need_new = true;
                                        } else {
                                            slot = ord_it->second;
                                        }
                                    }
                                }
                                if (!need_new && slot < 0) {
                                    auto idx_it = reasm.wire_index_to_slot.find(raw_idx);
                                    if (idx_it != reasm.wire_index_to_slot.end()) {
                                        auto pc_it = pending_calls.find(idx_it->second);
                                        if (pc_it != pending_calls.end() && !pc_it->second.name.empty()) {
                                            need_new = true;
                                        } else {
                                            slot = idx_it->second;
                                        }
                                    }
                                }
                                if (need_new || slot < 0) {
                                    slot = need_new ? alloc_fresh_slot(-1) : alloc_fresh_slot(raw_idx);
                                }
                                reasm.wire_index_to_slot[raw_idx] = slot;
                                reasm.wire_ordinal_to_slot[{raw_idx, ordinal}] = slot;
                            } else {
                                if (tc_arr.size() > 1) {
                                    auto ord_it = reasm.wire_ordinal_to_slot.find({raw_idx, ordinal});
                                    if (ord_it != reasm.wire_ordinal_to_slot.end()) {
                                        slot = ord_it->second;
                                    }
                                }
                                if (slot < 0) {
                                    auto idx_it = reasm.wire_index_to_slot.find(raw_idx);
                                    if (idx_it != reasm.wire_index_to_slot.end()) {
                                        slot = idx_it->second;
                                    }
                                }
                                if (slot < 0) {
                                    slot = alloc_fresh_slot(raw_idx);
                                    reasm.wire_index_to_slot[raw_idx] = slot;
                                    reasm.wire_ordinal_to_slot[{raw_idx, ordinal}] = slot;
                                }
                            }
                            // Only an explicit, contiguous index transition can close a call early.
                            // Keep the complete reassembly map for late/interleaved fragments. Final
                            // tool_calls remain authoritative and must exactly match each preview.
                            if (preview_open) {
                                if (jtc.get("index").as_num(-1) != slot || raw_idx != slot || slot < next_ready ||
                                    slot > next_ready + 1) {
                                    preview_open = false;
                                } else if (slot == next_ready + 1) {
                                    auto prev = pending_calls.find(next_ready);
                                    if (prev == pending_calls.end() || prev->second.arguments_json.empty() ||
                                        !is_valid_tool_call(prev->second)) {
                                        preview_open = false;
                                    } else {
                                        ToolCall ready = prev->second;
                                        if (ready.id.empty()) ready.id = "call_" + std::to_string(next_ready);
                                        opts.on_tool_call_ready(next_ready, ready);
                                        ++next_ready;
                                    }
                                }
                            }
                            ToolCall& acc = pending_calls[slot];
                            if (!jtc_id.empty()) {
                                acc.id = jtc_id;
                            }
                            if (jtc.has("extra_content") && jtc.get("extra_content").is_object()) {
                                const Json& ec = jtc.get("extra_content");
                                if (ec.has("google") && ec.get("google").is_object()) {
                                    const Json& g = ec.get("google");
                                    if (g.get("thought_signature").is_string() &&
                                        !g.get("thought_signature").as_str().empty()) {
                                        acc.thought_signature = g.get("thought_signature").as_str();
                                    } else if (g.get("thoughtSignature").is_string() &&
                                               !g.get("thoughtSignature").as_str().empty()) {
                                        acc.thought_signature = g.get("thoughtSignature").as_str();
                                    }
                                }
                            }
                            if (acc.thought_signature.empty()) {
                                if (jtc.get("thought_signature").is_string() &&
                                    !jtc.get("thought_signature").as_str().empty()) {
                                    acc.thought_signature = jtc.get("thought_signature").as_str();
                                } else if (jtc.get("thoughtSignature").is_string() &&
                                           !jtc.get("thoughtSignature").as_str().empty()) {
                                    acc.thought_signature = jtc.get("thoughtSignature").as_str();
                                }
                            }
                            if (jtc.has("function") && jtc.get("function").is_object()) {
                                const Json& fn = jtc.get("function");
                                if (fn.get("name").is_string() && !fn.get("name").as_str().empty()) {
                                    acc.name += fn.get("name").as_str();
                                }
                                if (fn.get("arguments").is_string()) {
                                    acc.arguments_json += fn.get("arguments").as_str();
                                } else if (fn.has("arguments") && fn.get("arguments").is_object()) {
                                    acc.arguments_json = fn.get("arguments").dump();
                                }
                            }
                        }
                    }
                }

                if (choice.get("finish_reason").is_string() && !choice.get("finish_reason").as_str().empty()) {
                    saw_finish = true;
                    preview_open = false;
                    chunk.finish_reason = choice.get("finish_reason").as_str();
                    if (chunk.finish_reason == "error") {
                        stream_error = true;
                        return false;
                    }
                    const bool is_trunc =
                        (chunk.finish_reason == "length" || chunk.finish_reason == "max_tokens");
                    if (is_trunc) truncated_finish = true;
                    flush_tool_calls(chunk, is_trunc);
                    should_emit = true;
                }
            }

            if (obj.has("usage") && obj.get("usage").is_object()) {
                const Json& u = obj.get("usage");
                chunk.usage.billed_usd = provider_billed_usd(u);
                chunk.usage.prompt_tokens = static_cast<uint32_t>(std::max<int64_t>(0, u.get("prompt_tokens").as_int(0)));
                chunk.usage.completion_tokens = static_cast<uint32_t>(std::max<int64_t>(0, u.get("completion_tokens").as_int(0)));
                chunk.has_usage = chunk.usage.prompt_tokens > 0 || chunk.usage.completion_tokens > 0;
                if (u.has("prompt_tokens_details") && u.get("prompt_tokens_details").is_object()) {
                    chunk.usage.cached_tokens = static_cast<uint32_t>(
                        std::max<int64_t>(0, u.get("prompt_tokens_details").get("cached_tokens").as_int(0)));
                } else if (u.has("cached_tokens")) {
                    chunk.usage.cached_tokens = static_cast<uint32_t>(
                        std::max<int64_t>(0, u.get("cached_tokens").as_int(0)));
                }
                should_emit = true;
            }

            if (obj.has("timings") && obj.get("timings").is_object()) {
                const Json& t = obj.get("timings");
                if (t.has("predicted_per_second")) {
                    chunk.usage.decode_tok_s = static_cast<float>(t.get("predicted_per_second").as_num(0.0));
                }
                if (t.has("prompt_per_second")) {
                    chunk.usage.prefill_tok_s = static_cast<float>(t.get("prompt_per_second").as_num(0.0));
                }
                if (chunk.usage.cached_tokens == 0 && t.has("cache_n")) {
                    chunk.usage.cached_tokens = static_cast<uint32_t>(
                        std::max<int64_t>(0, t.get("cache_n").as_int(0)));
                }
                should_emit = true;
            }

            // A separate timings event must not replace the last real usage report.
            chunk.usage.measured = chunk.has_usage;
            if (!chunk.has_usage) chunk.usage.cached_tokens = 0;
            if (chunk.usage.billed_usd) chunk.has_usage = true;

            if (obj.has("warpgrid_loop") && obj.get("warpgrid_loop").is_object()) {
                const Json& wl = obj.get("warpgrid_loop");
                if (wl.get("detected").as_bool(false)) {
                    chunk.warpgrid_loop_detected = true;
                    const std::string tier = wl.get("tier").as_str();
                    const std::string det  = wl.get("detail").as_str();
                    if (!tier.empty() && !det.empty()) {
                        chunk.warpgrid_loop_detail = tier + ": " + det;
                    } else if (!det.empty()) {
                        chunk.warpgrid_loop_detail = det;
                    } else {
                        chunk.warpgrid_loop_detail = tier;
                    }
                    should_emit = true;
                }
            }

            if (should_emit && on_chunk) {
                on_chunk(chunk);
            }
            if (StreamCancelScope::is_cancelled()) {
                cancelled = true;
                return false;
            }
            return true;
        }, err_out, cfg.api_key);

    if (cancelled) {
        err_out = "Cancelled by user";
        return false;
    }
    if (stream_error) {
        err_out = "Provider reported an SSE stream error";
        return false;
    }

    if (ok && !emitted_done && !saw_finish && pending_calls.empty() && detail::SingleAttemptScope::active()) {
        err_out = "connection closed before SSE completion";
        return false;
    }
    if (ok && !emitted_done) {
        ProviderChunk done_chunk;
        const bool had_pending = !pending_calls.empty();
        flush_tool_calls(done_chunk, had_pending);
        if (had_pending && !done_chunk.tool_calls.empty()) {
            done_chunk.finish_reason = "length";
        }
        done_chunk.done = true;
        if (on_chunk) on_chunk(done_chunk);
    }
    return ok;
}

bool OpenAICompatProvider::stream_chat(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    return stream_chat_with_options(
        messages, tool_schemas_json, cfg, CompletionOptions{}, on_chunk, err_out);
}

std::string OpenAICompatProvider::complete_smol(
    const std::string& prompt,
    const HarnessConfig& cfg,
    std::string& err_out) {
    err_out.clear();
    const std::string& ep = cfg.smol_endpoint.empty() ? cfg.endpoint : cfg.smol_endpoint;

    Json req = build_smol_request_json(
        prompt, cfg, CompletionOptions::background_no_cache_write());

    HttpResponse resp = http_post_json(chat_completions_url(ep), req.dump(), 60000, cfg.api_key);
    if (!resp.error.empty()) {
        err_out = resp.error;
        return "";
    }
    if (resp.status_code < 200 || resp.status_code >= 300) {
        err_out = "HTTP " + std::to_string(resp.status_code) + ": " + resp.body.substr(0, 256);
        return "";
    }

    Json j;
    if (!Json::try_parse(resp.body, j) || !j.is_object()) {
        err_out = "invalid JSON response from smol completion";
        return "";
    }
    if (j.has("choices") && j.get("choices").is_array() && !j.get("choices").as_arr().empty()) {
        const Json& c0 = j.get("choices").as_arr()[0];
        if (c0.has("message") && c0.get("message").is_object()) {
            return c0.get("message").get("content").as_str();
        }
        if (c0.has("text")) {
            return c0.get("text").as_str();
        }
    }
    err_out = "smol completion response missing choices[0].message.content";
    return "";
}

bool OpenAICompatProvider::poll_status(const HarnessConfig& cfg, std::string& status_json_out) {
    status_json_out.clear();
    HttpResponse resp = http_get(status_url(cfg.endpoint), 2000, cfg.api_key);
    if (!resp.error.empty() || resp.status_code != 200 || resp.body.empty()) {
        return false;
    }
    status_json_out = std::move(resp.body);
    return true;
}

bool WarpGridProvider::stream_chat(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    HarnessConfig wg_cfg = cfg;
    if (wg_cfg.provider.empty() || wg_cfg.provider == "openai") {
        wg_cfg.provider = "warpgrid";
    }
    return stream_chat_with_options(
        messages, tool_schemas_json, wg_cfg, default_opts_, on_chunk, err_out);
}

std::string WarpGridProvider::complete_smol(
    const std::string& prompt,
    const HarnessConfig& cfg,
    std::string& err_out) {
    return OpenAICompatProvider::complete_smol(prompt, cfg, err_out);
}

void MockProvider::enqueue_text(const std::string& content,
                                const std::string& reasoning,
                                UsageStats usage,
                                size_t chunk_size) {
    ScriptedResponse r;
    r.content = content;
    r.reasoning = reasoning;
    r.finish_reason = "stop";
    r.usage = usage;
    r.chunk_size = chunk_size;
    queue_.push_back(std::move(r));
}

void MockProvider::enqueue_tool_calls(std::vector<ToolCall> calls,
                                      const std::string& content,
                                      const std::string& reasoning,
                                      UsageStats usage) {
    ScriptedResponse r;
    r.content = content;
    r.reasoning = reasoning;
    r.tool_calls = std::move(calls);
    r.finish_reason = "tool_calls";
    r.usage = usage;
    queue_.push_back(std::move(r));
}

bool MockProvider::stream_chat(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    (void)tool_schemas_json;
    (void)cfg;
    err_out.clear();
    recorded_requests_.push_back(messages);

    ScriptedResponse resp;
    if (!queue_.empty()) {
        resp = std::move(queue_.front());
        queue_.pop_front();
        if (!resp.error.empty()) {
            err_out = resp.error; // scripted provider failure (e.g. "HTTP 400: ...")
            return false;
        }
    } else {
        resp.content = "[mock] ready";
        resp.finish_reason = "stop";
        resp.usage.prompt_tokens = 128;
        resp.usage.cached_tokens = 64;
        resp.usage.completion_tokens = 4;
        resp.usage.decode_tok_s = 80.0f;
        resp.usage.prefill_tok_s = 500.0f;
    }

    size_t step = resp.chunk_size == 0 ? 16 : resp.chunk_size;
    for (size_t i = 0; i < resp.reasoning.size(); i += step) {
        if (StreamCancelScope::is_cancelled()) {
            err_out = "Cancelled by user";
            return false;
        }
        ProviderChunk c;
        c.reasoning_delta = resp.reasoning.substr(i, step);
        if (on_chunk) on_chunk(c);
    }
    for (size_t i = 0; i < resp.content.size(); i += step) {
        if (StreamCancelScope::is_cancelled()) {
            err_out = "Cancelled by user";
            return false;
        }
        ProviderChunk c;
        c.content_delta = resp.content.substr(i, step);
        if (on_chunk) on_chunk(c);
    }
    if (StreamCancelScope::is_cancelled()) {
        err_out = "Cancelled by user";
        return false;
    }

    ProviderChunk fin;
    fin.tool_calls = std::move(resp.tool_calls);
    fin.finish_reason = resp.finish_reason;
    fin.has_usage = true;
    fin.usage = resp.usage;
    fin.done = true;
    if (on_chunk) on_chunk(fin);
    return true;
}

std::string MockProvider::complete_smol(
    const std::string& prompt,
    const HarnessConfig& cfg,
    std::string& err_out) {
    (void)prompt;
    (void)cfg;
    err_out.clear();
    if (!smol_queue_.empty()) {
        std::string s = std::move(smol_queue_.front());
        smol_queue_.pop_front();
        return s;
    }
    return default_smol_;
}

bool MockProvider::poll_status(const HarnessConfig& cfg, std::string& status_json_out) {
    (void)cfg;
    if (status_json_.empty()) return false;
    status_json_out = status_json_;
    return true;
}

} // namespace wh
