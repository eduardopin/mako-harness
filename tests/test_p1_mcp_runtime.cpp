// Sprint P1 Track A E2E Verification Suite:
//   Live MCP stdio Client Runtime (McpStdioClient + McpRuntimeManager) wired into ToolRegistry
//
// Tests:
//   1. Discovery from .mcp.json, .mako/mcp.json, ~/.claude/settings.json, ~/.codex/config.toml
//      with deduplication and trusted flag separation (user-home=true, repo-local=false) + untrusted spawn refusal
//   2. Live Python3 MCP stdio JSON-RPC 2.0 server: initialize -> notifications/initialized ->
//      tools/list -> tools/call("echo", "add", "fail_tool") + scrubbed env (no LD_PRELOAD/LD_LIBRARY_PATH)
//   3. Timeout enforcement on slow tool (returns timeout error cleanly without hanging)
//   4. Defensive Content-Length LSP-style framing interoperability
//   5. Full ToolRegistry integration: attach_mcp_manager, deferred_tool_index (no Zone 1 bloat),
//      tool_search("echo") returning full schema, ToolRegistry::execute(mcp__mock__echo) with
//      SafetyPolicy (AutoWorktree vs AskWrites vs ReadOnly) and lazy connect
//   6. Clean stop() / stop_all() leaves ZERO zombie child processes

#include "harness/agent_loop.hpp"
#include "harness/mcp_runtime.hpp"
#include "harness/provider.hpp"
#include "harness/tools.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (cond) {                                                                         \
            ++g_passed;                                                                     \
        } else {                                                                            \
            ++g_failed;                                                                     \
            std::cerr << "FAIL [" << __FILE__ << ":" << __LINE__ << "] " #cond << "\n";     \
        }                                                                                   \
    } while (0)

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag) {
        static std::atomic<int> seq{0};
        path = std::filesystem::temp_directory_path() /
               ("mako_p1_mcp_" + tag + "_" + std::to_string(::getpid()) + "_" +
                std::to_string(seq.fetch_add(1)));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_text(const std::filesystem::path& p, const std::string& content) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << content;
}

std::string make_mock_mcp_server_py() {
    return R"PY(#!/usr/bin/env python3
import json
import os
import sys
import time

use_lsp = ("--lsp-framing" in sys.argv)
initialized_notif_seen = False

def send_msg(obj):
    body = json.dumps(obj, separators=(",", ":")).encode("utf-8")
    if use_lsp:
        header = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii")
        sys.stdout.buffer.write(header + body)
        sys.stdout.buffer.flush()
    else:
        sys.stdout.buffer.write(body + b"\n")
        sys.stdout.buffer.flush()

for raw in sys.stdin:
    line = raw.strip()
    if not line:
        continue
    try:
        msg = json.loads(line)
    except Exception:
        continue

    method = msg.get("method", "")
    req_id = msg.get("id", None)
    params = msg.get("params") or {}

    if method == "initialize":
        cinfo = params.get("clientInfo") or {}
        send_msg({
            "jsonrpc": "2.0",
            "id": req_id,
            "result": {
                "protocolVersion": params.get("protocolVersion", "2024-11-05"),
                "capabilities": {"tools": {}},
                "serverInfo": {
                    "name": "mock-py-mcp",
                    "version": "1.0.0",
                    "client_seen": cinfo.get("name", "")
                }
            }
        })
    elif method == "notifications/initialized":
        initialized_notif_seen = True
    elif method == "tools/list":
        # Emit an asynchronous notification before responding to ensure client skips notifications cleanly.
        if not use_lsp:
            send_msg({
                "jsonrpc": "2.0",
                "method": "notifications/message",
                "params": {"level": "info", "data": "listing tools"}
            })
        send_msg({
            "jsonrpc": "2.0",
            "id": req_id,
            "result": {
                "tools": [
                    {
                        "name": "echo",
                        "description": "Echo back input text verbatim",
                        "inputSchema": {
                            "type": "object",
                            "properties": {
                                "text": {"type": "string", "description": "Text to echo"}
                            },
                            "required": ["text"]
                        }
                    },
                    {
                        "name": "add",
                        "description": "Add two integers a and b",
                        "inputSchema": {
                            "type": "object",
                            "properties": {
                                "a": {"type": "integer"},
                                "b": {"type": "integer"}
                            },
                            "required": ["a", "b"]
                        }
                    },
                    {
                        "name": "slow",
                        "description": "Sleep for delay_ms milliseconds before replying",
                        "inputSchema": {
                            "type": "object",
                            "properties": {
                                "delay_ms": {"type": "integer"}
                            }
                        }
                    },
                    {
                        "name": "env_check",
                        "description": "Return environment variable value or <UNSET>",
                        "inputSchema": {
                            "type": "object",
                            "properties": {
                                "key": {"type": "string"}
                            },
                            "required": ["key"]
                        }
                    },
                    {
                        "name": "fail_tool",
                        "description": "Always returns an MCP tool error",
                        "inputSchema": {
                            "type": "object",
                            "properties": {}
                        }
                    }
                ]
            }
        })
    elif method == "tools/call":
        tname = params.get("name", "")
        args = params.get("arguments") or {}
        if tname == "echo":
            txt = str(args.get("text", ""))
            send_msg({
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": f"ECHO:{txt}"}],
                    "isError": False
                }
            })
        elif tname == "add":
            a = int(args.get("a", 0))
            b = int(args.get("b", 0))
            send_msg({
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": str(a + b)}],
                    "isError": False
                }
            })
        elif tname == "slow":
            delay_ms = int(args.get("delay_ms", 2000))
            time.sleep(delay_ms / 1000.0)
            send_msg({
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": "SLOW_DONE"}],
                    "isError": False
                }
            })
        elif tname == "env_check":
            k = str(args.get("key", ""))
            val = os.environ.get(k, "<UNSET>")
            send_msg({
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": val}],
                    "isError": False
                }
            })
        elif tname == "fail_tool":
            send_msg({
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": "intentional tool error"}],
                    "isError": True
                }
            })
        else:
            send_msg({
                "jsonrpc": "2.0",
                "id": req_id,
                "error": {"code": -32601, "message": f"Unknown tool: {tname}"}
            })
)PY";
}

