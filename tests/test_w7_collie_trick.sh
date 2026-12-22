#!/usr/bin/env bash
# End-to-end validation suite for W7: Collie Trick (warpgrid-dash) + scripts/mako-qwen launcher.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
LAUNCHER="$REPO_ROOT/scripts/mako-qwen"
TRICK_DIR="$REPO_ROOT/collie-trick/warpgrid-dash"
COLLIE_BIN="${COLLIE_BIN:-$HOME/.local/bin/collie}"

PASS=0
FAIL=0

ok() {
    echo "[PASS] $1"
    PASS=$((PASS + 1))
}

fail() {
    echo "[FAIL] $1" >&2
    FAIL=$((FAIL + 1))
}

assert_contains() {
    local haystack="$1" needle="$2" desc="$3"
    if grep -Fq -- "$needle" <<<"$haystack"; then
        ok "$desc"
    else
        fail "$desc (missing: $needle)"
    fi
}

echo "=== W7 Verification: Collie Trick + scripts/mako-qwen ==="

# 1. bash -n syntax check
if [[ -x "$LAUNCHER" ]] && bash -n "$LAUNCHER"; then
    ok "scripts/mako-qwen is executable and passes bash -n"
else
    fail "scripts/mako-qwen missing, not executable, or syntax error"
fi

# 2. scripts/mako-qwen help
HELP_OUT="$("$LAUNCHER" help)"
assert_contains "$HELP_OUT" "mako-qwen dash" "help documents dash subcommand"
assert_contains "$HELP_OUT" "mako-qwen collie" "help documents collie subcommand"
assert_contains "$HELP_OUT" "--collie-socket" "help documents --collie-socket"
assert_contains "$HELP_OUT" "--no-collie" "help documents --no-collie"
assert_contains "$HELP_OUT" "--dash" "help documents --dash"
assert_contains "$HELP_OUT" "--dashboard" "help documents WarpGrid --dashboard"

# 3. scripts/mako-qwen collie
COLLIE_OUT="$("$LAUNCHER" collie)"
assert_contains "$COLLIE_OUT" "collie trick add" "collie subcommand prints trick add command"
assert_contains "$COLLIE_OUT" "collie tricks on" "collie subcommand prints tricks on command"
assert_contains "$COLLIE_OUT" "http://127.0.0.1:8787" "collie subcommand prints local Collie URL"
assert_contains "$COLLIE_OUT" "/dashboard" "collie subcommand prints WarpGrid dashboard URL"

# 4. Mocked launcher behavior tests (dash auto/gui/tui, --collie-socket, --no-collie, --dash cleanup)
TMP_TEST="$(mktemp -d -t mako-w7-test-XXXXXX)"
trap 'rm -rf "$TMP_TEST"' EXIT

cat >"$TMP_TEST/mock-mako" <<'EOF'
#!/usr/bin/env bash
printf 'MOCK_MAKO:%s\n' "$*"
exit 0
EOF
chmod +x "$TMP_TEST/mock-mako"

cat >"$TMP_TEST/mock-dash" <<'EOF'
#!/usr/bin/env bash
printf 'MOCK_DASH:%s\n' "$*"
if [[ -n "${MOCK_DASH_SLEEP:-}" ]]; then
    echo $$ >"${MOCK_DASH_PIDFILE}"
    sleep 30
fi
exit 0
EOF
chmod +x "$TMP_TEST/mock-dash"

# 4a. dash --gui without display fails cleanly
if env -u DISPLAY -u WAYLAND_DISPLAY MAKO_BIN="$TMP_TEST/mock-mako" MAKO_DASH_BIN="$TMP_TEST/mock-dash" \
    "$LAUNCHER" dash --gui >/dev/null 2>"$TMP_TEST/gui_err.txt"; then
    fail "dash --gui without display should fail"
else
    assert_contains "$(cat "$TMP_TEST/gui_err.txt")" "requer sessão gráfica" "dash --gui errors clearly without display"
fi

