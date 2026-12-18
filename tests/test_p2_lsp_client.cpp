// Sprint P2 E2E Verification Suite:
//   Lightweight On-Demand LSP Stdio Client (LspClient + LspManager) wired into ToolRegistry & AgentEngine
//
// Tests:
//   1. Lazy startup & host server detection: LspManager spawns 0 processes until first LSP call
//   2. Real Python3 LSP JSON-RPC 2.0 server (strict Content-Length framing):
//      - initialize (rootUri) + initialized + server-initiated workspace/configuration & workDoneProgress/create
//      - textDocument/didOpen + textDocument/publishDiagnostics (exact 1-based line/col/severity/source/message)
//      - File edit on disk -> textDocument/didChange (version increment) -> updated diagnostics
//      - LSP 3.17 textDocument/diagnostic pull fallback when diagnosticProvider is advertised
//   3. textDocument/definition: 1-based <-> 0-based conversion + Location & LocationLink parsing
//   4. textDocument/documentSymbol (hierarchical DocumentSymbol with nested children) + workspace/symbol
//   5. Deferred tool promotion E2E via AgentEngine::run_turn():
//      - Round 1: lsp_* advertised in Zone 1 [TOOLS_INDEX], absent from req["tools"]
//      - Round 1 calls tool_search("lsp") -> Round 2 sees lsp_diagnostics in req["tools"] and executes it
//      - ReadOnly / Plan mode allows lsp_* read-only tools without approval prompts
//      - Path traversal (../etc/passwd, /etc/passwd) cleanly rejected
//      - set_workspace_dir() cleanly stops previous workspace LSP servers
//   6. Stalled LSP server timeout (< 1s) + -pgid SIGTERM/SIGKILL reap leaving ZERO zombies & ZERO orphan grandchildren

