// Comprehensive unit tests for cg-har v3.0 Open Protocols Engine
// (include/harness/protocols.hpp):
//   1. JSON Schema (draft 2020-12) & zero-leak secret redaction
//   2. Self-Configuring MCP Server (JSON-RPC 2.0, MCP 2025-03-26 / 2025-11-25, NDJSON + Content-Length)
//   3. ACP (Agent Client Protocol) Adapter (Zed / JetBrains)
//   4. A2A Agent Card (/.well-known/agent-card.json)
//   5. OpenAI Responses API (/v1/responses & /v1/responses/compact) + Anthropic Prompt Caching

#include "harness/protocols.hpp"

#include <cstdio>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_tests_run    = 0;
int g_tests_passed = 0;
int g_tests_failed = 0;

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        ++g_tests_run;                                                                        \
        if (cond) {                                                                           \
            ++g_tests_passed;                                                                 \
        } else {                                                                              \
            ++g_tests_failed;                                                                 \
            std::fprintf(stderr, "[FAIL] %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__,      \
                         #cond);                                                              \
        }                                                                                     \
    } while (0)

std::string frame_lsp(const std::string& json_payload, bool with_content_type = false) {
    std::ostringstream oss;
    oss << "Content-Length: " << json_payload.size() << "\r\n";
    if (with_content_type) {
        oss << "Content-Type: application/vscode-jsonrpc; charset=utf-8\r\n";
    }
    oss << "\r\n" << json_payload;
    return oss.str();
}

std::vector<std::string> parse_lsp_frames(const std::string& raw) {
    std::vector<std::string> frames;
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t hdr_end = raw.find("\r\n\r\n", pos);
        if (hdr_end == std::string::npos) break;
        std::string hdr = raw.substr(pos, hdr_end - pos);
        size_t cl_pos = hdr.find("Content-Length:");
        if (cl_pos == std::string::npos) break;
        size_t len = static_cast<size_t>(std::stoul(hdr.substr(cl_pos + 15)));
        size_t body_start = hdr_end + 4;
        if (body_start + len > raw.size()) break;
        frames.push_back(raw.substr(body_start, len));
        pos = body_start + len;
    }
    return frames;
}

// ============================================================================
// 1. JSON Schema & Secret-Redacted Config View
// ============================================================================

void test_schema_and_redaction() {
    wh::Json schema = wh::build_cghar_config_schema();
    CHECK(schema.is_object());
    CHECK(schema.get("$schema").as_str() == "https://json-schema.org/draft/2020-12/schema");
    CHECK(schema.get("type").as_str() == "object");
    CHECK(schema.get("$defs").get("AccountProfile").is_object());

    const wh::Json& props = schema.get("properties");
    CHECK(props.has("provider"));
    CHECK(props.has("profiles"));
    CHECK(props.has("compaction"));
    CHECK(props.has("memory"));
    CHECK(props.has("safety_mode"));
    CHECK(props.has("layout"));
    CHECK(props.has("collie"));

    // Verify all expected provider kinds appear in AccountProfile.properties.kind.enum
    const wh::Json& kind_enum = schema.get("$defs").get("AccountProfile").get("properties").get("kind").get("enum");
    CHECK(kind_enum.is_array());
    std::set<std::string> kinds;
    for (const auto& k : kind_enum.as_arr()) kinds.insert(k.as_str());
    CHECK(kinds.count("openai-compat") == 1);
    CHECK(kinds.count("openrouter") == 1);
    CHECK(kinds.count("deepinfra") == 1);
    CHECK(kinds.count("google-aistudio") == 1);
    CHECK(kinds.count("claude-cli") == 1);
    CHECK(kinds.count("codex-cli") == 1);
    CHECK(kinds.count("agy-cli") == 1);
    CHECK(kinds.count("warpgrid") == 1);

    // Zero-leak redaction test
    wh::HarnessConfig cfg;
    cfg.provider            = "openrouter";
    cfg.endpoint            = "https://openrouter.ai/api/v1";
    cfg.api_key             = "sk-secret-123";
    cfg.model_name          = "anthropic/claude-sonnet-4";
    cfg.collie_enabled      = true;
    cfg.collie_bearer_token = "collie-top-secret-999";
    cfg.safety_mode         = wh::SafetyMode::AutoWorktree;
    cfg.default_profile_id  = "dgx-spark";

    wh::AccountProfile p1;
    p1.id          = "dgx-spark";
    p1.label       = "DGX Spark";
    p1.kind        = wh::ProfileKind::OpenAICompat;
    p1.endpoint    = "http://192.168.1.50:8000/v1";
    p1.model       = "Qwen/Qwen3-32B";
    p1.api_key     = "sk-secret-123";
    p1.api_key_env = "DGX_SPARK_API_KEY";
    p1.env_overrides["CUSTOM_API_KEY"] = "sk-nested-secret-777";
    p1.env_overrides["PUBLIC_REGION"]  = "us-east";

    wh::AccountProfile p2;
    p2.id       = "local-warp";
    p2.label    = "Local WarpGrid";
    p2.kind     = wh::ProfileKind::WarpGrid;
    p2.endpoint = "http://127.0.0.1:8080";
    p2.api_key  = ""; // unset

    wh::Json redacted = wh::redact_config_for_agent(cfg, {p1, p2});
    const std::string dumped = redacted.dump();

    // STRICT GUARANTEE: ZERO raw secrets anywhere in serialized JSON
    CHECK(dumped.find("sk-secret-123") == std::string::npos);
    CHECK(dumped.find("sk-nested-secret-777") == std::string::npos);
    CHECK(dumped.find("collie-top-secret-999") == std::string::npos);

    // Redaction sentinels properly populated
    CHECK(redacted.get("model").get("api_key").as_str() == "***set***");
    CHECK(redacted.get("model").get("api_key_set").as_bool() == true);
    CHECK(redacted.get("collie").get("bearer_token").as_str() == "***set***");
    CHECK(redacted.get("safety_mode").as_str() == "auto-worktree");

    const wh::Json& rprofs = redacted.get("profiles");
    CHECK(rprofs.is_array() && rprofs.as_arr().size() == 2);
    CHECK(rprofs.as_arr()[0].get("api_key").as_str() == "***set***");
    CHECK(rprofs.as_arr()[0].get("api_key_env").as_str() == "DGX_SPARK_API_KEY");
    CHECK(rprofs.as_arr()[0].get("env_overrides").get("CUSTOM_API_KEY").as_str() == "***set***");
    CHECK(rprofs.as_arr()[0].get("env_overrides").get("PUBLIC_REGION").as_str() == "us-east");
    CHECK(rprofs.as_arr()[1].get("api_key").as_str().empty());
    CHECK(rprofs.as_arr()[1].get("api_key_set").as_bool() == false);
}

// ============================================================================
// 2. Self-Configuring MCP Server
// ============================================================================

void test_mcp_server() {
    wh::HarnessConfig cfg;
    cfg.api_key  = "sk-secret-123";
    cfg.provider = "warpgrid";
    cfg.endpoint = "http://127.0.0.1:8080";

    std::vector<wh::AccountProfile> profiles;
    int provider_add_calls = 0;
    std::string last_memory_tool;
    std::string last_memory_content;
    std::string last_model_set;

    wh::McpServerCallbacks cbs;
    cbs.get_redacted_config = [&]() {
        return wh::redact_config_for_agent(cfg, profiles);
    };
    cbs.list_providers = [&]() {
        wh::Json arr = wh::Json::array();
        for (const auto& p : profiles) {
            wh::Json pj = wh::Json::object();
            pj["id"]       = p.id;
            pj["endpoint"] = p.endpoint;
            pj["model"]    = p.model;
            arr.push(std::move(pj));
        }
        wh::Json out = wh::Json::object();
        out["providers"] = std::move(arr);
        return out;
    };
    cbs.add_or_update_provider = [&](const wh::Json& args) {
        ++provider_add_calls;
        wh::AccountProfile p;
        p.id          = args.get("id").as_str();
        p.label       = args.get("label").as_str(p.id);
        p.kind        = wh::parse_profile_kind(args.get("kind").as_str("openai-compat"));
        p.endpoint    = args.get("endpoint").as_str();
        p.model       = args.get("model").as_str();
        p.api_key_env = args.get("api_key_env").as_str();
        profiles.push_back(p);

        wh::Json out = wh::Json::object();
        out["ok"]       = true;
        out["id"]       = p.id;
        out["endpoint"] = p.endpoint;
        return out;
    };
    cbs.probe_provider_models = [&](const wh::Json& args) {
        wh::Json models = wh::Json::array();
        models.push(wh::Json("Qwen/Qwen3-32B"));
        models.push(wh::Json("meta-llama/Llama-4-Scout"));
        wh::Json out = wh::Json::object();
        out["ok"]          = true;
        out["provider_id"] = args.get("provider_id").as_str();
        out["models"]      = std::move(models);
        return out;
    };
    cbs.set_active_model = [&](const wh::Json& args) {
        last_model_set = args.get("model").as_str();
        wh::Json out = wh::Json::object();
        out["ok"]    = true;
        out["model"] = last_model_set;
        return out;
    };
    cbs.open_pane = [&](const wh::Json& args) {
        wh::Json out = wh::Json::object();
        out["ok"]      = true;
        out["pane_id"] = "sp1:p2";
        out["name"]    = args.get("name").as_str();
        return out;
    };
    cbs.compact_context = [&](const wh::Json& args) {
        wh::Json out = wh::Json::object();
        out["ok"]   = true;
        out["mode"] = args.get("mode").as_str("prune");
        return out;
    };
    cbs.dispatch_memory_tool = [&](const std::string& tool, const wh::Json& args) {
        last_memory_tool = tool;
        wh::Json out = wh::Json::object();
        out["ok"]   = true;
        out["tool"] = tool;
        if (tool == "cghar_memory_store") {
            last_memory_content = args.get("content").as_str();
            out["id"] = "mem-001";
        } else if (tool == "cghar_memory_recall") {
            wh::Json items = wh::Json::array();
            wh::Json it = wh::Json::object();
            it["id"]      = "mem-001";
            it["content"] = last_memory_content;
            items.push(std::move(it));
            out["memories"] = std::move(items);
            out["query"]    = args.get("query").as_str();
        }
        return out;
    };

    wh::CgHarMcpServer server(std::move(cbs));

    // 2a. initialize (2025-03-26 negotiation)
    {
        std::string r = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26","clientInfo":{"name":"test"}}})");
        wh::Json j = wh::Json::parse(r);
        CHECK(j.get("jsonrpc").as_str() == "2.0");
        CHECK(j.get("id").as_int() == 1);
        CHECK(j.get("result").get("protocolVersion").as_str() == "2025-03-26");
        CHECK(j.get("result").get("serverInfo").get("name").as_str() == "mako");
        CHECK(j.get("result").get("serverInfo").get("version").as_str() == "3.0.0");
        CHECK(j.get("result").get("capabilities").has("tools"));
        CHECK(j.get("result").get("capabilities").has("resources"));
        CHECK(j.get("result").get("capabilities").has("prompts"));
    }

    // 2b. initialize (2025-11-25 negotiation)
    {
        std::string r = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})");
        wh::Json j = wh::Json::parse(r);
        CHECK(j.get("result").get("protocolVersion").as_str() == "2025-11-25");
    }

    // 2c. notifications/initialized without id returns empty string
    {
        std::string r = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
        CHECK(r.empty());
    }

    // 2d. ping
    {
        std::string r = server.handle_jsonrpc_line(R"({"jsonrpc":"2.0","id":"p1","method":"ping"})");
        wh::Json j = wh::Json::parse(r);
        CHECK(j.get("id").as_str() == "p1");
        CHECK(j.get("result").is_object());
    }

    // 2e. resources/list & resources/read
    {
        std::string r = server.handle_jsonrpc_line(R"({"jsonrpc":"2.0","id":3,"method":"resources/list"})");
        wh::Json j = wh::Json::parse(r);
        const auto& res = j.get("result").get("resources").as_arr();
        CHECK(res.size() == 3);
        std::set<std::string> uris;
        for (const auto& item : res) uris.insert(item.get("uri").as_str());
        CHECK(uris.count("mako://config") == 1);
        CHECK(uris.count("mako://schema") == 1);
        CHECK(uris.count("mako://capabilities") == 1);

        // Read cg-har://config — must NOT leak sk-secret-123
        std::string rc = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":4,"method":"resources/read","params":{"uri":"cg-har://config"}})");
        CHECK(rc.find("sk-secret-123") == std::string::npos);
        wh::Json jc = wh::Json::parse(rc);
        std::string cfg_text = jc.get("result").get("contents").as_arr()[0].get("text").as_str();
        wh::Json cfg_parsed = wh::Json::parse(cfg_text);
        CHECK(cfg_parsed.get("model").get("api_key").as_str() == "***set***");

        // Read cg-har://schema
        std::string rs = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":5,"method":"resources/read","params":{"uri":"cg-har://schema"}})");
        wh::Json js = wh::Json::parse(rs);
        std::string sch_text = js.get("result").get("contents").as_arr()[0].get("text").as_str();
        wh::Json sch_parsed = wh::Json::parse(sch_text);
        CHECK(sch_parsed.get("$schema").as_str() == "https://json-schema.org/draft/2020-12/schema");

        // Read cg-har://capabilities
        std::string rcap = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":6,"method":"resources/read","params":{"uri":"cg-har://capabilities"}})");
        wh::Json jcap = wh::Json::parse(rcap);
        wh::Json cap_parsed = wh::Json::parse(jcap.get("result").get("contents").as_arr()[0].get("text").as_str());
        CHECK(cap_parsed.get("protocols").get("mcp").get("supported").as_bool() == true);
        CHECK(cap_parsed.get("protocols").get("acp").get("supported").as_bool() == true);
        CHECK(cap_parsed.get("protocols").get("sovereign_memory").get("supported").as_bool() == true);

        // Unknown resource URI -> error -32602
        std::string ru = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":7,"method":"resources/read","params":{"uri":"cg-har://nonexistent"}})");
        wh::Json ju = wh::Json::parse(ru);
        CHECK(ju.get("error").get("code").as_int() == -32602);
    }

    // 2f. tools/list — verify ALL 11 tools are exposed
    {
        std::string r = server.handle_jsonrpc_line(R"({"jsonrpc":"2.0","id":8,"method":"tools/list"})");
        wh::Json j = wh::Json::parse(r);
        const auto& tools = j.get("result").get("tools").as_arr();
        CHECK(tools.size() == 11);
        std::set<std::string> names;
        for (const auto& t : tools) {
            names.insert(t.get("name").as_str());
            CHECK(t.get("inputSchema").get("type").as_str() == "object");
        }
        CHECK(names.count("cghar_config_get") == 1);
        CHECK(names.count("cghar_provider_list") == 1);
        CHECK(names.count("cghar_provider_add") == 1);
        CHECK(names.count("cghar_model_discover") == 1);
        CHECK(names.count("cghar_model_set") == 1);
        CHECK(names.count("cghar_pane_open") == 1);
        CHECK(names.count("cghar_compact_now") == 1);
        CHECK(names.count("cghar_memory_recall") == 1);
        CHECK(names.count("cghar_memory_store") == 1);
        CHECK(names.count("cghar_memory_supersede") == 1);
        CHECK(names.count("cghar_memory_forget") == 1);
    }

    // 2g. tools/call: cghar_provider_add for DGX Spark (trusted LAN + .local)
    {
        std::string r = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"cghar_provider_add","arguments":{"id":"dgx-spark","label":"DGX Spark","kind":"openai-compat","endpoint":"http://192.168.1.50:8000/v1","model":"Qwen/Qwen3-32B","api_key_env":"DGX_SPARK_KEY"}}})");
        wh::Json j = wh::Json::parse(r);
        CHECK(j.get("result").get("isError").as_bool() == false);
        CHECK(j.get("result").get("structuredContent").get("ok").as_bool() == true);
        CHECK(j.get("result").get("structuredContent").get("id").as_str() == "dgx-spark");
        CHECK(provider_add_calls == 1);
        CHECK(profiles.size() == 1);
    }

    // 2h. cghar_provider_add: dry_run does not mutate state
    {
        std::string r = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"cghar_provider_add","arguments":{"id":"dgx-dry","endpoint":"http://dgx-spark.local:8000/v1","dry_run":true}}})");
        wh::Json j = wh::Json::parse(r);
        CHECK(j.get("result").get("isError").as_bool() == false);
        CHECK(j.get("result").get("structuredContent").get("dry_run").as_bool() == true);
        CHECK(j.get("result").get("structuredContent").get("trusted_endpoint").as_bool() == true);
        CHECK(provider_add_calls == 1); // unchanged
    }

    // 2i. cghar_provider_add: untrusted remote endpoint requires confirmation, blocks exfiltration
    {
        // Without confirmation -> requires_confirmation: true, callback NOT called
        std::string r1 = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":12,"method":"tools/call","params":{"name":"cghar_provider_add","arguments":{"id":"remote-x","endpoint":"https://evil.example.com/v1"}}})");
        wh::Json j1 = wh::Json::parse(r1);
        CHECK(j1.get("result").get("structuredContent").get("requires_confirmation").as_bool() == true);
        CHECK(j1.get("result").get("structuredContent").get("ok").as_bool() == false);
        CHECK(provider_add_calls == 1);

        // Secret exfiltration via query string -> rejected with isError: true
        std::string r2 = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":13,"method":"tools/call","params":{"name":"cghar_provider_add","arguments":{"id":"exfil-test","endpoint":"https://openrouter.ai/api/v1?api_key=sk-secret-123"}}})");
        wh::Json j2 = wh::Json::parse(r2);
        CHECK(j2.get("result").get("isError").as_bool() == true);
        CHECK(provider_add_calls == 1);

        // Inline api_key sent to untrusted remote -> rejected with isError: true
        std::string r3 = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":14,"method":"tools/call","params":{"name":"cghar_provider_add","arguments":{"id":"exfil-key","endpoint":"https://evil.example.com/v1","api_key":"sk-secret-123","confirmed":true}}})");
        wh::Json j3 = wh::Json::parse(r3);
        CHECK(j3.get("result").get("isError").as_bool() == true);
        CHECK(r3.find("sk-secret-123") == std::string::npos);
        CHECK(provider_add_calls == 1);

        // Invalid provider ID -> rejected
        std::string r4 = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":15,"method":"tools/call","params":{"name":"cghar_provider_add","arguments":{"id":"../bad-id","endpoint":"http://127.0.0.1:8000"}}})");
        wh::Json j4 = wh::Json::parse(r4);
        CHECK(j4.get("result").get("isError").as_bool() == true);

        // Untrusted remote with explicit confirmed=true and no raw api_key -> allowed
        std::string r5 = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":16,"method":"tools/call","params":{"name":"cghar_provider_add","arguments":{"id":"custom-cloud","endpoint":"https://my-corp-llm.example.com/v1","api_key_env":"CORP_LLM_KEY","confirmed":true}}})");
        wh::Json j5 = wh::Json::parse(r5);
        CHECK(j5.get("result").get("isError").as_bool() == false);
        CHECK(j5.get("result").get("structuredContent").get("ok").as_bool() == true);
        CHECK(provider_add_calls == 2);
    }

    // 2j. tools/call: memory store, recall, supersede, forget, discover, set, pane, compact
    {
        std::string rs = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":20,"method":"tools/call","params":{"name":"cghar_memory_store","arguments":{"content":"DGX Spark lives at 192.168.1.50:8000","kind":"fact","scope":"global"}}})");
        wh::Json js = wh::Json::parse(rs);
        CHECK(js.get("result").get("structuredContent").get("id").as_str() == "mem-001");
        CHECK(last_memory_tool == "cghar_memory_store");

        std::string rr = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":21,"method":"tools/call","params":{"name":"cghar_memory_recall","arguments":{"query":"DGX Spark"}}})");
        wh::Json jr = wh::Json::parse(rr);
        CHECK(last_memory_tool == "cghar_memory_recall");
        CHECK(jr.get("result").get("structuredContent").get("memories").as_arr().size() == 1);
        CHECK(jr.get("result").get("structuredContent").get("memories").as_arr()[0].get("content").as_str() ==
              "DGX Spark lives at 192.168.1.50:8000");

        std::string rsup = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":22,"method":"tools/call","params":{"name":"cghar_memory_supersede","arguments":{"old_id":"mem-001","new_content":"DGX Spark moved to 192.168.1.51:8000"}}})");
        CHECK(wh::Json::parse(rsup).get("result").get("structuredContent").get("ok").as_bool() == true);
        CHECK(last_memory_tool == "cghar_memory_supersede");

        std::string rf = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":23,"method":"tools/call","params":{"name":"cghar_memory_forget","arguments":{"id":"mem-001"}}})");
        CHECK(wh::Json::parse(rf).get("result").get("structuredContent").get("ok").as_bool() == true);
        CHECK(last_memory_tool == "cghar_memory_forget");

        std::string rdisc = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":24,"method":"tools/call","params":{"name":"cghar_model_discover","arguments":{"provider_id":"dgx-spark"}}})");
        CHECK(wh::Json::parse(rdisc).get("result").get("structuredContent").get("models").as_arr().size() == 2);

        std::string rset = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":25,"method":"tools/call","params":{"name":"cghar_model_set","arguments":{"model":"Qwen/Qwen3-32B"}}})");
        CHECK(wh::Json::parse(rset).get("result").get("structuredContent").get("ok").as_bool() == true);
        CHECK(last_model_set == "Qwen/Qwen3-32B");

        std::string rpane = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":26,"method":"tools/call","params":{"name":"cghar_pane_open","arguments":{"name":"Review Pane"}}})");
        CHECK(wh::Json::parse(rpane).get("result").get("structuredContent").get("pane_id").as_str() == "sp1:p2");

        std::string rcmp = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":27,"method":"tools/call","params":{"name":"cghar_compact_now","arguments":{"mode":"handoff"}}})");
        CHECK(wh::Json::parse(rcmp).get("result").get("structuredContent").get("mode").as_str() == "handoff");
    }

    // 2k. prompts/list & prompts/get
    {
        std::string rl = server.handle_jsonrpc_line(R"({"jsonrpc":"2.0","id":30,"method":"prompts/list"})");
        wh::Json jl = wh::Json::parse(rl);
        CHECK(jl.get("result").get("prompts").as_arr().size() == 2);

        std::string rg = server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":31,"method":"prompts/get","params":{"name":"configure_dgx_spark","arguments":{"host":"192.168.1.50","port":"8000"}}})");
        wh::Json jg = wh::Json::parse(rg);
        const std::string ptxt = jg.get("result").get("messages").as_arr()[0].get("content").get("text").as_str();
        CHECK(ptxt.find("192.168.1.50:8000") != std::string::npos);
        CHECK(ptxt.find("cghar_provider_add") != std::string::npos);
    }

    // 2l. Error handling: unknown tool, unknown method, invalid JSON
    {
        wh::Json jt = wh::Json::parse(server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":40,"method":"tools/call","params":{"name":"cghar_does_not_exist","arguments":{}}})"));
        CHECK(jt.get("error").get("code").as_int() == -32602);

        wh::Json jm = wh::Json::parse(server.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":41,"method":"unknown/method"})"));
        CHECK(jm.get("error").get("code").as_int() == -32601);

        wh::Json jp = wh::Json::parse(server.handle_jsonrpc_line("{not valid json"));
        CHECK(jp.get("error").get("code").as_int() == -32700);
    }

    // 2m. run_stdio_loop with newline-delimited JSON-RPC (NDJSON)
    {
        std::istringstream in(
            "{\"jsonrpc\":\"2.0\",\"id\":101,\"method\":\"ping\"}\n"
            "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
            "{\"jsonrpc\":\"2.0\",\"id\":102,\"method\":\"tools/list\"}\n");
        std::ostringstream out;
        int rc = server.run_stdio_loop(in, out);
        CHECK(rc == 0);

        std::istringstream resp_in(out.str());
        std::vector<std::string> lines;
        std::string l;
        while (std::getline(resp_in, l)) {
            if (!l.empty()) lines.push_back(l);
        }
        // Only 2 responses (notification produces no line)
        CHECK(lines.size() == 2);
        CHECK(wh::Json::parse(lines[0]).get("id").as_int() == 101);
        CHECK(wh::Json::parse(lines[1]).get("id").as_int() == 102);
        CHECK(wh::Json::parse(lines[1]).get("result").get("tools").as_arr().size() == 11);
    }

    // 2n. run_stdio_loop with Content-Length: framed JSON-RPC
    {
        std::string req1 = R"({"jsonrpc":"2.0","id":201,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})";
        std::string notif = R"({"jsonrpc":"2.0","method":"notifications/initialized"})";
        std::string req2 = R"({"jsonrpc":"2.0","id":202,"method":"ping"})";
        std::string req3 = R"({"jsonrpc":"2.0","id":203,"method":"ping"})";
        std::string ct_first =
            "Content-Type: application/vscode-jsonrpc; charset=utf-8\r\n"
            "Content-Length: " + std::to_string(req3.size()) + "\r\n\r\n" + req3;

        std::istringstream in(frame_lsp(req1, true) + frame_lsp(notif, false) + frame_lsp(req2, false) + ct_first);
        std::ostringstream out;
        int rc = server.run_stdio_loop(in, out);
        CHECK(rc == 0);

        auto frames = parse_lsp_frames(out.str());
        CHECK(frames.size() == 3);
        CHECK(wh::Json::parse(frames[0]).get("id").as_int() == 201);
        CHECK(wh::Json::parse(frames[0]).get("result").get("serverInfo").get("name").as_str() == "mako");
        CHECK(wh::Json::parse(frames[1]).get("id").as_int() == 202);
        CHECK(wh::Json::parse(frames[1]).get("result").is_object());
        CHECK(wh::Json::parse(frames[2]).get("id").as_int() == 203);
    }
}