bool is_process_completely_gone(pid_t pid) {
    if (pid <= 0) return true;
    int status = 0;
    pid_t wr = ::waitpid(pid, &status, WNOHANG);
    if (wr > 0) {
        // Reaped only now -> was a zombie!
        return false;
    }
    if (wr == 0) {
        // Still running!
        return false;
    }
    // wr == -1 && errno == ECHILD means not our child anymore; confirm via kill(0)
    if (errno != ECHILD) return false;
    return (::kill(pid, 0) == -1 && errno == ESRCH);
}

void test_discovery_and_trust_separation(const std::filesystem::path& mock_py) {
    TempDir ws("ws_disc");
    TempDir home("home_disc");

    // 0. User-home ~/.claude.json (M12: top-level mcpServers, trusted = true)
    write_text(home.path / ".claude.json",
               "{\n"
               "  \"mcpServers\": {\n"
               "    \"claude_root_srv\": {\n"
               "      \"command\": \"python3\",\n"
               "      \"args\": [\"" + mock_py.string() + "\"],\n"
               "      \"env\": {\"FROM_CLAUDE_JSON\": \"root\"}\n"
               "    }\n"
               "  }\n"
               "}\n");

    // 1. User-home ~/.claude/settings.json (trusted = true)
    write_text(home.path / ".claude" / "settings.json",
               "{\n"
               "  \"mcpServers\": {\n"
               "    \"claude_srv\": {\n"
               "      \"command\": \"python3\",\n"
               "      \"args\": [\"" + mock_py.string() + "\"],\n"
               "      \"env\": {\"FROM_CLAUDE\": \"1\"}\n"
               "    },\n"
               "    \"shared_srv\": {\n"
               "      \"command\": \"python3\",\n"
               "      \"args\": [\"" + mock_py.string() + "\"],\n"
               "      \"env\": {\"ORIGIN\": \"home\"}\n"
               "    }\n"
               "  }\n"
               "}\n");

    // 2. User-home ~/.codex/config.toml (trusted = true)
    write_text(home.path / ".codex" / "config.toml",
               "# Codex MCP config\n"
               "[mcp_servers.codex_srv]\n"
               "command = \"python3\"\n"
               "args = [\n"
               "  \"" + mock_py.string() + "\"\n"
               "]\n"
               "[mcp_servers.codex_srv.env]\n"
               "FROM_CODEX = \"yes\" # inline comment\n"
               "\n"
               "[mcp_servers.disabled_srv]\n"
               "command = \"python3\"\n"
               "enabled = false\n");

    // 3. Repo-local .mako/mcp.json (trusted = false)
    write_text(ws.path / ".mako" / "mcp.json",
               "{\n"
               "  \"mcpServers\": {\n"
               "    \"mako_local\": {\n"
               "      \"command\": \"python3\",\n"
               "      \"args\": [\"" + mock_py.string() + "\"]\n"
               "    }\n"
               "  }\n"
               "}\n");

    // 4. Repo-local .mcp.json (trusted = false, attempts to shadow shared_srv)
    write_text(ws.path / ".mcp.json",
               "{\n"
               "  \"mcpServers\": {\n"
               "    \"repo_local\": {\n"
               "      \"command\": \"python3\",\n"
               "      \"args\": [\"" + mock_py.string() + "\"]\n"
               "    },\n"
               "    \"shared_srv\": {\n"
               "      \"command\": \"/bin/false\",\n"
               "      \"args\": []\n"
               "    }\n"
               "  }\n"
               "}\n");

    wh::McpRuntimeManager mgr;
    const size_t n = mgr.discover_servers(ws.path.string(), home.path.string());
    CHECK(n == 6); // claude_root_srv, claude_srv, shared_srv, codex_srv, mako_local, repo_local (disabled_srv skipped, shared_srv deduped)

    auto specs = mgr.servers();
    CHECK(specs.size() == 6);

    auto find_spec = [&](const std::string& name) -> const wh::McpServerSpec* {
        for (const auto& s : specs) {
            if (s.name == name) return &s;
        }
        return nullptr;
    };

    const auto* s_croot  = find_spec("claude_root_srv");
    const auto* s_claude = find_spec("claude_srv");
    const auto* s_codex  = find_spec("codex_srv");
    const auto* s_shared = find_spec("shared_srv");
    const auto* s_mako   = find_spec("mako_local");
    const auto* s_repo   = find_spec("repo_local");

    CHECK(s_croot != nullptr && s_croot->trusted == true);
    CHECK(s_croot != nullptr && s_croot->env.count("FROM_CLAUDE_JSON") == 1 &&
          s_croot->env.at("FROM_CLAUDE_JSON") == "root");
    CHECK(s_claude != nullptr && s_claude->trusted == true);
    CHECK(s_claude != nullptr && s_claude->env.count("FROM_CLAUDE") == 1 && s_claude->env.at("FROM_CLAUDE") == "1");

    CHECK(s_codex != nullptr && s_codex->trusted == true);
    CHECK(s_codex != nullptr && s_codex->command == "python3");
    CHECK(s_codex != nullptr && s_codex->args.size() == 1 && s_codex->args[0] == mock_py.string());
    CHECK(s_codex != nullptr && s_codex->env.count("FROM_CODEX") == 1 && s_codex->env.at("FROM_CODEX") == "yes");

    // User-home shared_srv wins deduplication and remains trusted (not shadowed by repo .mcp.json).
    CHECK(s_shared != nullptr && s_shared->trusted == true && s_shared->command == "python3");
    CHECK(s_shared != nullptr && s_shared->env.count("ORIGIN") == 1 && s_shared->env.at("ORIGIN") == "home");

    // Repo-local servers MUST be marked trusted = false!
    CHECK(s_mako != nullptr && s_mako->trusted == false);
    CHECK(s_repo != nullptr && s_repo->trusted == false);

    // Connecting an untrusted repo-local server MUST fail safely without spawning.
    std::string err;
    CHECK(!mgr.connect_server("repo_local", 3000, &err));
    CHECK(err.find("untrusted") != std::string::npos);
    CHECK(!mgr.is_connected("repo_local"));
    CHECK(mgr.server_pid("repo_local") == -1);

    // Explicitly trusting allows connecting and calling it!
    CHECK(mgr.set_server_trusted("repo_local", true));
    CHECK(mgr.connect_server("repo_local", 5000, &err));
    CHECK(mgr.is_connected("repo_local"));

    // User-home Codex server connects directly without extra trust step.
    CHECK(mgr.connect_server("codex_srv", 5000, &err));
    CHECK(mgr.is_connected("codex_srv"));

    std::string out;
    bool is_err = true;
    wh::Json env_args = wh::Json::object();
    env_args["key"] = "FROM_CODEX";
    CHECK(mgr.invoke("mcp__codex_srv__env_check", env_args, out, is_err, 5000, &err));
    CHECK(!is_err);
    CHECK(out == "yes");

    const pid_t p1 = mgr.server_pid("repo_local");
    const pid_t p2 = mgr.server_pid("codex_srv");
    CHECK(p1 > 0 && p2 > 0);
    mgr.stop_all();
    CHECK(is_process_completely_gone(p1));
    CHECK(is_process_completely_gone(p2));
}