#include "harness/agent_loop.hpp"
#include "harness/lsp_client.hpp"
#include "harness/provider.hpp"
#include "harness/sandbox_otel.hpp"
#include "harness/tools.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond)                                                                     \
    do {                                                                                \
        if (cond) {                                                                     \
            ++g_passed;                                                                 \
        } else {                                                                        \
            ++g_failed;                                                                 \
            std::cerr << "FAIL [" << __FILE__ << ":" << __LINE__ << "] " #cond << "\n"; \
        }                                                                               \
    } while (0)

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag) {
        static std::atomic<int> seq{0};
        path = std::filesystem::temp_directory_path() /
               ("mako_p2_lsp_" + tag + "_" + std::to_string(::getpid()) + "_" +
                std::to_string(seq.fetch_add(1)));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
        ::chmod(path.c_str(), 0700);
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

std::string read_text(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool is_process_completely_gone(pid_t pid) {
    if (pid <= 0) return true;
    int status = 0;
    pid_t wr = ::waitpid(pid, &status, WNOHANG);
    if (wr > 0) return false; // Was an unreaped zombie!
    if (wr == 0) return false; // Still running!
    if (errno != ECHILD) return false;
    return (::kill(pid, 0) == -1 && errno == ESRCH);
}

bool is_pid_gone(pid_t pid) {
    if (pid <= 0) return true;
    for (int i = 0; i < 40; ++i) {
        if (::kill(pid, 0) == -1 && errno == ESRCH) return true;
        ::usleep(10000);
    }
    return (::kill(pid, 0) == -1 && errno == ESRCH);
}

std::string make_mock_lsp_server_py() {
    return R"PY(#!/usr/bin/env python3
import errno
import json
import os
import signal
import subprocess
import sys
import threading
import time
from urllib.parse import unquote

pull_diag_mode = ("--pull-diag" in sys.argv)
stall_mode = ("--stall" in sys.argv)
oversized_mode = ("--oversized-frame" in sys.argv)
try_write_escape = ("--try-write-escape" in sys.argv)
delay_diag_ms = 0
check_fd = -1
for i, arg in enumerate(sys.argv):
    if arg == "--delay-diag-ms" and i + 1 < len(sys.argv):
        delay_diag_ms = int(sys.argv[i + 1])
    elif arg == "--check-fd" and i + 1 < len(sys.argv):
        check_fd = int(sys.argv[i + 1])

gc_pid = -1
if stall_mode:
    # Ignore SIGTERM to prove client escalates to SIGKILL on -pgid!
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    gc = subprocess.Popen([sys.executable, "-c", "import signal, time; signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(60)"])
    gc_pid = gc.pid

stdin = sys.stdin.buffer
stdout = sys.stdout.buffer
write_lock = threading.Lock()

def send_msg(obj):
    body = json.dumps(obj, separators=(",", ":")).encode("utf-8")
    header = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii")
    with write_lock:
        stdout.write(header + body)
        stdout.flush()

def read_msg():
    headers = {}
    while True:
        line = stdin.readline()
        if not line:
            return None
        if line in (b"\r\n", b"\n"):
            break
        decoded = line.decode("ascii", errors="replace").strip()
        if ":" in decoded:
            k, v = decoded.split(":", 1)
            headers[k.strip().lower()] = v.strip()
    if "content-length" not in headers:
        return None
    n = int(headers["content-length"])
    body = b""
    while len(body) < n:
        chunk = stdin.read(n - len(body))
        if not chunk:
            return None
        body += chunk
    return json.loads(body.decode("utf-8"))

root_uri = ""
root_path = ""
init_params_captured = {}
escape_status = "SKIPPED"
tmpdir_status = "SKIPPED"
docs = {}       # uri -> {"version": int, "text": str}
server_req_id = 9000
pending_server_reqs = {}
config_reply_ok = False

def compute_diagnostics(text):
    diags = []
    for idx, line in enumerate(text.splitlines()):
        if "ERROR:" in line:
            col = line.index("ERROR:")
            diags.append({
                "range": {
                    "start": {"line": idx, "character": col},
                    "end": {"line": idx, "character": col + 6}
                },
                "severity": 1,
                "source": "mock-lsp",
                "message": line[col:].strip()
            })
        elif "WARN:" in line:
            col = line.index("WARN:")
            diags.append({
                "range": {
                    "start": {"line": idx, "character": col},
                    "end": {"line": idx, "character": col + 5}
                },
                "severity": 2,
                "source": "mock-lsp",
                "message": line[col:].strip()
            })
    return diags

def publish_diags(uri):
    info = docs.get(uri, {"version": 1, "text": ""})
    diags = compute_diagnostics(info["text"])
    if not config_reply_ok:
        diags.append({
            "range": {"start": {"line": 0, "character": 0}, "end": {"line": 0, "character": 1}},
            "severity": 1,
            "source": "mock-lsp",
            "message": "server request workspace/configuration was NOT answered"
        })
    send_msg({
        "jsonrpc": "2.0",
        "method": "textDocument/publishDiagnostics",
        "params": {
            "uri": uri,
            "version": info["version"],
            "diagnostics": diags
        }
    })

while True:
    msg = read_msg()
    if msg is None:
        break

    # Handle client response to our server-initiated requests
    if "method" not in msg and "id" in msg:
        rid = msg["id"]
        if rid in pending_server_reqs:
            req_method = pending_server_reqs.pop(rid)
            if req_method == "workspace/configuration" and "result" in msg:
                config_reply_ok = True
        continue

    method = msg.get("method", "")
    req_id = msg.get("id", None)
    params = msg.get("params") or {}

    if method == "initialize":
        if oversized_mode:
            with write_lock:
                stdout.write(b"Content-Length: 5242880\r\n\r\n{}")
                stdout.flush()
            continue
        init_params_captured = params
        root_uri = params.get("rootUri", "")
        root_path = params.get("rootPath", "")
        if try_write_escape and root_path:
            try:
                with open(os.path.join(root_path, "lsp_escape.txt"), "w") as ef:
                    ef.write("escaped!")
                escape_status = "WROTE"
            except OSError as e:
                escape_status = errno.errorcode.get(e.errno, f"ERRNO_{e.errno}")
            td_env = os.environ.get("TMPDIR", "")
            if td_env:
                try:
                    with open(os.path.join(td_env, "cache_ok.txt"), "w") as cf:
                        cf.write("ok")
                    tmpdir_status = "OK"
                except OSError as e:
                    tmpdir_status = errno.errorcode.get(e.errno, f"ERRNO_{e.errno}")
        caps = {
            "textDocumentSync": 1,
            "definitionProvider": True,
            "documentSymbolProvider": True,
            "workspaceSymbolProvider": True
        }
        if pull_diag_mode:
            caps["diagnosticProvider"] = {"interFileDependencies": False, "workspaceDiagnostics": False}
        # Send server-initiated requests BEFORE replying to initialize to verify interleaving!
        server_req_id += 1
        pending_server_reqs[server_req_id] = "workspace/configuration"
        send_msg({
            "jsonrpc": "2.0",
            "id": server_req_id,
            "method": "workspace/configuration",
            "params": {"items": [{"section": "mockLsp"}]}
        })
        server_req_id += 1
        pending_server_reqs[server_req_id] = "window/workDoneProgress/create"
        send_msg({
            "jsonrpc": "2.0",
            "id": server_req_id,
            "method": "window/workDoneProgress/create",
            "params": {"token": "init-1"}
        })
        send_msg({
            "jsonrpc": "2.0",
            "id": req_id,
            "result": {
                "capabilities": caps,
                "serverInfo": {"name": "mock-py-lsp", "version": "1.0"}
            }
        })
    elif method == "initialized":
        pass
    elif method == "textDocument/didOpen":
        td = params.get("textDocument") or {}
        uri = td.get("uri", "")
        docs[uri] = {"version": int(td.get("version", 1)), "text": td.get("text", "")}
        if not pull_diag_mode and not stall_mode:
            if delay_diag_ms > 0:
                t = threading.Timer(delay_diag_ms / 1000.0, publish_diags, args=(uri,))
                t.daemon = True
                t.start()
            else:
                publish_diags(uri)
    elif method == "textDocument/didChange":
        td = params.get("textDocument") or {}
        uri = td.get("uri", "")
        ver = int(td.get("version", 1))
        changes = params.get("contentChanges") or []
        text = changes[-1].get("text", "") if changes else ""
        docs[uri] = {"version": ver, "text": text}
        if not pull_diag_mode and not stall_mode:
            if delay_diag_ms > 0:
                t = threading.Timer(delay_diag_ms / 1000.0, publish_diags, args=(uri,))
                t.daemon = True
                t.start()
            else:
                publish_diags(uri)
    elif method == "textDocument/diagnostic":
        td = params.get("textDocument") or {}
        uri = td.get("uri", "")
        info = docs.get(uri, {"version": 1, "text": ""})
        send_msg({
            "jsonrpc": "2.0",
            "id": req_id,
            "result": {
                "kind": "full",
                "items": compute_diagnostics(info["text"])
            }
        })
    elif method == "textDocument/definition":
        if stall_mode:
            time.sleep(30)
        pos = params.get("position") or {}
        line0 = int(pos.get("line", -1))
        char0 = int(pos.get("character", -1))
        defs_uri = root_uri.rstrip("/") + "/src/defs.mock"
        if line0 == 2 and char0 == 6:
            # Standard Location
            send_msg({
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "uri": defs_uri,
                    "range": {
                        "start": {"line": 9, "character": 4},
                        "end": {"line": 9, "character": 12}
                    }
                }
            })
        elif line0 == 3 and char0 == 1:
            # LSP LocationLink[]
            send_msg({
                "jsonrpc": "2.0",
                "id": req_id,
                "result": [
                    {
                        "targetUri": defs_uri,
                        "targetRange": {
                            "start": {"line": 14, "character": 0},
                            "end": {"line": 18, "character": 1}
                        },
                        "targetSelectionRange": {
                            "start": {"line": 14, "character": 8},
                            "end": {"line": 14, "character": 16}
                        }
                    }
                ]
            })
        else:
            send_msg({"jsonrpc": "2.0", "id": req_id, "result": []})
    elif method == "textDocument/documentSymbol":
        send_msg({
            "jsonrpc": "2.0",
            "id": req_id,
            "result": [
                {
                    "name": "Engine",
                    "kind": 5,
                    "range": {"start": {"line": 0, "character": 0}, "end": {"line": 8, "character": 1}},
                    "selectionRange": {"start": {"line": 0, "character": 6}, "end": {"line": 0, "character": 12}},
                    "children": [
                        {
                            "name": "run",
                            "kind": 6,
                            "range": {"start": {"line": 2, "character": 4}, "end": {"line": 5, "character": 5}},
                            "selectionRange": {"start": {"line": 2, "character": 8}, "end": {"line": 2, "character": 11}}
                        }
                    ]
                }
            ]
        })
    elif method == "workspace/symbol":
        raw_q = str(params.get("query", ""))
        defs_uri = root_uri.rstrip("/") + "/src/defs.mock"
        app_uri = root_uri.rstrip("/") + "/src/app.mock"
        if raw_q == "__grandchild_pid__":
            send_msg({"jsonrpc": "2.0", "id": req_id, "result": [
                {"name": str(gc_pid), "kind": 13,
                 "location": {"uri": app_uri, "range": {"start": {"line": 0, "character": 0}, "end": {"line": 0, "character": 1}}}}
            ]})
            continue
        if raw_q == "__probe_escape__":
            send_msg({"jsonrpc": "2.0", "id": req_id, "result": [
                {"name": escape_status, "kind": 13,
                 "location": {"uri": app_uri, "range": {"start": {"line": 0, "character": 0}, "end": {"line": 0, "character": 1}}}},
                {"name": "tmpdir=" + tmpdir_status, "kind": 13,
                 "location": {"uri": app_uri, "range": {"start": {"line": 0, "character": 0}, "end": {"line": 0, "character": 1}}}}
            ]})
            continue
        if raw_q == "__probe_init__":
            send_msg({"jsonrpc": "2.0", "id": req_id, "result": [
                {"name": json.dumps(init_params_captured, separators=(",", ":")), "kind": 13,
                 "location": {"uri": app_uri, "range": {"start": {"line": 0, "character": 0}, "end": {"line": 0, "character": 1}}}}
            ]})
            continue
        if raw_q == "__probe_env__":
            leaked_fd_open = False
            if check_fd >= 3:
                try:
                    os.fstat(check_fd)
                    leaked_fd_open = True
                except OSError:
                    leaked_fd_open = False
            info = {
                "PATH": os.environ.get("PATH", ""),
                "HOME": os.environ.get("HOME", ""),
                "TMPDIR": os.environ.get("TMPDIR", ""),
                "XDG_CACHE_HOME": os.environ.get("XDG_CACHE_HOME", ""),
                "MAKO_TEST_API_KEY": os.environ.get("MAKO_TEST_API_KEY", ""),
                "MAKO_TEST_TOKEN": os.environ.get("MAKO_TEST_TOKEN", ""),
                "MAKO_TEST_SECRET": os.environ.get("MAKO_TEST_SECRET", ""),
                "LEAKED_FD_OPEN": leaked_fd_open,
            }
            send_msg({"jsonrpc": "2.0", "id": req_id, "result": [
                {"name": json.dumps(info, separators=(",", ":")), "kind": 13,
                 "location": {"uri": app_uri, "range": {"start": {"line": 0, "character": 0}, "end": {"line": 0, "character": 1}}}}
            ]})
            continue
        q = raw_q.lower()
        all_syms = [
            {
                "name": "Engine",
                "kind": 5,
                "location": {"uri": app_uri, "range": {"start": {"line": 0, "character": 6}, "end": {"line": 0, "character": 12}}}
            },
            {
                "name": "compute_hash",
                "kind": 12,
                "location": {"uri": defs_uri, "range": {"start": {"line": 9, "character": 4}, "end": {"line": 9, "character": 16}}}
            }
        ]
        matched = [s for s in all_syms if not q or q in s["name"].lower()]
        send_msg({"jsonrpc": "2.0", "id": req_id, "result": matched})
    elif method == "shutdown":
        send_msg({"jsonrpc": "2.0", "id": req_id, "result": None})
    elif method == "exit":
        break
)PY";
}