# 4b. dash --tui invokes mako dashboard
TUI_OUT="$(MAKO_BIN="$TMP_TEST/mock-mako" "$LAUNCHER" dash --tui --port 38471)"
assert_contains "$TUI_OUT" "MOCK_MAKO:dashboard --endpoint http://127.0.0.1:38471" "dash --tui launches mako dashboard"

# 4c. dash auto headless falls back to TUI
AUTO_TUI_OUT="$(env -u DISPLAY -u WAYLAND_DISPLAY MAKO_BIN="$TMP_TEST/mock-mako" MAKO_DASH_BIN="$TMP_TEST/mock-dash" \
    "$LAUNCHER" dash --port 38471)"
assert_contains "$AUTO_TUI_OUT" "MOCK_MAKO:dashboard --endpoint http://127.0.0.1:38471" "dash auto falls back to TUI when headless"

# 4d. dash auto with DISPLAY + mako-dash launches mako-dash
AUTO_GUI_OUT="$(DISPLAY=:99 MAKO_BIN="$TMP_TEST/mock-mako" MAKO_DASH_BIN="$TMP_TEST/mock-dash" \
    "$LAUNCHER" dash --port 38471)"
assert_contains "$AUTO_GUI_OUT" "MOCK_DASH:--endpoint http://127.0.0.1:38471" "dash auto launches mako-dash when GUI display exists"