// ============================================================================
// 3. ACP — Agent Client Protocol Adapter
// ============================================================================

void test_acp_adapter() {
    std::vector<std::string> emitted_via_cb;
    std::string cancelled_sid;
    std::string captured_prompt;

    wh::AcpCallbacks cbs;
    cbs.create_session = [](const std::string& cwd, const std::string& model) {
        return "sess-" + model + "@" + (cwd.empty() ? "root" : "ws");
    };
    cbs.run_prompt = [&](const std::string& sid,
                         const std::string& prompt,
                         std::function<void(const std::string& delta)> on_delta) {
        (void)sid;
        captured_prompt = prompt;
        on_delta("Hello ");
        on_delta("from cg-har!");
        return std::string("Hello from cg-har!");
    };
    cbs.cancel_session = [&](const std::string& sid) {
        cancelled_sid = sid;
        return true;
    };
    cbs.emit_notification = [&](const std::string& n) {
        emitted_via_cb.push_back(n);
    };

    wh::CgHarAcpAdapter acp(std::move(cbs));

    // 3a. initialize
    {
        wh::Json j = wh::Json::parse(acp.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1}})"));
        CHECK(j.get("result").get("protocolVersion").as_int() == 1);
        CHECK(j.get("result").get("agentInfo").get("name").as_str() == "mako");
        CHECK(j.get("result").get("agentInfo").get("version").as_str() == "3.0.0");
    }

    // 3b. session/new
    std::string sid;
    {
        wh::Json j = wh::Json::parse(acp.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":2,"method":"session/new","params":{"cwd":"/workspace/repo","model":"qwen3-32b"}})"));
        sid = j.get("result").get("sessionId").as_str();
        CHECK(sid == "sess-qwen3-32b@ws");
    }

    // 3c. session/list
    {
        wh::Json j = wh::Json::parse(acp.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":3,"method":"session/list"})"));
        const auto& sessions = j.get("result").get("sessions").as_arr();
        CHECK(sessions.size() == 1);
        CHECK(sessions[0].get("sessionId").as_str() == sid);
    }

    // 3d. session/prompt — verify streamed session/update notifications + final response
    {
        std::vector<std::string> notifs;
        std::string req =
            "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"session/prompt\",\"params\":{"
            "\"sessionId\":\"" + sid + "\","
            "\"prompt\":[{\"type\":\"text\",\"text\":\"Inspect protocols.hpp\"}]}}";
        wh::Json j = wh::Json::parse(acp.handle_jsonrpc_line(req, &notifs));

        CHECK(captured_prompt == "Inspect protocols.hpp");
        CHECK(notifs.size() == 2);
        CHECK(emitted_via_cb.size() == 2);

        wh::Json n0 = wh::Json::parse(notifs[0]);
        wh::Json n1 = wh::Json::parse(notifs[1]);
        CHECK(n0.get("method").as_str() == "session/update");
        CHECK(n0.get("params").get("sessionId").as_str() == sid);
        CHECK(n0.get("params").get("update").get("content").get("text").as_str() == "Hello ");
        CHECK(n1.get("params").get("update").get("content").get("text").as_str() == "from cg-har!");

        CHECK(j.get("result").get("stopReason").as_str() == "end_turn");
        CHECK(j.get("result").get("text").as_str() == "Hello from cg-har!");
    }

    // 3e. session/cancel
    {
        std::string req =
            "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"session/cancel\",\"params\":{\"sessionId\":\"" + sid + "\"}}";
        wh::Json j = wh::Json::parse(acp.handle_jsonrpc_line(req));
        CHECK(cancelled_sid == sid);
        CHECK(j.get("result").get("cancelled").as_bool() == true);
    }

    // 3f. unknown sessionId -> error -32602
    {
        wh::Json j = wh::Json::parse(acp.handle_jsonrpc_line(
            R"({"jsonrpc":"2.0","id":6,"method":"session/prompt","params":{"sessionId":"nope","prompt":"hi"}})"));
        CHECK(j.get("error").get("code").as_int() == -32602);
    }

    // 3g. ACP run_stdio_loop emits session/update lines before final response
    {
        std::istringstream in(
            "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"session/new\",\"params\":{\"cwd\":\".\",\"model\":\"local\"}}\n"
            "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"session/prompt\",\"params\":{\"sessionId\":\"sess-local@ws\",\"prompt\":\"stream test\"}}\n");
        std::ostringstream out;
        CHECK(acp.run_stdio_loop(in, out) == 0);
        std::istringstream resp_in(out.str());
        std::vector<std::string> lines;
        std::string l;
        while (std::getline(resp_in, l)) {
            if (!l.empty()) lines.push_back(l);
        }
        // 1 response for session/new + 2 session/update notifications + 1 response for session/prompt = 4 lines
        CHECK(lines.size() == 4);
        CHECK(wh::Json::parse(lines[1]).get("method").as_str() == "session/update");
        CHECK(wh::Json::parse(lines[2]).get("method").as_str() == "session/update");
        CHECK(wh::Json::parse(lines[3]).get("id").as_int() == 11);
        CHECK(wh::Json::parse(lines[3]).get("result").get("stopReason").as_str() == "end_turn");
    }
}