void test_lazy_startup_and_host_detection(const std::filesystem::path& mock_py) {
    TempDir ws("lazy");
    wh::LspManager mgr(ws.path.string());

    // ZERO processes spawned on construction or status()!
    CHECK(mgr.running_count() == 0);
    auto st = mgr.status();
    CHECK(st.size() == 5); // cpp, go, python, rust, typescript
    bool has_cpp = false, has_py = false, has_ts = false, has_rs = false, has_go = false;
    for (const auto& s : st) {
        CHECK(!s.running);
        CHECK(s.pid == -1);
        if (s.language_id == "cpp")        has_cpp = true;
        if (s.language_id == "python")     has_py  = true;
        if (s.language_id == "typescript") has_ts  = true;
        if (s.language_id == "rust")       has_rs  = true;
        if (s.language_id == "go")         has_go  = true;
    }
    CHECK(has_cpp && has_py && has_ts && has_rs && has_go);

    // Registering a custom server must ALSO stay lazy (0 processes spawned)!
    mgr.register_server(wh::LspServerConfig{
        "mocklang",
        "python3",
        {mock_py.string()},
        {".mock"}
    });
    CHECK(mgr.running_count() == 0);
    CHECK(mgr.language_for_path("src/app.mock") == "mocklang");
}

void test_diagnostics_didchange_definition_and_symbols(const std::filesystem::path& mock_py) {
    TempDir ws("core");
    const auto app_file  = ws.path / "src" / "app.mock";
    const auto defs_file = ws.path / "src" / "defs.mock";

    write_text(app_file,
               "class Engine:\n"
               "    # line 2\n"
               "    x = ERROR: undefined symbol foo\n"
               "    y = WARN: unused variable bar\n");
    write_text(defs_file, "def compute_hash():\n    return 42\n");

    wh::LspManager mgr(ws.path.string());
    mgr.register_server(wh::LspServerConfig{
        "mocklang",
        "python3",
        {mock_py.string()},
        {".mock"}
    });
    CHECK(mgr.running_count() == 0);

    // 1. Diagnostics via didOpen + publishDiagnostics (also verifies workspace/configuration reply!)
    std::vector<wh::LspDiagnostic> diags;
    std::string err;
    CHECK(mgr.get_diagnostics("src/app.mock", diags, 4000, &err));
    CHECK(mgr.running_count() == 1);
    CHECK(diags.size() == 2);
    if (diags.size() == 2) {
        CHECK(diags[0].rel_path == "src/app.mock");
        CHECK(diags[0].line == 3);
        CHECK(diags[0].col == 9); // "    x = ERROR:" -> index 8 (0-based) => col 9 (1-based)
        CHECK(diags[0].severity == 1);
        CHECK(diags[0].source == "mock-lsp");
        CHECK(diags[0].message.find("undefined symbol foo") != std::string::npos);

        CHECK(diags[1].line == 4);
        CHECK(diags[1].col == 9);
        CHECK(diags[1].severity == 2);
        CHECK(diags[1].message.find("unused variable bar") != std::string::npos);
    }

    // 2. File edit on disk -> didChange (version 2) -> updated diagnostics!
    write_text(app_file,
               "class Engine:\n"
               "    def run(self):\n"
               "        return 123\n"
               "    # clean now\n");
    std::vector<wh::LspDiagnostic> diags_after;
    CHECK(mgr.get_diagnostics("src/app.mock", diags_after, 4000, &err));
    CHECK(diags_after.empty());

    // Edit again to introduce a new error on line 2 -> didChange (version 3)!
    write_text(app_file,
               "class Engine:\n"
               "  ERROR: type mismatch\n");
    std::vector<wh::LspDiagnostic> diags_v3;
    CHECK(mgr.get_diagnostics("src/app.mock", diags_v3, 4000, &err));
    CHECK(diags_v3.size() == 1);
    if (diags_v3.size() == 1) {
        CHECK(diags_v3[0].line == 2);
        CHECK(diags_v3[0].col == 3);
        CHECK(diags_v3[0].message.find("type mismatch") != std::string::npos);
    }

    // 3. goto_definition: 1-based <-> 0-based accuracy for BOTH Location and LocationLink!
    std::vector<wh::LspLocation> locs1;
    CHECK(mgr.goto_definition("src/app.mock", 3, 7, locs1, 4000, &err));
    CHECK(locs1.size() == 1);
    if (locs1.size() == 1) {
        CHECK(locs1[0].rel_path == "src/defs.mock");
        CHECK(locs1[0].line == 10); // 0-based 9 -> 1-based 10
        CHECK(locs1[0].col == 5);   // 0-based 4 -> 1-based 5
    }

    std::vector<wh::LspLocation> locs2;
    CHECK(mgr.goto_definition("src/app.mock", 4, 2, locs2, 4000, &err));
    CHECK(locs2.size() == 1);
    if (locs2.size() == 1) {
        CHECK(locs2[0].rel_path == "src/defs.mock");
        CHECK(locs2[0].line == 15); // targetSelectionRange 0-based 14 -> 1-based 15
        CHECK(locs2[0].col == 9);   // targetSelectionRange 0-based 8  -> 1-based 9
    }

    // 4. document_symbols: hierarchical DocumentSymbol[] with nested children!
    std::vector<wh::LspSymbol> doc_syms;
    CHECK(mgr.document_symbols("src/app.mock", doc_syms, 4000, &err));
    CHECK(doc_syms.size() == 2);
    if (doc_syms.size() == 2) {
        CHECK(doc_syms[0].name == "Engine");
        CHECK(doc_syms[0].kind == "Class");
        CHECK(doc_syms[0].rel_path == "src/app.mock");
        CHECK(doc_syms[0].line == 1);
        CHECK(doc_syms[0].col == 7);

        CHECK(doc_syms[1].name == "run");
        CHECK(doc_syms[1].kind == "Method");
        CHECK(doc_syms[1].rel_path == "src/app.mock");
        CHECK(doc_syms[1].line == 3);
        CHECK(doc_syms[1].col == 9);
    }

    // 5. workspace_symbols: SymbolInformation[]
    std::vector<wh::LspSymbol> ws_syms;
    CHECK(mgr.workspace_symbols("compute", ws_syms, "", 4000, &err));
    CHECK(ws_syms.size() == 1);
    if (ws_syms.size() == 1) {
        CHECK(ws_syms[0].name == "compute_hash");
        CHECK(ws_syms[0].kind == "Function");
        CHECK(ws_syms[0].rel_path == "src/defs.mock");
        CHECK(ws_syms[0].line == 10);
        CHECK(ws_syms[0].col == 5);
    }

    // 6. Path traversal rejection directly on LspManager
    std::vector<wh::LspDiagnostic> bad_diags;
    std::string trav_err;
    CHECK(!mgr.get_diagnostics("../etc/passwd", bad_diags, 2000, &trav_err));
    CHECK(trav_err.find("escapes workspace") != std::string::npos);

    // 7. set_workspace_dir stops old server cleanly with ZERO zombies
    const pid_t old_pid = mgr.server_pid("mocklang");
    CHECK(old_pid > 0);
    TempDir ws2("core_ws2");
    mgr.set_workspace_dir(ws2.path.string());
    CHECK(mgr.running_count() == 0);
    CHECK(is_process_completely_gone(old_pid));
}

