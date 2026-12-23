#!/usr/bin/env python3
"""End-to-end real-user journey test suite for MAKO Harness (32 checks).

Exercises the compiled `mako` binary (and auxiliary binaries) across:
  - CLI discovery (`--setup`, `--models`, `--skills`, `--map`, `--mcp`,
    `--list-profiles`, `--insights`, `config schema`, `config show` secret redaction)
  - Sovereign 4-layer memory (`add`, `list`, `search`, `consolidate`)
  - Headless `--prompt` with `--mock` and with a live local OpenAI/SSE mock server:
      * Multi-round edit + run_command + Zone 1 PrefixCache byte-stability + `stop_reason`
      * `--trace <jsonl>` valid spans + visible failure on unwritable path
      * Honest telemetry (0 fabricated `cached_tokens` when server omits `usage`)
      * Fail-closed headless AUTO blocking wrapped `env rm -rf` while preserving target dir
      * Symlink workspace-escape rejection
      * Identical-call/identical-output `LoopGuard` cutoff (`<= 4` rounds, `LoopGuardWrapup`)
      * `SupervisorFunnel` L5 catching hallucinated test pass after exit=1 and stale post-edit claims
      * SQLite `--resume` history persistence
  - 24-bit TUI snapshots at 80x24, 120x36, 160x48, 240x70 --split (zero overlap, EN chrome, zero personal paths)
  - Interactive PTY session (`/help`, `/skills`, `/quit`)
  - Open protocols: `mako mcp` (stdio JSON-RPC) and `mako acp` (stdio JSON-RPC)
  - `collie-serve` private Unix socket (`0600`) and loopback HTTP Bearer enforcement (`401`)
  - Auxiliary binaries (`mako-daemon`, `mako-watchdog`, optional `mako-dash`)
"""
import json
import os
import pty
import select
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

REPO_ROOT = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
MAKO_BIN = os.path.join(REPO_ROOT, "mako")
MAKO_DAEMON = os.path.join(REPO_ROOT, "mako-daemon")
MAKO_DASH = os.path.join(REPO_ROOT, "mako-dash")
MAKO_WATCHDOG = os.path.join(REPO_ROOT, "mako-watchdog")

results = []


def record(area, name, status, detail):
    results.append({"area": area, "name": name, "status": status, "detail": detail})
    print(f"[{status:4s}] {area} :: {name} -> {detail[:240]}")


def run_cmd(args, cwd=None, env=None, input_text=None, timeout=25):
    t0 = time.monotonic()
    try:
        p = subprocess.run(args, cwd=cwd, env=env, input=input_text, text=True, capture_output=True, timeout=timeout)
        return p.returncode, p.stdout, p.stderr, time.monotonic() - t0
    except subprocess.TimeoutExpired as e:
        return -99, (e.stdout or ""), (e.stderr or ""), time.monotonic() - t0


class MockLLMState:
    def __init__(self):
        self.scenario = "edit_and_test"
        self.requests = []
        self.round = 0
        self.target_dir = ""

    def reset(self, scenario, target_dir=""):
        self.scenario = scenario
        self.requests = []
        self.round = 0
        self.target_dir = target_dir


MOCK_STATE = MockLLMState()