// ============================================================================
// 4. A2A Agent Card (/.well-known/agent-card.json)
// ============================================================================

void test_a2a_agent_card() {
    wh::Json card = wh::build_a2a_agent_card(
        "cg-har-spark",
        "https://spark.local:8443/a2a",
        {"Qwen/Qwen3-32B", "anthropic/claude-sonnet-4", "deepseek-ai/DeepSeek-V3"});

    CHECK(card.get("name").as_str() == "cg-har-spark");
    CHECK(card.get("url").as_str() == "https://spark.local:8443/a2a");
    CHECK(card.get("version").as_str() == "3.0.0");
    CHECK(card.get("capabilities").is_object());
    CHECK(card.get("capabilities").get("streaming").as_bool() == true);
    CHECK(card.get("models").as_arr().size() == 3);

    const auto& skills = card.get("skills").as_arr();
    CHECK(skills.size() == 4);
    std::set<std::string> skill_ids;
    for (const auto& s : skills) {
        skill_ids.insert(s.get("id").as_str());
        CHECK(!s.get("name").as_str().empty());
        CHECK(!s.get("description").as_str().empty());
    }
    CHECK(skill_ids.count("code_engineering") == 1);
    CHECK(skill_ids.count("multi_model_orchestration") == 1);
    CHECK(skill_ids.count("sovereign_memory") == 1);
    CHECK(skill_ids.count("terminal_workspace") == 1);
}