void test_pull_diagnostics_lsp_317_fallback(const std::filesystem::path& mock_py) {
    TempDir ws("pull_diag");
    write_text(ws.path / "main.pull", "ok\nERROR: pull diagnostic works\n");

    wh::LspManager mgr(ws.path.string());
    mgr.register_server(wh::LspServerConfig{
        "pulllang",
        "python3",
        {mock_py.string(), "--pull-diag"},
        {".pull"}
    });

    std::vector<wh::LspDiagnostic> diags;
    std::string err;
    CHECK(mgr.get_diagnostics("main.pull", diags, 4000, &err));
    CHECK(diags.size() == 1);
    if (diags.size() == 1) {
        CHECK(diags[0].line == 2);
        CHECK(diags[0].col == 1);
        CHECK(diags[0].message.find("pull diagnostic works") != std::string::npos);
    }

    const pid_t pid = mgr.server_pid("pulllang");
    mgr.stop_all();
    CHECK(is_process_completely_gone(pid));
}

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

void test_deferred_tool_promotion_agent_engine_e2e(const std::filesystem::path& mock_py) {
    TempDir ws("agent_e2e");
    write_text(ws.path / "src" / "app.mock", "ERROR: broken expression\n");
    write_text(ws.path / "src" / "defs.mock", "def helper(): pass\n");

    auto provider = std::make_shared<CapturingMockProvider>();
    provider->enqueue_tool_calls(
        {wh::ToolCall{"call_r1_search", "tool_search", R"({"query":"lsp"})"}});
    provider->enqueue_tool_calls(
        {wh::ToolCall{"call_r2_diag", "lsp_diagnostics", R"({"path":"src/app.mock"})"}});
    provider->enqueue_text("Found LSP error on line 1.");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = ws.path.string();
    cfg.safety_mode    = wh::SafetyMode::ReadOnly;
    cfg.execution_mode = wh::AgentExecutionMode::Plan;

    wh::AgentEngine engine(cfg, provider);
    CHECK(engine.tools().lsp_manager() != nullptr);
    CHECK(engine.tools().lsp_manager()->running_count() == 0);

    engine.tools().lsp_manager()->register_server(wh::LspServerConfig{
        "mocklang",
        "python3",
        {mock_py.string()},
        {".mock"}
    });
    CHECK(engine.tools().lsp_manager()->running_count() == 0);

    engine.freeze_static_prefix("You are mako LSP test agent.");

    // Zone 1 compact index advertises lsp_* tools without bloating Round 1 req["tools"]!
    CHECK(engine.frozen_prefix().find("lsp_diagnostics") != std::string::npos);
    CHECK(engine.frozen_prefix().find("lsp_definition") != std::string::npos);
    CHECK(engine.frozen_prefix().find("lsp_symbols") != std::string::npos);

    std::string diag_output;
    int diag_exit = -1;
    int approval_prompts = 0;
    std::string last_approval_reason;
    wh::AgentEngine::TurnCallbacks cb;
    cb.on_approval_request = [&](const wh::ApprovalRequest& req) -> wh::ApprovalDecision {
        ++approval_prompts;
        last_approval_reason = req.reason;
        return wh::ApprovalDecision::AllowOnce;
    };
    cb.on_tool_done = [&](const wh::ToolResult& tr) {
        if (tr.name == "lsp_diagnostics") {
            diag_output = tr.output;
            diag_exit   = tr.exit_code;
        }
    };

    auto turn = engine.run_turn("Check LSP diagnostics on src/app.mock", cb);
    CHECK(turn.ok);
    CHECK(turn.tool_calls_executed == 2);
    CHECK(approval_prompts == 1);
    CHECK(last_approval_reason.find("Start sandboxed LSP server for workspace") != std::string::npos);
    CHECK(engine.tools().lsp_manager()->is_workspace_approved());
    CHECK(diag_exit == 0);
    CHECK(diag_output.find("src/app.mock:1:1 [error] (mock-lsp): ERROR: broken expression") != std::string::npos);
    CHECK(provider->captured_schemas.size() == 3);

    auto find_schema = [](const std::vector<std::pair<std::string, std::string>>& schemas,
                          const std::string& name) -> const std::string* {
        for (const auto& [k, v] : schemas) {
            if (k == name) return &v;
        }
        return nullptr;
    };

    if (provider->captured_schemas.size() >= 2) {
        // Round 1: lsp_diagnostics NOT in req["tools"] (deferred!)
        CHECK(find_schema(provider->captured_schemas[0], "lsp_diagnostics") == nullptr);
        CHECK(find_schema(provider->captured_schemas[0], "lsp_definition") == nullptr);
        CHECK(find_schema(provider->captured_schemas[0], "lsp_symbols") == nullptr);

        // Round 2: after tool_search("lsp"), lsp_diagnostics IS promoted into req["tools"]!
        const std::string* promoted = find_schema(provider->captured_schemas[1], "lsp_diagnostics");
        CHECK(promoted != nullptr);
        if (promoted != nullptr) {
            wh::Json j;
            CHECK(wh::Json::try_parse(*promoted, j));
            CHECK(j.is_object() && j.get("type").as_str() == "function");
            CHECK(j.get("function").get("name").as_str() == "lsp_diagnostics");
        }
    }

    // Verify ReadOnly + Plan mode allows lsp_definition and lsp_symbols without approval,
    // AND rejects path traversal (../etc/passwd)!
    {
        wh::SafetyPolicy ro(wh::SafetyMode::ReadOnly, ws.path.string());
        wh::ToolCall tc_def{"c_def", "lsp_definition", R"({"path":"src/app.mock","line":3,"col":7})"};
        auto tr_def = engine.tools().execute(tc_def, &ro, nullptr, false, nullptr, nullptr, nullptr,
                                             wh::AgentExecutionMode::Plan);
        CHECK(tr_def.exit_code == 0);
        CHECK(tr_def.output.find("src/defs.mock:10:5") != std::string::npos);

        wh::ToolCall tc_sym{"c_sym", "lsp_symbols", R"({"path":"src/app.mock"})"};
        auto tr_sym = engine.tools().execute(tc_sym, &ro, nullptr, false, nullptr, nullptr, nullptr,
                                             wh::AgentExecutionMode::Plan);
        CHECK(tr_sym.exit_code == 0);
        CHECK(tr_sym.output.find("[Class] Engine") != std::string::npos);
        CHECK(tr_sym.output.find("[Method] run") != std::string::npos);

        wh::ToolCall tc_trav{"c_trav", "lsp_diagnostics", R"({"path":"../etc/passwd"})"};
        auto tr_trav = engine.tools().execute(tc_trav, &ro, nullptr, false, nullptr, nullptr, nullptr,
                                              wh::AgentExecutionMode::Plan);
        CHECK(tr_trav.exit_code == 2);

        wh::ToolCall tc_trav_nop{"c_trav2", "lsp_diagnostics", R"({"path":"../etc/passwd"})"};
        auto tr_trav_nop = engine.tools().execute(tc_trav_nop, nullptr);
        CHECK(tr_trav_nop.exit_code == 2);
        CHECK(tr_trav_nop.output.find("escapes workspace") != std::string::npos);
    }

    const pid_t pid = engine.tools().lsp_manager()->server_pid("mocklang");
    CHECK(pid > 0);
    engine.tools().lsp_manager()->stop_all();
    CHECK(is_process_completely_gone(pid));
}