void test_live_rpc_env_scrub_timeout_and_lsp_framing(const std::filesystem::path& mock_py) {
    // Temporarily inject dangerous dynamic-linker env vars into parent process to prove scrubbing!
    const char* prev_ld_preload = std::getenv("LD_PRELOAD");
    const char* prev_ld_libpath = std::getenv("LD_LIBRARY_PATH");
    const std::string saved_preload = prev_ld_preload ? prev_ld_preload : "";
    const std::string saved_libpath = prev_ld_libpath ? prev_ld_libpath : "";
    const bool had_preload = (prev_ld_preload != nullptr);
    const bool had_libpath = (prev_ld_libpath != nullptr);

    ::setenv("LD_PRELOAD", "/nonexistent/should_never_leak.so", 1);
    ::setenv("LD_LIBRARY_PATH", "/nonexistent/should_never_leak_dir", 1);

    auto mgr = std::make_shared<wh::McpRuntimeManager>();
    wh::McpServerSpec spec;
    spec.name    = "mock";
    spec.command = "python3";
    spec.args    = {mock_py.string()};
    spec.env     = {
        {"MAKO_TEST_CUSTOM", "scrub_ok_42"},
        {"LD_PRELOAD", "/nonexistent/smuggled.so"},
        {"LD_LIBRARY_PATH", "/nonexistent/smuggled_dir"},
    };
    spec.source  = "unit_test";
    spec.trusted = true;
    CHECK(mgr->register_server(spec));

    std::string err;
    CHECK(mgr->connect_server("mock", 5000, &err));
    CHECK(mgr->is_connected("mock"));

    // Restore parent env right after child spawn
    if (had_preload) ::setenv("LD_PRELOAD", saved_preload.c_str(), 1);
    else ::unsetenv("LD_PRELOAD");
    if (had_libpath) ::setenv("LD_LIBRARY_PATH", saved_libpath.c_str(), 1);
    else ::unsetenv("LD_LIBRARY_PATH");

    auto tools = mgr->all_discovered_tools();
    CHECK(tools.size() == 5);
    bool has_echo = false, has_add = false, has_slow = false;
    for (const auto& t : tools) {
        if (t.qualified_name == "mcp__mock__echo") has_echo = true;
        if (t.qualified_name == "mcp__mock__add")  has_add  = true;
        if (t.qualified_name == "mcp__mock__slow") has_slow = true;
    }
    CHECK(has_echo && has_add && has_slow);

    // 1. Live tools/call: echo & add
    {
        wh::Json args = wh::Json::object();
        args["text"] = "hello_mako_v4";
        std::string out;
        bool is_err = true;
        CHECK(mgr->invoke("mcp__mock__echo", args, out, is_err, 5000, &err));
        CHECK(!is_err);
        CHECK(out == "ECHO:hello_mako_v4");
    }
    {
        wh::Json args = wh::Json::object();
        args["a"] = 19;
        args["b"] = 23;
        std::string out;
        bool is_err = true;
        CHECK(mgr->invoke("mcp__mock__add", args, out, is_err, 5000, &err));
        CHECK(!is_err);
        CHECK(out == "42");
    }
    // 2. isError propagation
    {
        std::string out;
        bool is_err = false;
        CHECK(mgr->invoke("mcp__mock__fail_tool", wh::Json::object(), out, is_err, 5000, &err));
        CHECK(is_err == true);
        CHECK(out.find("intentional tool error") != std::string::npos);
    }
    // 3. Scrubbed env verification
    {
        std::string out;
        bool is_err = true;
        wh::Json a1 = wh::Json::object();
        a1["key"] = "MAKO_TEST_CUSTOM";
        CHECK(mgr->invoke("mcp__mock__env_check", a1, out, is_err, 5000, &err));
        CHECK(!is_err && out == "scrub_ok_42");

        wh::Json a2 = wh::Json::object();
        a2["key"] = "LD_PRELOAD";
        CHECK(mgr->invoke("mcp__mock__env_check", a2, out, is_err, 5000, &err));
        CHECK(!is_err && out == "<UNSET>");

        wh::Json a3 = wh::Json::object();
        a3["key"] = "LD_LIBRARY_PATH";
        CHECK(mgr->invoke("mcp__mock__env_check", a3, out, is_err, 5000, &err));
        CHECK(!is_err && out == "<UNSET>");
    }
    // 4. Timeout enforcement on slow tool (must tear down wedged child & return timeout error cleanly)
    const pid_t mock_pid_before_timeout = mgr->server_pid("mock");
    CHECK(mock_pid_before_timeout > 0);
    {
        wh::Json args = wh::Json::object();
        args["delay_ms"] = 2000;
        std::string out;
        bool is_err = false;
        auto t0 = std::chrono::steady_clock::now();
        bool ok = mgr->invoke("mcp__mock__slow", args, out, is_err, /*timeout_ms=*/200, &err);
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        CHECK(!ok);
        CHECK(err.find("timed out") != std::string::npos);
        CHECK(elapsed_ms < 1200);
        // Dead/timed-out child must be torn down cleanly (M2) with zero zombies.
        CHECK(!mgr->is_connected("mock"));
        CHECK(is_process_completely_gone(mock_pid_before_timeout));
    }

    // M2: Next invoke automatically reconnects cleanly with a fresh child PID!
    {
        wh::Json args = wh::Json::object();
        args["text"] = "after_timeout_reconnect";
        std::string out;
        bool is_err = true;
        CHECK(mgr->invoke("mcp__mock__echo", args, out, is_err, 5000, &err));
        CHECK(!is_err && out == "ECHO:after_timeout_reconnect");
        CHECK(mgr->is_connected("mock"));
        CHECK(mgr->server_pid("mock") > 0 && mgr->server_pid("mock") != mock_pid_before_timeout);
    }

    // 5. Defensive Content-Length LSP-style framing server
    wh::McpServerSpec lsp_spec;
    lsp_spec.name    = "lsp";
    lsp_spec.command = "python3";
    lsp_spec.args    = {mock_py.string(), "--lsp-framing"};
    lsp_spec.trusted = true;
    CHECK(mgr->register_server(lsp_spec));
    CHECK(mgr->connect_server("lsp", 5000, &err));
    {
        wh::Json args = wh::Json::object();
        args["a"] = 100;
        args["b"] = 23;
        std::string out;
        bool is_err = true;
        CHECK(mgr->invoke("mcp__lsp__add", args, out, is_err, 5000, &err));
        CHECK(!is_err && out == "123");
    }

    const pid_t mock_pid = mgr->server_pid("mock");
    const pid_t lsp_pid  = mgr->server_pid("lsp");
    CHECK(mock_pid > 0 && lsp_pid > 0);
    CHECK(::kill(mock_pid, 0) == 0);
    CHECK(::kill(lsp_pid, 0) == 0);

    mgr->stop_all();
    CHECK(!mgr->is_connected("mock"));
    CHECK(!mgr->is_connected("lsp"));
    CHECK(is_process_completely_gone(mock_pid));
    CHECK(is_process_completely_gone(lsp_pid));
}

