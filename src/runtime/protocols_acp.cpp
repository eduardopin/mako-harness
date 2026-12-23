#include "protocols_internal.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <istream>
#include <ostream>
#include <sstream>

namespace wh {

using namespace protocol_detail;

namespace {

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