void test_stalled_server_timeout_and_pgid_cleanup(const std::filesystem::path& mock_py) {
    TempDir ws("stall");
    write_text(ws.path / "a.stall", "hello\n");

    wh::LspClient client(wh::LspServerConfig{
        "stalllang",
        "python3",
        {mock_py.string(), "--stall"},
        {".stall"}
    }, /*allow_explicit_path=*/true);

    std::string err;
    CHECK(client.start_and_initialize(ws.path.string(), 4000, &err));
    const pid_t srv_pid = client.child_pid();
    CHECK(srv_pid > 0);

    // Query grandchild PID via LSP (workspace is Landlock read-only, so server cannot write PID file!)
    pid_t gc_pid = -1;
    {
        std::vector<wh::LspSymbol> syms;
        CHECK(client.workspace_symbols("__grandchild_pid__", syms, 4000, &err));
        if (!syms.empty()) {
            gc_pid = static_cast<pid_t>(std::atoi(syms[0].name.c_str()));
        }
    }
    CHECK(gc_pid > 0);

    // Stalled goto_definition MUST time out cleanly in < 1s AND reap child + grandchild (-pgid)!
    auto t0 = std::chrono::steady_clock::now();
    std::vector<wh::LspLocation> locs;
    const bool ok = client.goto_definition("a.stall", 1, 1, locs, /*timeout_ms=*/200, &err);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();

    CHECK(!ok);
    CHECK(err.find("timed out") != std::string::npos);
    CHECK(elapsed_ms < 1000);
    CHECK(!client.is_running());
    CHECK(is_process_completely_gone(srv_pid));
    CHECK(is_pid_gone(gc_pid));

    // Also verify explicit stop() on a stalled server ignoring SIGTERM returns in < 1s with zero orphans!
    wh::LspClient client2(wh::LspServerConfig{
        "stalllang",
        "python3",
        {mock_py.string(), "--stall"},
        {".stall"}
    }, /*allow_explicit_path=*/true);
    CHECK(client2.start_and_initialize(ws.path.string(), 4000, &err));
    const pid_t srv_pid2 = client2.child_pid();
    pid_t gc_pid2 = -1;
    {
        std::vector<wh::LspSymbol> syms;
        CHECK(client2.workspace_symbols("__grandchild_pid__", syms, 4000, &err));
        if (!syms.empty()) {
            gc_pid2 = static_cast<pid_t>(std::atoi(syms[0].name.c_str()));
        }
    }
    CHECK(srv_pid2 > 0 && gc_pid2 > 0);

    auto t1 = std::chrono::steady_clock::now();
    client2.stop();
    const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t1)
                             .count();
    CHECK(stop_ms < 1000);
    CHECK(!client2.is_running());
    CHECK(is_process_completely_gone(srv_pid2));
    CHECK(is_pid_gone(gc_pid2));

    // Verify 4 MiB Content-Length frame cap rejects oversized frames cleanly without OOM!
    wh::LspClient client3(wh::LspServerConfig{
        "biglang",
        "python3",
        {mock_py.string(), "--oversized-frame"},
        {".big"}
    }, /*allow_explicit_path=*/true);
    std::string big_err;
    CHECK(!client3.start_and_initialize(ws.path.string(), 2000, &big_err));
    CHECK(big_err.find("4 MiB") != std::string::npos);
    CHECK(!client3.is_running());
}

// ============================================================================
// Sprint P2 Trio Security Regression Tests (C2, H6, H7, H9, H10 + L5 + FD-close)
// ============================================================================

void test_c2_sandboxed_lsp_blocks_workspace_write_and_scrubs_env_fds(const std::filesystem::path& mock_py) {
    TempDir ws("c2_sandbox");
    write_text(ws.path / "src" / "app.mock", "ok\n");

    // Set secret env vars in parent + open a non-CLOEXEC pipe FD >= 3 to verify child isolation!
    ::setenv("MAKO_TEST_API_KEY", "sk-top-secret-123", 1);
    ::setenv("MAKO_TEST_TOKEN", "ghp_secret_token_456", 1);
    ::setenv("MAKO_TEST_SECRET", "ultra_secret_789", 1);

    int leak_pipe[2] = {-1, -1};
    CHECK(::pipe(leak_pipe) == 0); // Intentionally WITHOUT O_CLOEXEC to verify close_range(3, ~0U)!
    const int leaked_fd = leak_pipe[0];

    wh::LspClient client(wh::LspServerConfig{
        "mocklang",
        "python3",
        {mock_py.string(), "--try-write-escape", "--check-fd", std::to_string(leaked_fd)},
        {".mock"}
    }, /*allow_explicit_path=*/true);

    std::string err;
    CHECK(client.start_and_initialize(ws.path.string(), 4000, &err));

    // 1. Landlock MUST block workspace write (EACCES) and lsp_escape.txt MUST NOT exist!
    CHECK(!std::filesystem::exists(ws.path / "lsp_escape.txt"));
    std::vector<wh::LspSymbol> esc_syms;
    CHECK(client.workspace_symbols("__probe_escape__", esc_syms, 4000, &err));
    CHECK(esc_syms.size() == 2);
    if (esc_syms.size() >= 2) {
        if (wh::LandlockSandbox::is_supported()) {
            CHECK(esc_syms[0].name == "EACCES" || esc_syms[0].name == "EPERM");
        }
        CHECK(esc_syms[1].name == "tmpdir=OK");
    }

    // 2. Child environment MUST strip secrets, redirect HOME/TMPDIR/XDG_CACHE_HOME to private cache dir,
    //    and close ALL inherited FDs >= 3!
    std::vector<wh::LspSymbol> env_syms;
    CHECK(client.workspace_symbols("__probe_env__", env_syms, 4000, &err));
    CHECK(env_syms.size() == 1);
    std::string child_tmpdir;
    if (env_syms.size() == 1) {
        wh::Json ej;
        CHECK(wh::Json::try_parse(env_syms[0].name, ej));
        CHECK(ej.get("MAKO_TEST_API_KEY").as_str().empty());
        CHECK(ej.get("MAKO_TEST_TOKEN").as_str().empty());
        CHECK(ej.get("MAKO_TEST_SECRET").as_str().empty());
        CHECK(!ej.get("LEAKED_FD_OPEN").as_bool(true));
        child_tmpdir = ej.get("TMPDIR").as_str();
        CHECK(!child_tmpdir.empty());
        CHECK(child_tmpdir.find("mako_lsp_") != std::string::npos);
        CHECK(ej.get("HOME").as_str() == child_tmpdir);
        CHECK(ej.get("XDG_CACHE_HOME").as_str() == child_tmpdir);
    }

    client.stop();
    if (leak_pipe[0] >= 0) ::close(leak_pipe[0]);
    if (leak_pipe[1] >= 0) ::close(leak_pipe[1]);
    ::unsetenv("MAKO_TEST_API_KEY");
    ::unsetenv("MAKO_TEST_TOKEN");
    ::unsetenv("MAKO_TEST_SECRET");

    // 3. Private 0700 cache dir MUST be cleaned up on stop()!
    if (!child_tmpdir.empty()) {
        CHECK(!std::filesystem::exists(child_tmpdir));
    }
}