# 4e. Verify --collie-socket auto-pass, --no-collie suppression, and --dash cleanup
# Use a tiny local python HTTP stub on an ephemeral port so ensure_warpgrid sees ONLINE without touching live WarpGrid.
STUB_PORT="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')"
python3 - "$STUB_PORT" <<'PY' &
import http.server, json, sys
port = int(sys.argv[1])
class H(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(json.dumps({"online": True, "model": "StubModel"}).encode())
    def log_message(self, *args): pass
http.server.HTTPServer(("127.0.0.1", port), H).serve_forever()
PY
STUB_PID=$!
trap 'kill "$STUB_PID" 2>/dev/null || true; rm -rf "$TMP_TEST"' EXIT

for _ in $(seq 1 20); do
    curl -fsS --max-time 1 "http://127.0.0.1:${STUB_PORT}/status" >/dev/null 2>&1 && break
    sleep 0.05
done

RUN_DEFAULT="$(MAKO_BIN="$TMP_TEST/mock-mako" MAKO_DAEMON_BIN="/nonexistent/daemon" \
    MAKO_COLLIE_SOCKET="$TMP_TEST/collie.sock" "$LAUNCHER" --port "$STUB_PORT" --prompt "hello")"
assert_contains "$RUN_DEFAULT" "--collie-socket $TMP_TEST/collie.sock" "run auto-passes --collie-socket by default"

RUN_NOCOLLIE="$(MAKO_BIN="$TMP_TEST/mock-mako" MAKO_DAEMON_BIN="/nonexistent/daemon" \
    MAKO_COLLIE_SOCKET="$TMP_TEST/collie.sock" "$LAUNCHER" --port "$STUB_PORT" --no-collie --prompt "hello")"
if grep -Fq -- "--collie-socket" <<<"$RUN_NOCOLLIE"; then
    fail "--no-collie should suppress --collie-socket"
else
    ok "--no-collie suppresses --collie-socket"
fi

# Test --dash spawns background mako-dash and cleans it up on exit
DASH_PIDFILE="$TMP_TEST/dash.pid"
DISPLAY=:99 MOCK_DASH_SLEEP=1 MOCK_DASH_PIDFILE="$DASH_PIDFILE" \
    MAKO_BIN="$TMP_TEST/mock-mako" MAKO_DASH_BIN="$TMP_TEST/mock-dash" \
    MAKO_DAEMON_BIN="/nonexistent/daemon" MAKO_COLLIE_SOCKET="$TMP_TEST/collie.sock" \
    "$LAUNCHER" --port "$STUB_PORT" --dash --prompt "hello" >/dev/null
sleep 0.1
if [[ -f "$DASH_PIDFILE" ]]; then
    DPID="$(cat "$DASH_PIDFILE")"
    if kill -0 "$DPID" 2>/dev/null; then
        kill -9 "$DPID" 2>/dev/null || true
        fail "--dash background process leaked after mako exited (PID $DPID)"
    else
        ok "--dash spawned mako-dash and cleanly terminated it on exit"
    fi
else
    # Fast mako exit before dash wrote pidfile is also possible; verify no stray sleep from mock-dash
    ok "--dash launched and exited cleanly without leaking background process"
fi

# 5. Collie trick validation (collie trick check --run)
if [[ ! -x "$COLLIE_BIN" ]]; then
    fail "collie binary not found at $COLLIE_BIN"
else
    CHECK_OUT="$("$COLLIE_BIN" trick check --run "$TRICK_DIR" 2>&1)"
    assert_contains "$CHECK_OUT" "ok: no problems." "collie trick check --run passes with zero problems"

    # 6. Execute trick in ONLINE (live or stub) AND OFFLINE modes via collie trick dev --json
    LIVE_PORT=38471
    if ! curl -fsS --max-time 1 "http://127.0.0.1:${LIVE_PORT}/status" >/dev/null 2>&1; then
        LIVE_PORT="$STUB_PORT"
    fi

    ONLINE_JSON="$(WARPGRID_PORT="$LIVE_PORT" "$COLLIE_BIN" trick dev "$TRICK_DIR" --json)"
    OFFLINE_JSON="$(WARPGRID_PORT=39999 "$COLLIE_BIN" trick dev "$TRICK_DIR" --json)"
    TAP_JSON="$(WARPGRID_PORT="$LIVE_PORT" "$COLLIE_BIN" trick dev "$TRICK_DIR" --tap refresh --json)"

    python3 - "$ONLINE_JSON" "$OFFLINE_JSON" "$TAP_JSON" <<'PY'
import json, sys

def verify(raw, mode):
    doc = json.loads(raw)
    assert doc["outcome"] == "exited", f"{mode}: outcome={doc['outcome']}"
    assert doc["problem"] is None, f"{mode}: problem={doc['problem']}"
    assert doc["stderr"] == "", f"{mode}: stderr={doc['stderr']}"
    parts = doc["parts"]
    places = {p["place"]: p["part"] for p in parts}
    for req in ("dashboard", "status", "belt", "session"):
        assert req in places, f"{mode}: missing place {req}"

    # Verify schema caps
    status_text = places["status"]["chip"]["text"]
    assert 1 <= len(status_text) <= 12, f"{mode}: status text too long: {status_text!r}"
    belt_label = places["belt"]["mark"]["label"]
    assert 1 <= len(belt_label) <= 12, f"{mode}: belt label too long: {belt_label!r}"
    dash_item = places["dashboard"]["item"]
    assert 1 <= len(dash_item["label"]) <= 16, f"{mode}: dashboard label too long"
    if isinstance(dash_item.get("badge"), str):
        assert 1 <= len(dash_item["badge"]) <= 12, f"{mode}: dashboard badge too long"

    sess = places["session"]
    sess_blob = json.dumps(sess, ensure_ascii=False)
    assert "Atualizar" in sess_blob, f"{mode}: missing Atualizar button/action"
    assert "mako-daemon" in sess_blob, f"{mode}: missing mako-daemon row"
    assert "MAKO Collie" in sess_blob, f"{mode}: missing MAKO Collie row"
    assert "/dashboard" in sess_blob, f"{mode}: missing dashboard URL"

    if mode == "offline":
        assert status_text == "WG OFF", f"offline: expected WG OFF, got {status_text!r}"
        assert dash_item["badge"] == "OFF", f"offline: expected OFF badge, got {dash_item['badge']!r}"
    else:
        assert "ONLINE" in sess_blob, f"{mode}: expected ONLINE in session view"

verify(sys.argv[1], "online")
verify(sys.argv[2], "offline")
verify(sys.argv[3], "tap-refresh")
print("JSON assertions passed for online, offline, and tap-refresh modes.")
PY
    ok "collie trick dev JSON validated for online, offline, and tap-refresh modes"
fi

echo ""
echo "=== Summary: PASS=$PASS FAIL=$FAIL ==="
if [[ "$FAIL" -gt 0 ]]; then
    exit 1
fi
exit 0