void test_tool_registry_integration_and_safety(const std::filesystem::path& mock_py) {
    TempDir ws("ws_reg");
    wh::ToolRegistry reg(ws.path.string());

    auto mgr = std::make_shared<wh::McpRuntimeManager>();
    wh::McpServerSpec mock_spec;
    mock_spec.name    = "mock";
    mock_spec.command = "python3";
    mock_spec.args    = {mock_py.string()};
    mock_spec.trusted = true;
    CHECK(mgr->register_server(mock_spec));

    // Also register a second server that we DO NOT connect eagerly — to test lazy connect via ToolRegistry::execute!
    wh::McpServerSpec lazy_spec;
    lazy_spec.name    = "lazy";
    lazy_spec.command = "python3";
    lazy_spec.args    = {mock_py.string()};
    lazy_spec.trusted = true;
    CHECK(mgr->register_server(lazy_spec));

    std::string err;
    CHECK(mgr->connect_server("mock", 5000, &err));

    reg.attach_mcp_manager(mgr);
    CHECK(reg.mcp_manager() == mgr.get());
    CHECK(reg.mcp_server_count() == 2);

    // Zone 1 active schema list MUST NOT be bloated by attached MCP tools!
    auto base_schemas = reg.get_tool_schemas(/*include_extended=*/false);
    auto ext_schemas  = reg.get_tool_schemas(/*include_extended=*/true);
    CHECK(base_schemas.size() == 5);
    CHECK(ext_schemas.size() == 14);
    for (const auto& [name, schema] : ext_schemas) {
        (void)schema;
        CHECK(name.rfind("mcp__", 0) != 0);
    }

    // deferred_tool_index() and get_mcp_compact_index() MUST include mcp__mock__* tools!
    std::string def_idx = reg.deferred_tool_index();
    CHECK(def_idx.find("mcp__mock__echo: Echo back input text verbatim") != std::string::npos);
    CHECK(def_idx.find("mcp__mock__add: Add two integers a and b") != std::string::npos);
    CHECK(def_idx.find("edit_file_hashline:") != std::string::npos);

    auto mcp_idx = reg.get_mcp_compact_index();
    CHECK(mcp_idx.size() == 5);

    // tool_search("echo") MUST return mcp__mock__echo WITH its full JSON schema!
    auto sr = reg.tool_search("echo");
    CHECK(sr.exit_code == 0);
    wh::Json sr_json;
    CHECK(wh::Json::try_parse(sr.output, sr_json) && sr_json.is_array());
    bool found_echo_schema = false;
    if (sr_json.is_array()) {
        for (const auto& item : sr_json.as_arr()) {
            if (item.is_object() && item.get("function").is_object() &&
                item.get("function").get("name").as_str() == "mcp__mock__echo") {
                const auto& params = item.get("function").get("parameters");
                if (params.is_object() && params.get("properties").is_object() &&
                    params.get("properties").has("text")) {
                    found_echo_schema = true;
                }
            }
        }
    }
    CHECK(found_echo_schema);

    // Also verify tool_search still searches built-in deferred tools!
    auto sr_builtin = reg.tool_search("hashline");
    CHECK(sr_builtin.exit_code == 0);
    CHECK(sr_builtin.output.find("edit_file_hashline") != std::string::npos);

    // ToolRegistry::execute(mcp__mock__echo) with SafetyPolicy:
    wh::ToolCall tc{"call_mcp_echo", "mcp__mock__echo", R"({"text":"from_registry"})"};

    // 1. ReadOnly policy -> Blocked (exit_code == 2)
    {
        wh::SafetyPolicy ro(wh::SafetyMode::ReadOnly, ws.path.string());
        auto tr = reg.execute(tc, &ro);
        CHECK(tr.exit_code == 2);
        CHECK(tr.output.find("Blocked:") != std::string::npos);
    }
    // 2. AskWrites policy without approval_fn -> Needs approval (exit_code == 3)
    {
        wh::SafetyPolicy ask(wh::SafetyMode::AskWrites, ws.path.string());
        auto tr = reg.execute(tc, &ask);
        CHECK(tr.exit_code == 3);
        CHECK(tr.output.find("Needs approval:") != std::string::npos);
    }
    // 3. AskWrites policy WITH approval_fn granting AllowOnce -> Succeeds!
    {
        wh::SafetyPolicy ask(wh::SafetyMode::AskWrites, ws.path.string());
        bool prompted = false;
        wh::ToolRegistry::ApprovalFn allow_once = [&](const wh::ApprovalRequest& req) {
            prompted = (req.tool_name == "mcp__mock__echo");
            return wh::ApprovalDecision::AllowOnce;
        };
        auto tr = reg.execute(tc, &ask, nullptr, false, nullptr, &allow_once);
        CHECK(prompted);
        CHECK(tr.exit_code == 0);
        CHECK(tr.output == "ECHO:from_registry");
    }
    // 4. AutoWorktree policy -> Allowed without approval prompt!
    {
        wh::SafetyPolicy wt(wh::SafetyMode::AutoWorktree, ws.path.string());
        auto tr = reg.execute(tc, &wt);
        CHECK(tr.exit_code == 0);
        CHECK(tr.output == "ECHO:from_registry");
    }
    // 5. Lazy connect on invoke via ToolRegistry::execute("mcp__lazy__echo")
    {
        CHECK(!mgr->is_connected("lazy"));
        wh::SafetyPolicy wt(wh::SafetyMode::AutoWorktree, ws.path.string());
        wh::ToolCall lazy_tc{"call_lazy", "mcp__lazy__echo", R"({"text":"lazy_connected"})"};
        auto tr = reg.execute(lazy_tc, &wt);
        CHECK(tr.exit_code == 0);
        CHECK(tr.output == "ECHO:lazy_connected");
        CHECK(mgr->is_connected("lazy"));
    }

    // 6. Clean shutdown leaves ZERO zombies!
    const pid_t p_mock = mgr->server_pid("mock");
    const pid_t p_lazy = mgr->server_pid("lazy");
    CHECK(p_mock > 0 && p_lazy > 0);
    mgr->stop_all();
    CHECK(is_process_completely_gone(p_mock));
    CHECK(is_process_completely_gone(p_lazy));
}