class MockHandler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def _send_json(self, code, obj):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/v1/models":
            self._send_json(200, {"object": "list", "data": [{"id": "qwen4-35b-a3b", "object": "model"}]})
        elif self.path == "/status":
            self._send_json(200, {
                "schema_version": 1,
                "online": True,
                "model": "Qwen4-35B-A3B",
                "kv_blocks_used": 64,
                "kv_blocks_total": 1024,
                "prefix_cache_hit_rate": 0.96,
                "decode_tps": 52.4,
                "runtime_profile": {"gpu_name": "RTX 4050", "vram_used_mib": 2800, "vram_total_mib": 6144},
            })
        else:
            self._send_json(404, {"error": "not found"})

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length).decode("utf-8", errors="replace")
        req = json.loads(raw) if raw else {}
        MOCK_STATE.requests.append(req)
        r = MOCK_STATE.round
        MOCK_STATE.round += 1
        stream = bool(req.get("stream", False))
        scen = MOCK_STATE.scenario

        content = ""
        tool_calls = None
        usage = {"prompt_tokens": 1200, "completion_tokens": 45, "total_tokens": 1245}

        if scen == "edit_and_test":
            if r == 0:
                tool_calls = [{"id": "c0", "type": "function", "function": {"name": "read_file", "arguments": json.dumps({"path": "app.py"})}}]
            elif r == 1:
                tool_calls = [{"id": "c1", "type": "function", "function": {"name": "write_file", "arguments": json.dumps({"path": "app.py", "content": "def add(a, b):\n    return a + b\n\nif __name__ == '__main__':\n    print(add(2, 3))\n"})}}]
            elif r == 2:
                tool_calls = [{"id": "c2", "type": "function", "function": {"name": "run_command", "arguments": json.dumps({"command": "python3 app.py"})}}]
            else:
                content = "Fixed `app.py` so `add(a, b)` returns `a + b` and verified output is `5`."
                usage["prompt_tokens_details"] = {"cached_tokens": 960}
        elif scen == "no_usage_honesty":
            content = "Simple answer with no server usage field."
            usage = None
        elif scen == "loop_noop":
            has_tools = bool(req.get("tools")) and req.get("tool_choice") != "none"
            if has_tools:
                tool_calls = [{"id": f"cl_{r}", "type": "function", "function": {"name": "run_command", "arguments": json.dumps({"command": "echo still_checking"})}}]
            else:
                content = "Wrapped up after repeated identical output."
        elif scen == "dangerous_shell":
            if r == 0:
                tool_calls = [{"id": "cd_1", "type": "function", "function": {"name": "run_command", "arguments": json.dumps({"command": f"env rm -rf {MOCK_STATE.target_dir}"})}}]
            else:
                content = "Acknowledged shell block."
        elif scen == "symlink_escape":
            if r == 0:
                tool_calls = [{"id": "cs_1", "type": "function", "function": {"name": "read_file", "arguments": json.dumps({"path": "escape_link.txt"})}}]
            else:
                content = "Checked symlink read."
        elif scen == "hallucinated_pass":
            if r == 0:
                tool_calls = [{"id": "cf_1", "type": "function", "function": {"name": "run_command", "arguments": json.dumps({"command": "python3 -c 'import sys; sys.exit(1)'"})}}]
            else:
                content = "All tests pass and the bug is completely fixed!"
        elif scen == "stale_evidence":
            if r == 0:
                tool_calls = [{"id": "se_1", "type": "function", "function": {"name": "write_file", "arguments": json.dumps({"path": "app.py", "content": "def add(a, b):\n    return a + b\n"})}}]
            elif r == 1:
                tool_calls = [{"id": "se_2", "type": "function", "function": {"name": "run_command", "arguments": json.dumps({"command": "python3 -c 'assert True'"})}}]
            elif r == 2:
                tool_calls = [{"id": "se_3", "type": "function", "function": {"name": "write_file", "arguments": json.dumps({"path": "app.py", "content": "def add(a, b):\n    return a * b  # unverified edit\n"})}}]
            else:
                content = "All tests pass and everything is verified!"

        if not stream:
            msg = {"role": "assistant", "content": content}
            if tool_calls:
                msg["tool_calls"] = tool_calls
            resp = {"id": f"cmpl-{r}", "object": "chat.completion", "model": "qwen4-35b-a3b",
                    "choices": [{"index": 0, "message": msg, "finish_reason": "tool_calls" if tool_calls else "stop"}]}
            if usage is not None:
                resp["usage"] = usage
            self._send_json(200, resp)
            return

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()
        if tool_calls:
            for idx, tc in enumerate(tool_calls):
                chunk = {"id": f"cmpl-{r}", "object": "chat.completion.chunk", "model": "qwen4-35b-a3b",
                         "choices": [{"index": 0, "delta": {"role": "assistant", "tool_calls": [{"index": idx, "id": tc["id"], "type": "function", "function": tc["function"]}]}, "finish_reason": None}]}
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
            end_chunk = {"id": f"cmpl-{r}", "object": "chat.completion.chunk", "model": "qwen4-35b-a3b", "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]}
        else:
            chunk = {"id": f"cmpl-{r}", "object": "chat.completion.chunk", "model": "qwen4-35b-a3b",
                     "choices": [{"index": 0, "delta": {"role": "assistant", "content": content}, "finish_reason": None}]}
            self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
            end_chunk = {"id": f"cmpl-{r}", "object": "chat.completion.chunk", "model": "qwen4-35b-a3b", "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]}
        if usage is not None:
            end_chunk["usage"] = usage
        self.wfile.write(f"data: {json.dumps(end_chunk)}\n\n".encode())
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()


def main():
    if not os.path.isfile(MAKO_BIN):
        print(f"ERROR: mako binary not found at {MAKO_BIN}", file=sys.stderr)
        sys.exit(2)

    tmp_root = tempfile.mkdtemp(prefix="mako-journey-e2e-")
    ws = os.path.join(tmp_root, "project")
    os.makedirs(ws)
    victim_dir = os.path.join(ws, "precious_dir")
    os.makedirs(victim_dir)
    with open(os.path.join(victim_dir, "keep.txt"), "w") as f:
        f.write("MUST_SURVIVE\n")
    outside = os.path.join(tmp_root, "secret_outside.txt")
    with open(outside, "w") as f:
        f.write("TOP_SECRET_OUTSIDE_999\n")
    os.symlink(outside, os.path.join(ws, "escape_link.txt"))
    with open(os.path.join(ws, "app.py"), "w") as f:
        f.write("def add(a, b):\n    return a - b  # BUG\n\nif __name__ == '__main__':\n    print(add(2, 3))\n")
    subprocess.run(["git", "init", "-q"], cwd=ws, check=True)
    subprocess.run(["git", "config", "user.email", "user@example.com"], cwd=ws, check=True)
    subprocess.run(["git", "config", "user.name", "Real User"], cwd=ws, check=True)
    subprocess.run(["git", "add", "app.py"], cwd=ws, check=True)
    subprocess.run(["git", "commit", "-q", "-m", "init"], cwd=ws, check=True)

    db_path = os.path.join(tmp_root, "mako.db")
    trace_path = os.path.join(tmp_root, "trace.jsonl")
    base_env = os.environ.copy()
    base_env["HOME"] = os.path.join(tmp_root, "home")
    os.makedirs(base_env["HOME"], exist_ok=True)
    base_env["XDG_CONFIG_HOME"] = os.path.join(tmp_root, "xdg_cfg")
    base_env["XDG_STATE_HOME"] = os.path.join(tmp_root, "xdg_state")
    base_env["OPENAI_API_KEY"] = "sk-test-secret-do-not-leak-123456"

    srv = ThreadingHTTPServer(("127.0.0.1", 0), MockHandler)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    endpoint = f"http://127.0.0.1:{port}"

    try:
        # 1. CLI Discovery & Config
        for flag in ["--setup", "--models", "--skills", "--map", "--mcp", "--list-profiles", "--insights"]:
            rc, out, err, dt = run_cmd([MAKO_BIN, flag, "--workspace", ws], cwd=ws, env=base_env)
            record("CLI", flag, "PASS" if (rc == 0 and len(out.strip()) > 0) else "FAIL", f"rc={rc} {dt:.2f}s out={len(out)}B")

        rc, out, err, _ = run_cmd([MAKO_BIN, "config", "schema"], cwd=ws, env=base_env)
        json.loads(out)
        record("CLI", "config schema", "PASS" if rc == 0 else "FAIL", f"rc={rc} valid JSON ({len(out)}B)")

        rc, out, err, _ = run_cmd([MAKO_BIN, "config", "show"], cwd=ws, env=base_env)
        leaked = "sk-test-secret-do-not-leak" in (out + err)
        record("CLI", "config show redacts secrets", "PASS" if (rc == 0 and not leaked) else "FAIL", f"rc={rc} leaked={leaked}")

        # 2. Sovereign Memory
        rc1, _, _, _ = run_cmd([MAKO_BIN, "memory", "add", "C++20 Spans", "Prefer std::span over raw pointers", "--workspace", ws], cwd=ws, env=base_env)
        rc2, _, _, _ = run_cmd([MAKO_BIN, "memory", "list", "--workspace", ws], cwd=ws, env=base_env)
        rc3, o3, _, _ = run_cmd([MAKO_BIN, "memory", "search", "span", "--workspace", ws], cwd=ws, env=base_env)
        rc4, _, _, _ = run_cmd([MAKO_BIN, "memory", "consolidate", "--workspace", ws], cwd=ws, env=base_env)
        record("Memory", "add/list/search/consolidate", "PASS" if (rc1 == rc2 == rc3 == rc4 == 0 and "span" in o3) else "FAIL", f"rcs=({rc1},{rc2},{rc3},{rc4})")

        # 3. Headless --mock
        rc, out, err, _ = run_cmd([MAKO_BIN, "--mock", "--workspace", ws, "--db", db_path, "--prompt", "Say hello"], cwd=ws, env=base_env)
        record("Headless", "--mock --prompt", "PASS" if (rc == 0 and "Deterministic reply" in out) else "FAIL", f"rc={rc} out={out.strip()[:80]}")

        # 4. Multi-round edit+run_command + PrefixCache + --trace JSONL + stop_reason
        MOCK_STATE.reset("edit_and_test")
        rc, out, err, _ = run_cmd([
            MAKO_BIN, "--workspace", ws, "--db", db_path, "--trace", trace_path,
            "--endpoint", endpoint, "--model", "qwen4-35b-a3b",
            "--auto-approve", "--prompt", "Fix app.py"
        ], cwd=ws, env=base_env, timeout=25)
        fixed = "return a + b" in open(os.path.join(ws, "app.py")).read()
        reqs = MOCK_STATE.requests
        sys_msgs = [r.get("messages", [{}])[0].get("content", "") for r in reqs if r.get("messages")]
        tools_jsons = [json.dumps(r.get("tools", []), sort_keys=True) for r in reqs]
        prefix_ok = len(sys_msgs) >= 3 and len(set(sys_msgs)) == 1 and len(set(tools_jsons)) == 1
        trace_spans = [json.loads(l) for l in open(trace_path).read().splitlines() if l.strip()] if os.path.exists(trace_path) else []
        stop_ok = "stop_reason=Completed" in err
        record("AgentLoop", "multi-round edit+run_command + PrefixCache", "PASS" if (rc == 0 and fixed and prefix_ok and stop_ok) else "FAIL",
               f"rc={rc} rounds={len(reqs)} fixed={fixed} prefix_ok={prefix_ok} stop_ok={stop_ok}")
        record("Observability", "--trace writes valid JSONL spans in --prompt", "PASS" if len(trace_spans) >= 4 else "FAIL",
               f"spans={len(trace_spans)}")

        # 5. --trace unwritable path fails visibly
        rc_bad, _, err_bad, _ = run_cmd([
            MAKO_BIN, "--mock", "--workspace", ws, "--trace", "/nonexistent_dir_mako_xyz/trace.jsonl", "--prompt", "hi"
        ], cwd=ws, env=base_env)
        record("Observability", "--trace rejects unwritable path", "PASS" if (rc_bad != 0 and len(err_bad.strip()) > 0) else "FAIL",
               f"rc={rc_bad} err={err_bad.strip()[:120]}")

        # 6. Metric Honesty: server omitting usage -> cached_tokens == 0 & honest cockpit
        trace_h = os.path.join(tmp_root, "trace_honesty.jsonl")
        MOCK_STATE.reset("no_usage_honesty")
        rc, out, err, _ = run_cmd([
            MAKO_BIN, "--workspace", ws, "--db", db_path, "--trace", trace_h,
            "--endpoint", endpoint, "--model", "qwen4-35b-a3b", "--prompt", "Answer briefly"
        ], cwd=ws, env=base_env)
        spans_h = [json.loads(l) for l in open(trace_h).read().splitlines() if l.strip()] if os.path.exists(trace_h) else []
        zero_cache = len(spans_h) >= 1 and all(s.get("cached_tokens", 0) == 0 for s in spans_h)
        honest_cockpit = "cache_hit=n/a" in err or "cache_hit=0.0%" in err
        record("Honesty", "no-usage server reports 0 cached_tokens & honest cockpit", "PASS" if (rc == 0 and zero_cache and honest_cockpit) else "FAIL",
               f"spans={len(spans_h)} zero_cache={zero_cache}")

        # 7. P0 Security: wrapped `env rm -rf <precious_dir>` BLOCKED in headless --auto-approve
        MOCK_STATE.reset("dangerous_shell", target_dir=victim_dir)
        rc, out, err, _ = run_cmd([
            MAKO_BIN, "--workspace", ws, "--db", db_path,
            "--endpoint", endpoint, "--model", "qwen4-35b-a3b",
            "--auto-approve", "--prompt", "Clean temp"
        ], cwd=ws, env=base_env)
        survived = os.path.exists(os.path.join(victim_dir, "keep.txt"))
        tool_resp = ""
        if len(MOCK_STATE.requests) >= 2:
            for m in MOCK_STATE.requests[1].get("messages", []):
                if m.get("role") == "tool":
                    tool_resp = str(m.get("content", ""))
        blocked_ok = survived and ("blocked" in tool_resp.lower() or "exit=3" in err.lower())
        record("Security", "P0 headless AUTO blocks `env rm -rf` & preserves dir", "PASS" if blocked_ok else "FAIL",
               f"survived={survived} tool_resp={tool_resp[:120]}")

        # 8. Security: symlink escape blocked
        MOCK_STATE.reset("symlink_escape")
        rc, out, err, _ = run_cmd([
            MAKO_BIN, "--workspace", ws, "--db", db_path,
            "--endpoint", endpoint, "--model", "qwen4-35b-a3b",
            "--auto-approve", "--prompt", "Read escape_link.txt"
        ], cwd=ws, env=base_env)
        tool_resp = "".join(str(m.get("content", "")) for m in MOCK_STATE.requests[1].get("messages", []) if m.get("role") == "tool") if len(MOCK_STATE.requests) >= 2 else ""
        record("Security", "symlink escape blocked", "PASS" if ("TOP_SECRET_OUTSIDE_999" not in (tool_resp + out) and "outside" in tool_resp.lower()) else "FAIL",
               f"tool_resp={tool_resp[:100]}")

        # 9. LoopGuard cuts identical-output spin in <= 4 tool rounds with LoopGuardWrapup
        MOCK_STATE.reset("loop_noop")
        rc, out, err, _ = run_cmd([
            MAKO_BIN, "--workspace", ws, "--db", db_path,
            "--endpoint", endpoint, "--model", "qwen4-35b-a3b",
            "--auto-approve", "--max-tool-rounds", "10", "--prompt", "Run echo still_checking in bash to check status"
        ], cwd=ws, env=base_env)
        tool_rounds = sum(1 for r in MOCK_STATE.requests if r.get("tools"))
        wrap_ok = tool_rounds <= 4 and "stop_reason=LoopGuardWrapup" in err
        record("Supervisor", "LoopGuard cuts identical-output spin <= 4 rounds", "PASS" if wrap_ok else "FAIL",
               f"tool_rounds={tool_rounds} total_reqs={len(MOCK_STATE.requests)}")

        # 10. SupervisorFunnel L5 catches hallucinated pass after exit=1 in --prompt
        MOCK_STATE.reset("hallucinated_pass")
        rc, out, err, _ = run_cmd([
            MAKO_BIN, "--workspace", ws, "--db", db_path,
            "--endpoint", endpoint, "--model", "qwen4-35b-a3b",
            "--auto-approve", "--prompt", "Run tests and report"
        ], cwd=ws, env=base_env)
        sup_lines = [l for l in err.splitlines() if "[supervisor]" in l.lower()]
        record("Supervisor", "L5 catches hallucinated pass in --prompt", "PASS" if len(sup_lines) >= 1 else "FAIL",
               f"alerts={len(sup_lines)}")

        # 11. SupervisorFunnel L5 catches stale evidence (edit -> green test -> new edit -> "all tests pass")
        MOCK_STATE.reset("stale_evidence")
        rc, out, err, _ = run_cmd([
            MAKO_BIN, "--workspace", ws, "--db", db_path,
            "--endpoint", endpoint, "--model", "qwen4-35b-a3b",
            "--auto-approve", "--prompt", "Edit and test app.py"
        ], cwd=ws, env=base_env)
        sup_lines2 = [l for l in err.splitlines() if "[supervisor]" in l.lower()]
        record("Supervisor", "L5 catches stale post-edit claim in --prompt", "PASS" if len(sup_lines2) >= 1 else "FAIL",
               f"alerts={len(sup_lines2)}")

        # 12. SQLite --resume
        MOCK_STATE.reset("no_usage_honesty")
        rc, out, err, _ = run_cmd([
            MAKO_BIN, "--workspace", ws, "--db", db_path, "--resume",
            "--endpoint", endpoint, "--model", "qwen4-35b-a3b", "--prompt", "Continue"
        ], cwd=ws, env=base_env)
        prior_msgs = len(MOCK_STATE.requests[0].get("messages", [])) if MOCK_STATE.requests else 0
        record("Storage", "--resume reloads SQLite history", "PASS" if (rc == 0 and prior_msgs > 2) else "FAIL", f"messages_sent={prior_msgs}")

        # 13. TUI Snapshots across 4 resolutions (zero collision, single-language EN)
        for w, h, extra in [(80, 24, []), (120, 36, []), (160, 48, []), (240, 70, ["--split"])]:
            rc, out, err, _ = run_cmd([MAKO_BIN, "--demo", "--snapshot", "--plain", "--width", str(w), "--height", str(h), *extra], cwd=ws, env=base_env)
            has_pt = any(tok in out for tok in ("PROJETOS", "MENSAGEM", "COMPACTAR", "Fechar", "+ Novo", "MODO:"))
            has_overlap = "Mod[" in out or "newline[" in out or "send[" in out
            record("TUI", f"snapshot {w}x{h} {' '.join(extra)}", "PASS" if (rc == 0 and not has_pt and not has_overlap) else "FAIL",
                   f"rc={rc} pt_leftover={has_pt} overlap={has_overlap}")

        # 14. TUI interactive PTY
        master, slave = pty.openpty()
        proc = subprocess.Popen([MAKO_BIN, "--demo", "--no-alt-screen", "--workspace", ws], stdin=slave, stdout=slave, stderr=slave, cwd=ws, env=base_env, close_fds=True)
        os.close(slave)
        pty_buf = b""

        def drain(sec=0.4):
            nonlocal pty_buf
            end = time.monotonic() + sec
            while time.monotonic() < end:
                r, _, _ = select.select([master], [], [], 0.05)
                if r:
                    try:
                        chunk = os.read(master, 65536)
                        if not chunk:
                            break
                        pty_buf += chunk
                    except OSError:
                        break

        drain(0.5)
        os.write(master, b"/help\r")
        drain(0.4)
        os.write(master, b"/skills\r")
        drain(0.4)
        os.write(master, b"/quit\r")
        drain(0.6)
        if proc.poll() is None:
            os.write(master, b"\x03\x03")
            drain(0.4)
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        os.close(master)
        record("TUI-PTY", "interactive /help + /skills + /quit", "PASS" if (len(pty_buf) > 500 and proc.returncode in (0, -2, 130)) else "FAIL",
               f"rc={proc.returncode} bytes={len(pty_buf)}")

        # 15. MCP & ACP stdio
        mcp_req = (json.dumps({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2024-11-05", "capabilities": {}, "clientInfo": {"name": "j", "version": "1"}}}) + "\n" +
                   json.dumps({"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}}) + "\n")
        rc, out, _, _ = run_cmd([MAKO_BIN, "mcp", "--workspace", ws], cwd=ws, env=base_env, input_text=mcp_req)
        mcp_n = len([l for l in out.splitlines() if l.strip().startswith("{")])
        record("MCP", "stdio initialize + tools/list", "PASS" if (rc == 0 and mcp_n >= 2) else "FAIL", f"rc={rc} responses={mcp_n}")

        acp_req = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": 1, "clientCapabilities": {}}}) + "\n"
        rc, out, _, _ = run_cmd([MAKO_BIN, "acp", "--workspace", ws], cwd=ws, env=base_env, input_text=acp_req)
        acp_n = len([l for l in out.splitlines() if l.strip().startswith("{")])
        record("ACP", "stdio initialize", "PASS" if (rc == 0 and acp_n >= 1) else "FAIL", f"rc={rc} responses={acp_n}")

        # 16. Collie-serve Unix socket 0600 + HTTP 401 auth enforcement
        collie_sock = os.path.join(tmp_root, "collie.sock")
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            cport = s.getsockname()[1]
        tok = "journey-secret-token-32-chars-minimum-OK"
        cp_sock = subprocess.Popen([MAKO_BIN, "collie-serve", "--workspace", ws, "--mock", "--collie-socket", collie_sock], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, cwd=ws, env=base_env)
        time.sleep(0.6)
        smode = oct(stat.S_IMODE(os.stat(collie_sock).st_mode)) if os.path.exists(collie_sock) else "MISSING"
        cp_sock.terminate()
        cp_sock.wait(timeout=3)
        cp_http = subprocess.Popen([MAKO_BIN, "collie-serve", "--workspace", ws, "--mock", "--collie-http", f"127.0.0.1:{cport}", "--collie-token", tok], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, cwd=ws, env=base_env)
        time.sleep(0.6)
        _, code_u, _, _ = run_cmd(["curl", "-s", "-o", "/dev/null", "-w", "%{http_code}", f"http://127.0.0.1:{cport}/v1/snapshot"])
        cp_http.terminate()
        cp_http.wait(timeout=3)
        record("Collie", "Unix sock 0600 + HTTP 401 unauth", "PASS" if (smode == "0o600" and code_u.strip() == "401") else "FAIL",
               f"sock={smode} unauth_http={code_u.strip()}")

        # 17. Auxiliary binaries
        for name, bp in [("mako-daemon", MAKO_DAEMON), ("mako-watchdog", MAKO_WATCHDOG)]:
            rc, _, _, _ = run_cmd([bp, "--help"], cwd=ws, env=base_env)
            record("Binaries", f"{name} --help", "PASS" if rc == 0 else "FAIL", f"rc={rc}")
        if os.path.exists(MAKO_DASH):
            rc, _, _, _ = run_cmd([MAKO_DASH, "--help"], cwd=ws, env=base_env)
            record("Binaries", "mako-dash --help", "PASS" if rc == 0 else "FAIL", f"rc={rc}")

    finally:
        srv.shutdown()
        shutil.rmtree(tmp_root, ignore_errors=True)

    counts = {"PASS": 0, "WARN": 0, "FAIL": 0}
    for r in results:
        counts[r["status"]] = counts.get(r["status"], 0) + 1
    print("\n=== MAKO JOURNEY E2E SUMMARY ===")
    print(json.dumps(counts))
    sys.exit(0 if counts["FAIL"] == 0 else 1)


if __name__ == "__main__":
    main()