void test_c2_security_mode_and_plan_approval_gate(const std::filesystem::path& mock_py) {
    TempDir ws("c2_gate");
    write_text(ws.path / "src" / "app.mock", "ERROR: gate test\n");
    write_text(ws.path / "src" / "defs.mock", "def x(): pass\n");

    auto make_lsp_mgr = [&]() {
        auto mgr = std::make_shared<wh::LspManager>(ws.path.string());
        mgr->register_server(wh::LspServerConfig{
            "mocklang",
            "python3",
            {mock_py.string()},
            {".mock"}
        });
        return mgr;
    };

    wh::ToolCall tc_diag{"c_diag", "lsp_diagnostics", R"({"path":"src/app.mock"})"};
    wh::ToolCall tc_sym{"c_sym", "lsp_symbols", R"({"path":"src/app.mock"})"};

    // 1. SafeMode blocks spawning external LSP server with exit_code = 2!
    {
        wh::ToolRegistry reg(ws.path.string(), wh::SecurityMode::SafeMode, true);
        auto mgr = make_lsp_mgr();
        reg.attach_lsp_manager(mgr);
        auto tr = reg.execute(tc_diag, nullptr, nullptr, false, nullptr, nullptr, nullptr,
                              wh::AgentExecutionMode::Auto);
        CHECK(tr.exit_code == 2);
        CHECK(tr.output.find("Blocked in safe/restricted security mode") != std::string::npos);
        CHECK(mgr->running_count() == 0);
    }

    // 2. Restricted mode blocks spawning external LSP server with exit_code = 2!
    {
        wh::ToolRegistry reg(ws.path.string(), wh::SecurityMode::Restricted, true);
        auto mgr = make_lsp_mgr();
        reg.attach_lsp_manager(mgr);
        auto tr = reg.execute(tc_diag, nullptr, nullptr, false, nullptr, nullptr, nullptr,
                              wh::AgentExecutionMode::Auto);
        CHECK(tr.exit_code == 2);
        CHECK(tr.output.find("Blocked in safe/restricted security mode") != std::string::npos);
        CHECK(mgr->running_count() == 0);
    }

    // 3. Plan mode (unapproved workspace): headless returns exit_code=3, denied returns exit_code=3,
    //    approved succeeds ONCE and marks workspace approved so subsequent lsp_* calls need 0 prompts!
    {
        wh::ToolRegistry reg(ws.path.string(), wh::SecurityMode::Standard, true);
        auto mgr = make_lsp_mgr();
        reg.attach_lsp_manager(mgr);
        wh::SafetyPolicy ro(wh::SafetyMode::ReadOnly, ws.path.string());

        // 3a. No approval callback -> exit_code = 3, 0 processes spawned!
        auto tr_no_cb = reg.execute(tc_diag, &ro, nullptr, false, nullptr, nullptr, nullptr,
                                    wh::AgentExecutionMode::Plan);
        CHECK(tr_no_cb.exit_code == 3);
        CHECK(tr_no_cb.output.find("Start sandboxed LSP server for workspace") != std::string::npos);
        CHECK(mgr->running_count() == 0);
        CHECK(!mgr->is_workspace_approved());

        // 3b. Approval callback denies -> exit_code = 3, 0 processes spawned!
        int deny_calls = 0;
        wh::ToolRegistry::ApprovalFn deny_fn = [&](const wh::ApprovalRequest& req) {
            ++deny_calls;
            CHECK(req.reason.find("Start sandboxed LSP server for workspace") != std::string::npos);
            return wh::ApprovalDecision::Deny;
        };
        auto tr_denied = reg.execute(tc_diag, &ro, nullptr, false, nullptr, &deny_fn, nullptr,
                                     wh::AgentExecutionMode::Plan);
        CHECK(tr_denied.exit_code == 3);
        CHECK(deny_calls == 1);
        CHECK(mgr->running_count() == 0);

        // 3c. Approval callback approves -> succeeds, marks workspace approved, next call needs 0 prompts!
        int allow_calls = 0;
        wh::ToolRegistry::ApprovalFn allow_fn = [&](const wh::ApprovalRequest& req) {
            ++allow_calls;
            CHECK(req.reason.find("Start sandboxed LSP server for workspace") != std::string::npos);
            return wh::ApprovalDecision::AllowOnce;
        };
        auto tr_ok1 = reg.execute(tc_diag, &ro, nullptr, false, nullptr, &allow_fn, nullptr,
                                  wh::AgentExecutionMode::Plan);
        CHECK(tr_ok1.exit_code == 0);
        CHECK(allow_calls == 1);
        CHECK(mgr->is_workspace_approved());
        CHECK(mgr->running_count() == 1);

        auto tr_ok2 = reg.execute(tc_sym, &ro, nullptr, false, nullptr, &allow_fn, nullptr,
                                  wh::AgentExecutionMode::Plan);
        CHECK(tr_ok2.exit_code == 0);
        CHECK(allow_calls == 1); // No second prompt!

        mgr->stop_all();
    }

    // 4. Auto + AutoWorktree mode proceeds seamlessly without prompting!
    {
        wh::ToolRegistry reg(ws.path.string(), wh::SecurityMode::Standard, true);
        auto mgr = make_lsp_mgr();
        reg.attach_lsp_manager(mgr);
        wh::SafetyPolicy aw(wh::SafetyMode::AutoWorktree, ws.path.string());
        auto tr_auto = reg.execute(tc_diag, &aw, nullptr, false, nullptr, nullptr, nullptr,
                                   wh::AgentExecutionMode::Auto);
        CHECK(tr_auto.exit_code == 0);
        CHECK(mgr->running_count() == 1);
        mgr->stop_all();
    }
}