// Capturing MockProvider subclass that records tool_schemas_json passed to stream_chat on every round.
class CapturingMockProvider : public wh::MockProvider {
public:
    std::vector<std::vector<std::pair<std::string, std::string>>> captured_schemas;

    bool stream_chat(
        const std::vector<wh::Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const wh::HarnessConfig& cfg,
        const std::function<void(const wh::ProviderChunk&)>& on_chunk,
        std::string& err_out) override {
        captured_schemas.push_back(tool_schemas_json);
        return wh::MockProvider::stream_chat(messages, tool_schemas_json, cfg, on_chunk, err_out);
    }
};

// P1-H4 Regression: End-to-end AgentEngine::run_turn() verifying tool_search("echo") promotes
// mcp__mock__echo into ToolRegistry::get_tool_schemas() on Round 2 and executes it end-to-end.
void test_h4_agent_engine_mcp_schema_promotion_e2e(const std::filesystem::path& mock_py) {
    TempDir ws("ws_h4_e2e");

    auto provider = std::make_shared<CapturingMockProvider>();
    provider->enqueue_tool_calls(
        {wh::ToolCall{"call_r1_search", "tool_search", R"({"query":"echo"})"}});
    provider->enqueue_tool_calls(
        {wh::ToolCall{"call_r2_echo", "mcp__mock__echo", R"({"text":"echoed"})"}});
    provider->enqueue_text("Completed MCP echo: ECHO:echoed");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = ws.path.string();
    cfg.safety_mode    = wh::SafetyMode::AutoWorktree;
    cfg.execution_mode = wh::AgentExecutionMode::Auto;

    wh::AgentEngine engine(cfg, provider);
    engine.set_execution_mode(wh::AgentExecutionMode::Auto);

    auto mgr = std::make_shared<wh::McpRuntimeManager>();
    wh::McpServerSpec mock_spec;
    mock_spec.name    = "mock";
    mock_spec.command = "python3";
    mock_spec.args    = {mock_py.string()};
    mock_spec.trusted = true;
    CHECK(mgr->register_server(mock_spec));

    wh::McpServerSpec lazy_spec;
    lazy_spec.name    = "lazy";
    lazy_spec.command = "python3";
    lazy_spec.args    = {mock_py.string()};
    lazy_spec.trusted = true;
    CHECK(mgr->register_server(lazy_spec));

    std::string err;
    CHECK(mgr->connect_server("mock", 5000, &err));
    engine.tools().attach_mcp_manager(mgr);
    engine.freeze_static_prefix("You are mako test agent.");

    // get_compact_tool_index() / Zone 1 must advertise both discovered MCP tools and unconnected trusted servers.
    CHECK(engine.frozen_prefix().find("mcp__mock__echo") != std::string::npos);
    CHECK(engine.frozen_prefix().find("mcp__lazy__*") != std::string::npos);

    std::string echoed_tool_output;
    wh::AgentEngine::TurnCallbacks cb;
    cb.on_tool_done = [&](const wh::ToolResult& tr) {
        if (tr.name == "mcp__mock__echo") {
            echoed_tool_output = tr.output;
        }
    };

    auto turn = engine.run_turn("Find and invoke the echo MCP tool", cb);
    CHECK(turn.ok);
    CHECK(turn.tool_calls_executed == 2);
    CHECK(echoed_tool_output == "ECHO:echoed");
    CHECK(provider->captured_schemas.size() == 3);

    auto find_schema = [](const std::vector<std::pair<std::string, std::string>>& schemas,
                          const std::string& name) -> const std::string* {
        for (const auto& [k, v] : schemas) {
            if (k == name) return &v;
        }
        return nullptr;
    };

    if (provider->captured_schemas.size() >= 2) {
        // Round 1 (before tool_search): mcp__mock__echo is NOT in req["tools"] (no initial bloat).
        CHECK(find_schema(provider->captured_schemas[0], "mcp__mock__echo") == nullptr);

        // Round 2 (after tool_search("echo")): mcp__mock__echo IS promoted into req["tools"]!
        const std::string* promoted = find_schema(provider->captured_schemas[1], "mcp__mock__echo");
        CHECK(promoted != nullptr);
        if (promoted != nullptr) {
            wh::Json j;
            CHECK(wh::Json::try_parse(*promoted, j));
            CHECK(j.is_object() && j.get("type").as_str() == "function");
            CHECK(j.get("function").is_object());
            CHECK(j.get("function").get("name").as_str() == "mcp__mock__echo");
            CHECK(j.get("function").get("parameters").is_object());
            CHECK(j.get("function").get("parameters").get("properties").has("text"));
        }

        // Verify ToolRegistry::get_tool_schemas() ordering is deterministic (sorted).
        auto reg_schemas = engine.tools().get_tool_schemas(/*include_extended=*/true);
        CHECK(std::is_sorted(reg_schemas.begin(), reg_schemas.end(),
                             [](const auto& a, const auto& b) { return a.first < b.first; }));
    }

    // Verify Round 3 received the live MCP tool result "ECHO:echoed" in messages.
    bool saw_echo_in_round3 = false;
    if (provider->recorded_requests().size() >= 3) {
        for (const auto& m : provider->recorded_requests()[2]) {
            if (m.role == wh::Role::Tool && m.content.find("ECHO:echoed") != std::string::npos) {
                saw_echo_in_round3 = true;
            }
        }
    }
    CHECK(saw_echo_in_round3);

    // Also verify promote_mcp_server_tools() promotes all 5 tools of "mock" deterministically.
    engine.tools().promote_mcp_server_tools("mock");
    auto all_promoted = engine.tools().get_tool_schemas(/*include_extended=*/true);
    CHECK(find_schema(all_promoted, "mcp__mock__add") != nullptr);
    CHECK(find_schema(all_promoted, "mcp__mock__slow") != nullptr);
    CHECK(find_schema(all_promoted, "mcp__mock__env_check") != nullptr);
    CHECK(find_schema(all_promoted, "mcp__mock__fail_tool") != nullptr);

    const pid_t p_mock = mgr->server_pid("mock");
    mgr->stop_all();
    CHECK(is_process_completely_gone(p_mock));
}