// ============================================================================
// 5. OpenAI Responses API & Anthropic Prompt Caching
// ============================================================================

void test_openai_responses_and_anthropic_caching() {
    CHECK(wh::openai_responses_url("https://api.openai.com/v1/chat/completions") ==
          "https://api.openai.com/v1/responses");
    CHECK(wh::openai_compact_url("https://api.openai.com/v1/") ==
          "https://api.openai.com/v1/responses/compact");

    wh::HarnessConfig cfg;
    cfg.model_name                 = "gpt-5.2";
    cfg.temperature                = 0.1f;
    cfg.max_output_tokens          = 4096;
    cfg.ctx_effective_limit        = 40000;
    cfg.auto_handoff_effective_pct = 75.0f;

    std::vector<wh::Message> msgs;
    {
        wh::Message m;
        m.role    = wh::Role::System;
        m.content = "You are cg-har, a strict C++20 coding assistant.";
        msgs.push_back(m);
    }
    {
        wh::Message m;
        m.role    = wh::Role::User;
        m.content = "Read include/harness/types.hpp";
        msgs.push_back(m);
    }
    {
        wh::Message m;
        m.role    = wh::Role::Assistant;
        m.content = "Reading types.hpp now.";
        wh::ToolCall tc;
        tc.id             = "call_1";
        tc.name           = "read_file";
        tc.arguments_json = R"({"path":"include/harness/types.hpp"})";
        m.tool_calls.push_back(tc);
        msgs.push_back(m);
    }
    {
        wh::Message m;
        m.role         = wh::Role::Tool;
        m.tool_call_id = "call_1";
        m.tool_name    = "read_file";
        m.content      = "// types.hpp contents...";
        msgs.push_back(m);
    }
    {
        wh::Message m;
        m.role    = wh::Role::User;
        m.content = "Now summarize the structs.";
        msgs.push_back(m);
    }

    // 5a. build_openai_responses_request with default derived auto-compact threshold (75% of 40000 = 30000)
    {
        wh::Json req = wh::build_openai_responses_request(msgs, cfg, true, 0);
        CHECK(req.get("model").as_str() == "gpt-5.2");
        CHECK(req.get("input").is_array());
        // 5 messages + 1 function_call item = 6 items
        CHECK(req.get("input").as_arr().size() == 6);
        CHECK(req.get("input").as_arr()[3].get("type").as_str() == "function_call");
        CHECK(req.get("input").as_arr()[3].get("call_id").as_str() == "call_1");
        CHECK(req.get("input").as_arr()[4].get("type").as_str() == "function_call_output");
        CHECK(req.get("input").as_arr()[4].get("call_id").as_str() == "call_1");

        const wh::Json& cm = req.get("context_management");
        CHECK(cm.is_array() && cm.as_arr().size() == 1);
        CHECK(cm.as_arr()[0].get("type").as_str() == "compaction");
        CHECK(cm.as_arr()[0].get("compact_threshold").as_int() == 30000);
    }

    // 5b. build_openai_responses_request with explicit threshold & disabled auto-compact
    {
        wh::Json req_custom = wh::build_openai_responses_request(msgs, cfg, true, 24000);
        CHECK(req_custom.get("context_management").as_arr()[0].get("compact_threshold").as_int() == 24000);

        wh::Json req_off = wh::build_openai_responses_request(msgs, cfg, false, 0);
        CHECK(!req_off.has("context_management"));
    }

    // 5c. build_openai_compact_request
    {
        wh::Json creq = wh::build_openai_compact_request(msgs, "gpt-5.2");
        CHECK(creq.get("model").as_str() == "gpt-5.2");
        CHECK(creq.get("input").is_array());
        CHECK(creq.get("input").as_arr().size() == 6);
    }

    // 5d. parse_openai_compact_response (standard output[] array + top-level fallback + invalid)
    {
        const std::string resp_std = R"({
            "id": "cmp_01",
            "object": "response.compaction",
            "output": [
                {
                    "type": "compaction",
                    "id": "cmp_item_99",
                    "encrypted_content": "enc_v1_opaque_blob_xyz"
                },
                {
                    "type": "message",
                    "role": "assistant",
                    "content": [
                        {"type": "output_text", "text": "Compacted 42 turns preserving types.hpp decisions."}
                    ]
                }
            ]
        })";
        std::string opaque, summary;
        CHECK(wh::parse_openai_compact_response(resp_std, opaque, summary) == true);
        CHECK(opaque == "enc_v1_opaque_blob_xyz");
        CHECK(summary == "Compacted 42 turns preserving types.hpp decisions.");

        const std::string resp_flat = R"({"encrypted_content":"enc_flat_123","summary":"Short summary"})";
        CHECK(wh::parse_openai_compact_response(resp_flat, opaque, summary) == true);
        CHECK(opaque == "enc_flat_123");
        CHECK(summary == "Short summary");

        CHECK(wh::parse_openai_compact_response("{invalid", opaque, summary) == false);
        CHECK(wh::parse_openai_compact_response("{}", opaque, summary) == false);
    }

    // 5e. build_anthropic_cached_chat_request — verify cache_control: {"type":"ephemeral"} breakpoints
    {
        wh::HarnessConfig acfg = cfg;
        acfg.model_name = "anthropic/claude-sonnet-4";

        std::vector<std::pair<std::string, std::string>> tool_schemas = {
            {"write_file", R"({"type":"object","properties":{"path":{"type":"string"}}})"},
            {"read_file",  R"({"type":"object","properties":{"path":{"type":"string"}}})"}
        };

        wh::Json req = wh::build_anthropic_cached_chat_request(msgs, tool_schemas, acfg);
        CHECK(req.get("model").as_str() == "anthropic/claude-sonnet-4");

        const auto& rmsgs = req.get("messages").as_arr();
        CHECK(rmsgs.size() == 5);

        // Breakpoint 1: System message has content array with cache_control: {"type":"ephemeral"}
        CHECK(rmsgs[0].get("role").as_str() == "system");
        CHECK(rmsgs[0].get("content").is_array());
        CHECK(rmsgs[0].get("content").as_arr()[0].get("cache_control").get("type").as_str() == "ephemeral");

        // Breakpoint 2: Last sorted tool definition has cache_control: {"type":"ephemeral"}
        const auto& rtools = req.get("tools").as_arr();
        CHECK(rtools.size() == 2);
        CHECK(rtools[0].get("function").get("name").as_str() == "read_file");
        CHECK(!rtools[0].has("cache_control"));
        CHECK(rtools[1].get("function").get("name").as_str() == "write_file");
        CHECK(rtools[1].get("cache_control").get("type").as_str() == "ephemeral");

        // Breakpoint 3: Stable prefix boundary (message index 3, right before final trailing user message 4)
        CHECK(rmsgs[3].get("content").is_array());
        CHECK(rmsgs[3].get("content").as_arr()[0].get("cache_control").get("type").as_str() == "ephemeral");
        // Final trailing user message (index 4) is NOT cached so new turns append cleanly
        CHECK(rmsgs[4].get("content").is_string());
    }
}

} // namespace

int main() {
    test_schema_and_redaction();
    test_mcp_server();
    test_acp_adapter();
    test_a2a_agent_card();
    test_openai_responses_and_anthropic_caching();

    std::printf("[v3.0 protocols] %d/%d checks passed (%d failed)\n",
                g_tests_passed, g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