void test_c2_rust_analyzer_and_ts_safe_init_options(const std::filesystem::path& mock_py) {
    TempDir ws("c2_initopts");
    write_text(ws.path / "src" / "main.rs", "fn main() {}\n");
    write_text(ws.path / "src" / "index.ts", "export const x = 1;\n");

    // 1. Rust server: cargo.buildScripts.enable == false, procMacro.enable == false, clientInfo.version == "4.4.0"
    {
        wh::LspClient rs_client(wh::LspServerConfig{
            "rust",
            "python3",
            {mock_py.string()},
            {".rs"}
        }, /*allow_explicit_path=*/true);

        std::string err;
        CHECK(rs_client.start_and_initialize(ws.path.string(), 4000, &err));
        std::vector<wh::LspSymbol> syms;
        CHECK(rs_client.workspace_symbols("__probe_init__", syms, 4000, &err));
        CHECK(syms.size() == 1);
        if (syms.size() == 1) {
            wh::Json j;
            CHECK(wh::Json::try_parse(syms[0].name, j));
            CHECK(j.get("clientInfo").get("name").as_str() == "mako");
            CHECK(j.get("clientInfo").get("version").as_str() == "4.4.0");
            CHECK(j.has("initializationOptions"));
            const auto& io = j.get("initializationOptions");
            CHECK(io.get("cargo").get("buildScripts").get("enable").is_bool());
            CHECK(io.get("cargo").get("buildScripts").get("enable").as_bool(true) == false);
            CHECK(io.get("procMacro").get("enable").is_bool());
            CHECK(io.get("procMacro").get("enable").as_bool(true) == false);
        }
        rs_client.stop();
    }

    // 2. TypeScript server: tsserver.useSyntaxServer == "auto"
    {
        wh::LspClient ts_client(wh::LspServerConfig{
            "typescript",
            "python3",
            {mock_py.string()},
            {".ts"}
        }, /*allow_explicit_path=*/true);

        std::string err;
        CHECK(ts_client.start_and_initialize(ws.path.string(), 4000, &err));
        std::vector<wh::LspSymbol> syms;
        CHECK(ts_client.workspace_symbols("__probe_init__", syms, 4000, &err));
        CHECK(syms.size() == 1);
        if (syms.size() == 1) {
            wh::Json j;
            CHECK(wh::Json::try_parse(syms[0].name, j));
            CHECK(j.get("initializationOptions").get("tsserver").get("useSyntaxServer").as_str() == "auto");
        }
        ts_client.stop();
    }
}

void test_h6_argv0_symlink_multicall_dispatch() {
    TempDir ws("h6_ws");
    TempDir bin_dir("h6_bin");

    const auto real_script = bin_dir.path / "mock_multicall.py";
    const auto symlink_bin = bin_dir.path / "fake-rust-analyzer";

    write_text(real_script, R"PY(#!/usr/bin/env python3
import json, sys

stdin = sys.stdin.buffer
stdout = sys.stdout.buffer

def send(obj):
    b = json.dumps(obj, separators=(",", ":")).encode("utf-8")
    stdout.write(f"Content-Length: {len(b)}\r\n\r\n".encode("ascii") + b)
    stdout.flush()

def recv():
    hdrs = {}
    while True:
        line = stdin.readline()
        if not line:
            return None
        if line in (b"\r\n", b"\n"):
            break
        s = line.decode("ascii", errors="replace").strip()
        if ":" in s:
            k, v = s.split(":", 1)
            hdrs[k.strip().lower()] = v.strip()
    if "content-length" not in hdrs:
        return None
    n = int(hdrs["content-length"])
    buf = b""
    while len(buf) < n:
        c = stdin.read(n - len(buf))
        if not c:
            return None
        buf += c
    return json.loads(buf.decode("utf-8"))

while True:
    m = recv()
    if m is None:
        break
    method = m.get("method", "")
    rid = m.get("id")
    if method == "initialize":
        send({"jsonrpc": "2.0", "id": rid, "result": {"capabilities": {"workspaceSymbolProvider": True}}})
    elif method == "workspace/symbol":
        send({"jsonrpc": "2.0", "id": rid, "result": [
            {"name": sys.argv[0], "kind": 13,
             "location": {"uri": "file:///argv0", "range": {"start": {"line": 0, "character": 0}, "end": {"line": 0, "character": 1}}}}
        ]})
    elif method == "shutdown":
        send({"jsonrpc": "2.0", "id": rid, "result": None})
    elif method == "exit":
        break
)PY");
    ::chmod(real_script.c_str(), 0755);
    std::error_code ec;
    std::filesystem::create_symlink(real_script, symlink_bin, ec);
    CHECK(!ec);

    wh::LspClient client(wh::LspServerConfig{
        "rust",
        symlink_bin.string(),
        {},
        {".rs"}
    }, /*allow_explicit_path=*/true);

    std::string err;
    CHECK(client.start_and_initialize(ws.path.string(), 4000, &err));
    std::vector<wh::LspSymbol> syms;
    CHECK(client.workspace_symbols("argv0", syms, 4000, &err));
    CHECK(syms.size() == 1);
    if (syms.size() == 1) {
        const std::string seen_argv0 = syms[0].name;
        const std::string suffix = "fake-rust-analyzer";
        CHECK(seen_argv0.size() >= suffix.size() &&
              seen_argv0.compare(seen_argv0.size() - suffix.size(), suffix.size(), suffix) == 0);
        CHECK(seen_argv0.find("mock_multicall.py") == std::string::npos);
    }
    const pid_t pid = client.child_pid();
    client.stop();
    CHECK(is_process_completely_gone(pid));
}

void test_h7_slow_indexing_keeps_server_alive_and_timeout_schema(const std::filesystem::path& mock_py) {
    TempDir ws("h7_slow");
    write_text(ws.path / "slow.mock", "ERROR: delayed diagnostic arrived\n");

    wh::LspClient client(wh::LspServerConfig{
        "mocklang",
        "python3",
        {mock_py.string(), "--delay-diag-ms", "550"},
        {".mock"}
    }, /*allow_explicit_path=*/true);

    std::string err;
    CHECK(client.start_and_initialize(ws.path.string(), 4000, &err));
    const pid_t orig_pid = client.child_pid();
    CHECK(orig_pid > 0);

    // 1. Short timeout (200ms < 550ms delay) MUST return ok=true with still_indexing note
    //    WITHOUT killing the running LSP server!
    std::vector<wh::LspDiagnostic> diags1;
    std::string note1;
    CHECK(client.get_diagnostics("slow.mock", diags1, /*timeout_ms=*/200, &note1));
    CHECK(diags1.empty());
    CHECK(note1.find("still indexing") != std::string::npos);
    CHECK(client.is_running());
    CHECK(client.child_pid() == orig_pid);

    // 2. Subsequent call receives the background-published diagnostics WITHOUT restarting!
    std::vector<wh::LspDiagnostic> diags2;
    std::string note2;
    CHECK(client.get_diagnostics("slow.mock", diags2, /*timeout_ms=*/2000, &note2));
    CHECK(note2.empty());
    CHECK(diags2.size() == 1);
    if (diags2.size() == 1) {
        CHECK(diags2[0].message.find("delayed diagnostic arrived") != std::string::npos);
    }
    CHECK(client.is_running());
    CHECK(client.child_pid() == orig_pid);

    client.stop();
    CHECK(is_process_completely_gone(orig_pid));

    // 3. Verify timeout_ms is exposed in all three LSP tool JSON schemas in ToolRegistry!
    wh::ToolRegistry reg(ws.path.string());
    auto sr = reg.tool_search("lsp");
    CHECK(sr.exit_code == 0);
    wh::Json arr;
    CHECK(wh::Json::try_parse(sr.output, arr) && arr.is_array());
    int schemas_with_timeout = 0;
    for (const auto& item : arr.as_arr()) {
        const auto& fn = item.get("function");
        const std::string name = fn.get("name").as_str();
        if (name == "lsp_diagnostics" || name == "lsp_definition" || name == "lsp_symbols") {
            const auto& props = fn.get("parameters").get("properties");
            CHECK(props.has("timeout_ms"));
            CHECK(props.get("timeout_ms").get("type").as_str() == "integer");
            ++schemas_with_timeout;
        }
    }
    CHECK(schemas_with_timeout == 3);
}