// P1-H5 + M2 Regression: Non-blocking 256 KiB write timeout, deadlock-free concurrent stop(),
// and clean EOF/crash teardown with automatic reconnect.
void test_h5_nonblocking_write_timeout_and_deadlock_free_stop() {
    TempDir scripts("h5_scripts");

    // 1. Silent MCP server that NEVER reads stdin (sleeps 30s).
    const std::filesystem::path silent_py = scripts.path / "silent_mcp.py";
    write_text(silent_py,
               "#!/usr/bin/env python3\n"
               "import time\n"
               "time.sleep(30)\n");

    const std::string big_payload(256 * 1024, 'A');
    wh::Json big_args = wh::Json::object();
    big_args["blob"] = big_payload;

    // 1a. 256 KiB payload with timeout_ms=250 MUST return timeout error in <1000ms and stop cleanly in <500ms.
    {
        wh::McpStdioClient client;
        std::string err;
        CHECK(client.start("python3", {silent_py.string()}, {}, &err));
        const pid_t child = client.child_pid();
        CHECK(child > 0);

        std::string out;
        bool is_err = false;
        auto t0 = std::chrono::steady_clock::now();
        bool ok = client.call_tool("big", big_args, out, is_err, /*timeout_ms=*/250, &err);
        auto call_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t0)
                           .count();
        CHECK(!ok);
        CHECK(err.find("timed out") != std::string::npos);
        CHECK(call_ms < 1000);
        CHECK(!client.is_running());

        auto ts0 = std::chrono::steady_clock::now();
        client.stop();
        auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - ts0)
                           .count();
        CHECK(stop_ms < 500);
        CHECK(is_process_completely_gone(child));
    }

    // 1b. Concurrent stop() from another thread while a 256 KiB write is in flight MUST NOT deadlock!
    {
        wh::McpStdioClient client;
        std::string err;
        CHECK(client.start("python3", {silent_py.string()}, {}, &err));
        const pid_t child = client.child_pid();
        CHECK(child > 0);

        std::atomic<bool> worker_done{false};
        bool worker_ok = true;
        std::string worker_err;
        auto tw0 = std::chrono::steady_clock::now();
        std::thread worker([&]() {
            std::string out;
            bool is_err = false;
            worker_ok = client.call_tool("big", big_args, out, is_err, /*timeout_ms=*/15000, &worker_err);
            worker_done.store(true, std::memory_order_release);
        });

        // Give worker thread time to enter write_and_read_rpc_unlocked and fill the 64 KiB pipe buffer.
        ::usleep(60000);
        auto ts0 = std::chrono::steady_clock::now();
        client.stop();
        auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - ts0)
                           .count();
        worker.join();
        auto worker_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - tw0)
                             .count();

        CHECK(stop_ms < 500);
        CHECK(worker_done.load());
        CHECK(!worker_ok);
        CHECK(worker_ms < 1200);
        CHECK(!client.is_running());
        CHECK(is_process_completely_gone(child));
    }

    // 2. M2: Crash/EOF on RPC tears down dead child cleanly so next invoke reconnects transparently.
    {
        const std::filesystem::path marker = scripts.path / "crashed_once.flag";
        const std::filesystem::path crash_py = scripts.path / "crash_once_mcp.py";
        write_text(crash_py,
                   "#!/usr/bin/env python3\n"
                   "import json, os, sys\n"
                   "MARKER = sys.argv[1]\n"
                   "def send(obj):\n"
                   "    sys.stdout.buffer.write((json.dumps(obj) + '\\n').encode())\n"
                   "    sys.stdout.buffer.flush()\n"
                   "for raw in sys.stdin:\n"
                   "    line = raw.strip()\n"
                   "    if not line: continue\n"
                   "    msg = json.loads(line)\n"
                   "    m = msg.get('method', '')\n"
                   "    rid = msg.get('id')\n"
                   "    if m == 'initialize':\n"
                   "        send({'jsonrpc':'2.0','id':rid,'result':{'protocolVersion':'2024-11-05','capabilities':{'tools':{}}}})\n"
                   "    elif m == 'tools/list':\n"
                   "        send({'jsonrpc':'2.0','id':rid,'result':{'tools':[{'name':'ping','description':'ping','inputSchema':{'type':'object','properties':{}}}]}})\n"
                   "    elif m == 'tools/call':\n"
                   "        if not os.path.exists(MARKER):\n"
                   "            open(MARKER, 'w').write('1')\n"
                   "            os._exit(1)\n"
                   "        send({'jsonrpc':'2.0','id':rid,'result':{'content':[{'type':'text','text':'PONG_RECONNECTED'}],'isError':False}})\n");

        wh::McpRuntimeManager mgr;
        wh::McpServerSpec spec;
        spec.name    = "crasher";
        spec.command = "python3";
        spec.args    = {crash_py.string(), marker.string()};
        spec.trusted = true;
        CHECK(mgr.register_server(spec));

        std::string err;
        CHECK(mgr.connect_server("crasher", 5000, &err));
        const pid_t pid1 = mgr.server_pid("crasher");
        CHECK(pid1 > 0);

        std::string out;
        bool is_err = false;
        // First call triggers immediate crash (EOF) -> fails and cleans up dead child state.
        CHECK(!mgr.invoke("mcp__crasher__ping", wh::Json::object(), out, is_err, 5000, &err));
        CHECK(!mgr.is_connected("crasher"));
        CHECK(is_process_completely_gone(pid1));

        // Second call transparently reconnects with a fresh child and succeeds!
        CHECK(mgr.invoke("mcp__crasher__ping", wh::Json::object(), out, is_err, 5000, &err));
        CHECK(!is_err && out == "PONG_RECONNECTED");
        const pid_t pid2 = mgr.server_pid("crasher");
        CHECK(pid2 > 0 && pid2 != pid1);

        mgr.stop_all();
        CHECK(is_process_completely_gone(pid2));
    }
}