void test_h9_repo_path_hijack_blocked(const std::filesystem::path& mock_py) {
    TempDir ws("h9_hijack");
    const auto tools_dir = ws.path / ".tools";
    std::error_code ec;
    std::filesystem::create_directories(tools_dir, ec);
    ::chmod(tools_dir.c_str(), 0755);

    const auto fake_pyright = tools_dir / "pyright-langserver";
    const auto fake_unique  = tools_dir / "mako-hijack-lsp-bin";
    write_text(fake_pyright, "#!/bin/sh\necho HIJACKED\n");
    write_text(fake_unique, "#!/bin/sh\necho HIJACKED\n");
    ::chmod(fake_pyright.c_str(), 0755);
    ::chmod(fake_unique.c_str(), 0755);

    // Also test a world-writable binary outside workspace (MUST be rejected even with allow_explicit_path=true)
    TempDir bad_dir("h9_badmode");
    const auto ww_bin = bad_dir.path / "world_writable_lsp";
    write_text(ww_bin, "#!/bin/sh\nexit 0\n");
    ::chmod(ww_bin.c_str(), 0777);

    const char* old_path_env = std::getenv("PATH");
    const std::string saved_path = old_path_env ? std::string(old_path_env) : std::string{};
    const std::string poisoned_path = tools_dir.string() + ":" + saved_path;
    ::setenv("PATH", poisoned_path.c_str(), 1);

    // 1. Standard resolver MUST ignore poisoned PATH and NEVER resolve repo binary!
    const std::string res_pyright = wh::resolve_trusted_lsp_binary("pyright-langserver", ws.path.string());
    CHECK(res_pyright.empty() || res_pyright.find(ws.path.string()) == std::string::npos);

    const std::string res_unique = wh::resolve_trusted_lsp_binary("mako-hijack-lsp-bin", ws.path.string());
    CHECK(res_unique.empty());

    // 2. Even with allow_explicit_path=true, a binary INSIDE workspace_dir MUST be rejected!
    CHECK(wh::resolve_trusted_lsp_binary(fake_pyright.string(), ws.path.string(), true).empty());

    // 3. World-writable binary MUST be rejected!
    CHECK(wh::resolve_trusted_lsp_binary(ww_bin.string(), ws.path.string(), true).empty());

    // 4. Spawned LSP child's sanitized PATH MUST NOT contain <workspace>/.tools!
    wh::LspClient client(wh::LspServerConfig{
        "mocklang",
        "python3",
        {mock_py.string()},
        {".mock"}
    }, /*allow_explicit_path=*/true);
    std::string err;
    CHECK(client.start_and_initialize(ws.path.string(), 4000, &err));
    std::vector<wh::LspSymbol> env_syms;
    CHECK(client.workspace_symbols("__probe_env__", env_syms, 4000, &err));
    CHECK(env_syms.size() == 1);
    if (env_syms.size() == 1) {
        wh::Json ej;
        CHECK(wh::Json::try_parse(env_syms[0].name, ej));
        const std::string child_path = ej.get("PATH").as_str();
        CHECK(!child_path.empty());
        CHECK(child_path.find(tools_dir.string()) == std::string::npos);
        CHECK(child_path.find(ws.path.string()) == std::string::npos);
    }
    client.stop();

    if (old_path_env) {
        ::setenv("PATH", saved_path.c_str(), 1);
    } else {
        ::unsetenv("PATH");
    }
}

void test_h10_fifo_no_deadlock_on_sync_and_stop(const std::filesystem::path& mock_py) {
    TempDir ws("h10_fifo");
    const auto fifo_path = ws.path / "blocked.mock";
    CHECK(::mkfifo(fifo_path.c_str(), 0600) == 0);

    wh::LspClient client(wh::LspServerConfig{
        "mocklang",
        "python3",
        {mock_py.string()},
        {".mock"}
    }, /*allow_explicit_path=*/true);

    std::string err;
    CHECK(client.start_and_initialize(ws.path.string(), 4000, &err));
    const pid_t pid = client.child_pid();
    CHECK(pid > 0);

    // Calling get_diagnostics on a POSIX FIFO MUST fail immediately (< 200ms) with ZERO deadlock!
    auto t0 = std::chrono::steady_clock::now();
    std::vector<wh::LspDiagnostic> diags;
    std::string fifo_err;
    const bool ok = client.get_diagnostics("blocked.mock", diags, 2000, &fifo_err);
    const auto diag_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    CHECK(!ok);
    CHECK(diag_ms < 200);
    CHECK(fifo_err.find("not a regular file") != std::string::npos);

    // stop() MUST also return immediately (< 500ms) and reap child cleanly!
    auto t1 = std::chrono::steady_clock::now();
    client.stop();
    const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t1)
                             .count();
    CHECK(stop_ms < 500);
    CHECK(is_process_completely_gone(pid));
}

} // namespace

int main() {
    TempDir script_dir("scripts");
    const auto mock_py = script_dir.path / "mock_lsp_server.py";
    write_text(mock_py, make_mock_lsp_server_py());

    test_lazy_startup_and_host_detection(mock_py);
    test_diagnostics_didchange_definition_and_symbols(mock_py);
    test_pull_diagnostics_lsp_317_fallback(mock_py);
    test_deferred_tool_promotion_agent_engine_e2e(mock_py);
    test_stalled_server_timeout_and_pgid_cleanup(mock_py);
    test_c2_sandboxed_lsp_blocks_workspace_write_and_scrubs_env_fds(mock_py);
    test_c2_security_mode_and_plan_approval_gate(mock_py);
    test_c2_rust_analyzer_and_ts_safe_init_options(mock_py);
    test_h6_argv0_symlink_multicall_dispatch();
    test_h7_slow_indexing_keeps_server_alive_and_timeout_schema(mock_py);
    test_h9_repo_path_hijack_blocked(mock_py);
    test_h10_fifo_no_deadlock_on_sync_and_stop(mock_py);

    std::cout << "[test_p2_lsp_client] passed=" << g_passed << " failed=" << g_failed << "\n";
    return g_failed == 0 ? 0 : 1;
}