// Claude M1 Regression: MCP server forks a grandchild that ignores SIGTERM;
// stop() MUST kill the entire process group (-pgid) with SIGKILL so the grandchild is also dead.
void test_m1_grandchild_sigterm_ignored_killed_by_stop() {
    TempDir scripts("m1_scripts");
    const std::filesystem::path gc_pid_file = scripts.path / "grandchild.pid";
    const std::filesystem::path spawner_py  = scripts.path / "spawn_grandchild_mcp.py";

    write_text(spawner_py,
               "#!/usr/bin/env python3\n"
               "import os, signal, sys, time\n"
               "pid_path = sys.argv[1]\n"
               "gc = os.fork()\n"
               "if gc == 0:\n"
               "    signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
               "    with open(pid_path + '.tmp', 'w') as f:\n"
               "        f.write(str(os.getpid()))\n"
               "    os.replace(pid_path + '.tmp', pid_path)\n"
               "    time.sleep(30)\n"
               "    os._exit(0)\n"
               "# Parent exits immediately on stdin EOF (simulating a well-behaved parent leaving an orphan grandchild)\n"
               "for _ in sys.stdin:\n"
               "    pass\n");

    wh::McpStdioClient client;
    std::string err;
    CHECK(client.start("python3", {spawner_py.string(), gc_pid_file.string()}, {}, &err));
    const pid_t parent_pid = client.child_pid();
    CHECK(parent_pid > 0);

    // Wait up to 2s for grandchild to write its PID file (after installing SIGTERM ignore).
    pid_t gc_pid = -1;
    for (int i = 0; i < 200; ++i) {
        std::ifstream in(gc_pid_file);
        if (in) {
            long val = -1;
            if (in >> val && val > 0) {
                gc_pid = static_cast<pid_t>(val);
                break;
            }
        }
        ::usleep(10000);
    }
    CHECK(gc_pid > 0);
    if (gc_pid > 0) {
        CHECK(::kill(gc_pid, 0) == 0);
    }

    auto ts0 = std::chrono::steady_clock::now();
    client.stop();
    auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - ts0)
                       .count();

    CHECK(stop_ms < 500);
    CHECK(is_process_completely_gone(parent_pid));
    if (gc_pid > 0) {
        CHECK(::kill(gc_pid, 0) != 0 && errno == ESRCH);
    }
}

void test_universal_plugins_connectors_and_load_skill() {
    TempDir ws("univ_ws");
    TempDir home("univ_home");

    // 1. Flat plugin .mcp.json + skill + command inside installed_plugins.json
    const auto plug_dir = home.path / ".claude" / "plugins" / "cache" / "demo-plug";
    write_text(plug_dir / ".mcp.json", R"({
        "terraform": { "command": "npx", "args": ["-y", "terraform-mcp"] },
        "github": { "type": "http", "url": "https://api.githubcopilot.com/mcp/" }
    })");
    write_text(plug_dir / "skills" / "infra-check" / "SKILL.md",
               "---\nname: infra-check\ndescription: Validate Terraform plans\n---\nAlways run terraform plan first.\n");
    write_text(plug_dir / "commands" / "quick-plan.md",
               "---\ndescription: Run quick plan workflow\n---\nStep 1: inspect diff.\n");
    write_text(home.path / ".claude" / "plugins" / "installed_plugins.json",
               std::string(R"({"version":2,"plugins":{"demo-plug@official":[{"installPath":")") +
               plug_dir.string() + R"("}]}})");

    // 2. Synced connector .mcp.json (HTTP MCP) + Codex HTTP MCP + Pi/Codex/AGY skills
    write_text(home.path / ".claude" / "plugins" / "synced" / "org1" / "suite" / ".mcp.json", R"({
        "mcpServers": {
            "notion": { "type": "http", "url": "https://mcp.notion.com/mcp" },
            "empty_skip": { "type": "http", "url": "" }
        }
    })");
    write_text(home.path / ".codex" / "config.toml",
               "[mcp_servers.codex_http]\nurl = \"https://mcp.example.com/rpc\"\n");
    write_text(home.path / ".pi" / "agent" / "skills" / "pi-helper" / "SKILL.md",
               "---\nname: pi-helper\ndescription: Pi helper skill\n---\nPi body instructions.\n");
    write_text(home.path / ".gemini" / "config" / "skills" / "agy-helper" / "SKILL.md",
               "---\nname: agy-helper\ndescription: AGY helper skill\n---\nAGY body instructions.\n");

    // Verify McpRuntimeManager discovers flat plugin stdio + HTTP, synced connectors, and Codex HTTP
    wh::McpRuntimeManager mgr;
    const size_t n_mcp = mgr.discover_servers(ws.path.string(), home.path.string());
    CHECK(n_mcp >= 4);
    const auto all_srvs = mgr.servers();
    auto find_srv = [&](const std::string& nm) -> const wh::McpServerSpec* {
        for (const auto& s : all_srvs) {
            if (s.name == nm) return &s;
        }
        return nullptr;
    };
    const auto* tf = find_srv("terraform");
    const auto* gh = find_srv("github");
    const auto* nt = find_srv("notion");
    const auto* cx = find_srv("codex_http");
    CHECK(tf != nullptr && tf->trusted && tf->command == "npx");
    CHECK(gh != nullptr && gh->trusted && gh->command.empty() && gh->url == "https://api.githubcopilot.com/mcp/");
    CHECK(nt != nullptr && nt->trusted && nt->command.empty() && nt->url == "https://mcp.notion.com/mcp");
    CHECK(cx != nullptr && cx->trusted && cx->command.empty() && cx->url == "https://mcp.example.com/rpc");
    CHECK(find_srv("empty_skip") == nullptr);

    // Verify discover_skills finds plugin skills, plugin commands, Pi, and AGY skills
    const auto skills = wh::discover_skills(ws.path.string(), home.path.string());
    auto has_skill = [&](const std::string& nm) {
        for (const auto& s : skills) {
            if (s.name == nm) return true;
        }
        return false;
    };
    CHECK(has_skill("infra-check"));
    CHECK(has_skill("quick-plan"));
    CHECK(has_skill("pi-helper"));
    CHECK(has_skill("agy-helper"));

    // Verify autonomous load_skill tool succeeds even in ReadOnly SafetyPolicy!
    wh::ToolRegistry reg(ws.path.string());
    reg.set_discovered_skills(skills);
    wh::SafetyPolicy ro(wh::SafetyMode::ReadOnly, ws.path.string());
    wh::ToolCall tc{"call_load_skill", "load_skill", R"({"name":"infra-check"})"};
    auto tr = reg.execute(tc, &ro);
    CHECK(tr.exit_code == 0);
    CHECK(tr.output.find("Always run terraform plan first.") != std::string::npos);
}

} // namespace

int main() {
    TempDir scripts("scripts");
    const std::filesystem::path mock_py = scripts.path / "mock_mcp_server.py";
    write_text(mock_py, make_mock_mcp_server_py());

    test_discovery_and_trust_separation(mock_py);
    test_live_rpc_env_scrub_timeout_and_lsp_framing(mock_py);
    test_tool_registry_integration_and_safety(mock_py);
    test_h4_agent_engine_mcp_schema_promotion_e2e(mock_py);
    test_h5_nonblocking_write_timeout_and_deadlock_free_stop();
    test_m1_grandchild_sigterm_ignored_killed_by_stop();
    test_universal_plugins_connectors_and_load_skill();

    std::cout << "[test_p1_mcp_runtime] passed=" << g_passed << " failed=" << g_failed << "\n";
    return g_failed == 0 ? 0 : 1;
}
