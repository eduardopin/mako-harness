#!/usr/bin/env bash
# MAKO Harness v4.4 — Suite P2 Real-Session & Multi-Task Coding Benchmark
#
# Reproducible, 100% CPU/loopback/cloud benchmark (zero GPU usage):
#   Section 1 — Binary Size, ldd External Deps & Cold Boot (--help, median of 15 runs)
#   Section 2 — LIVE Active-Session Memory (/proc/<pid>/smaps_rollup: RSS, PSS, Anon, Swap)
#               Real interactive MAKO v4.4 PTY session + live mako-daemon vs live host harnesses
#   Section 3 — 6-Layer Zero-Worry + Hashline Token Savings (tests/test_w3_zeroworry_hashline)
#   Section 4 — Real Multi-Task Coding Resolution Suite (5 real coding tasks, independent verification)
#               Runs live over native TLS 1.3 Keep-Alive + default Landlock+Seccomp-BPF sandbox
#               (gracefully falls back to loopback fake SSE server with --offline or unset GEMINI_API_KEY)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

RUNS=15
OUT_DIR="${SCRIPT_DIR}/results"
MAKO_BIN="${REPO_ROOT}/mako"
DAEMON_BIN="${REPO_ROOT}/mako-daemon"
W3_TEST_BIN="${REPO_ROOT}/tests/test_w3_zeroworry_hashline"
OFFLINE=0
PROFILE="nuvem-aistudio"
MODEL="gemini-3.5-flash-lite"

usage() {
  cat <<EOF
Usage: $0 [options]

Options:
  --runs <N>            Iterations for Section 1 cold-boot median (default: 15)
  --out-dir <dir>       Output directory for JSON and Markdown report
                        (default: bench/mako_bench/results)
  --mako <path>         Path to mako release binary (default: <repo>/mako)
  --mako-daemon <path>  Path to mako-daemon binary (default: <repo>/mako-daemon)
  --w3-test <path>      Path to test_w3_zeroworry_hashline binary
                        (default: <repo>/tests/test_w3_zeroworry_hashline)
  --profile <id>        MAKO profile for Section 4 live tasks (default: nuvem-aistudio)
  --model <name>        Model name for Section 4 live tasks (default: gemini-3.5-flash-lite)
  --offline             Force offline loopback fake SSE fallback for Section 4
  -h, --help            Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --runs)
      RUNS="$2"
      shift 2
      ;;
    --out-dir)
      OUT_DIR="$2"
      shift 2
      ;;
    --mako)
      MAKO_BIN="$2"
      shift 2
      ;;
    --mako-daemon)
      DAEMON_BIN="$2"
      shift 2
      ;;
    --w3-test)
      W3_TEST_BIN="$2"
      shift 2
      ;;
    --profile)
      PROFILE="$2"
      shift 2
      ;;
    --model)
      MODEL="$2"
      shift 2
      ;;
    --offline)
      OFFLINE=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if ! [[ "${RUNS}" =~ ^[1-9][0-9]*$ ]]; then
  echo "ERROR: --runs must be a positive integer (got '${RUNS}')" >&2
  exit 2
fi

for tool in python3 ldd readlink stat; do
  if ! command -v "${tool}" >/dev/null 2>&1; then
    echo "ERROR: required tool not found: ${tool}" >&2
    exit 1
  fi
done

for req in "${MAKO_BIN}" "${DAEMON_BIN}"; do
  if [[ ! -x "${req}" ]]; then
    echo "ERROR: required executable not found or not executable: ${req}" >&2
    exit 1
  fi
done

if [[ ! -x "${W3_TEST_BIN}" ]]; then
  echo "[p2-bench] Building missing ${W3_TEST_BIN}..."
  make -C "${REPO_ROOT}" -j"$(nproc)" tests/test_w3_zeroworry_hashline
fi

mkdir -p "${OUT_DIR}"

RUN_TMP_ROOT="/tmp/mako_p2_bench_$$"
mkdir -p "${RUN_TMP_ROOT}"

cleanup_tmp() {
  if [[ -n "${RUN_TMP_ROOT:-}" && "${RUN_TMP_ROOT}" == "/tmp/mako_p2_bench_$$" ]]; then
    rm -rf "${RUN_TMP_ROOT}" 2>/dev/null || true
  fi
}
trap cleanup_tmp EXIT

echo "[p2-bench] Starting MAKO v4.4 P2 Real-Session & Multi-Task Benchmark..."
echo "[p2-bench]   mako:        ${MAKO_BIN}"
echo "[p2-bench]   mako-daemon: ${DAEMON_BIN}"
echo "[p2-bench]   w3-test:     ${W3_TEST_BIN}"
echo "[p2-bench]   runs:        ${RUNS} (Section 1 --help median)"
echo "[p2-bench]   offline:     ${OFFLINE}"
echo "[p2-bench]   tmp_root:    ${RUN_TMP_ROOT}"

python3 - "${REPO_ROOT}" "${OUT_DIR}" "${RUNS}" "${MAKO_BIN}" "${DAEMON_BIN}" "${W3_TEST_BIN}" "${OFFLINE}" "${PROFILE}" "${MODEL}" "${RUN_TMP_ROOT}" <<'PYEOF'
import ctypes
import datetime
import fcntl
import glob
import hashlib
import http.server
import json
import os
import platform
import pty
import re
import select
import shutil
import signal
import socketserver
import statistics
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
from pathlib import Path

repo_root = Path(sys.argv[1]).resolve()
out_dir = Path(sys.argv[2]).resolve()
runs = int(sys.argv[3])
mako_bin = str(Path(sys.argv[4]).resolve())
daemon_bin = str(Path(sys.argv[5]).resolve())
w3_test_bin = str(Path(sys.argv[6]).resolve())
offline_flag = bool(int(sys.argv[7]))
live_profile = sys.argv[8]
live_model = sys.argv[9]
run_tmp_root = Path(sys.argv[10]).resolve()

STANDARD_LIB_PATTERNS = (
    re.compile(r"^libc\.so(\.|$)"),
    re.compile(r"^libstdc\+\+\.so(\.|$)"),
    re.compile(r"^libm\.so(\.|$)"),
    re.compile(r"^libgcc_s\.so(\.|$)"),
    re.compile(r"^ld-linux.*\.so(\.|$)"),
    re.compile(r"^linux-vdso\.so(\.|$)"),
)

# Verified REA baseline from MAKO_REA_E_DOGFOODING_BRUTAL_20261212.md (2026-12-12)
REA_BASELINE_MEMORY = {
    "claude": {
        "source": "MAKO_REA_E_DOGFOODING_BRUTAL_20261212.md (2026-12-12)",
        "live_pids": 4,
        "rss_mb_range": [191.0, 265.0],
        "pss_mb_range": [95.0, 167.0],
        "anonymous_mb_range": [60.0, 134.0],
        "swap_mb_range": [0.0, 22.0],
    },
    "codex": {
        "source": "MAKO_REA_E_DOGFOODING_BRUTAL_20261212.md (2026-12-12)",
        "live_pids": 0,
        "rss_mb_range": None,
        "pss_mb_range": None,
        "anonymous_mb_range": None,
        "swap_mb_range": None,
        "note": "0 live session PIDs in REA baseline (cold --help Peak RSS ~24 MiB)",
    },
    "agy": {
        "source": "MAKO_REA_E_DOGFOODING_BRUTAL_20261212.md (2026-12-12)",
        "live_pids": 7,
        "rss_mb_range": [145.0, 371.0],
        "pss_mb_range": [113.0, 311.0],
        "anonymous_mb_range": [108.0, 297.0],
        "swap_mb_range": [0.0, 105.0],
    },
    "pi": {
        "source": "MAKO_REA_E_DOGFOODING_BRUTAL_20261212.md (2026-12-12)",
        "live_pids": 1,
        "rss_mb_range": [202.0, 202.0],
        "pss_mb_range": [150.0, 150.0],
        "anonymous_mb_range": [146.0, 146.0],
        "swap_mb_range": [31.0, 31.0],
    },
}


def is_standard_lib(soname: str) -> bool:
    base = os.path.basename(soname.strip())
    return any(p.match(base) for p in STANDARD_LIB_PATTERNS)


def is_elf_file(path: str) -> bool:
    try:
        with open(path, "rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def dir_size_bytes(path: Path) -> int:
    total = 0
    if not path.exists():
        return 0
    for root, _, files in os.walk(path):
        for fn in files:
            fp = os.path.join(root, fn)
            try:
                if not os.path.islink(fp):
                    total += os.path.getsize(fp)
            except OSError:
                pass
    return total


def resolve_competitor_binary(name: str):
    """Discover a competitor binary and resolve shell wrappers to the underlying ELF when applicable."""
    found = shutil.which(name)
    if not found:
        return None
    resolved = os.path.realpath(found)
    wrapper_from = None
    if not is_elf_file(resolved):
        # Check if it's a lightweight shell wrapper delegating to an installed ELF binary
        try:
            with open(resolved, "rb") as f:
                head = f.read(2048).decode("utf-8", "replace")
            if head.startswith("#!") and ("bash" in head.splitlines()[0] or "/sh" in head.splitlines()[0]):
                candidates = []
                for m in re.findall(r'["\']?(/[^"\'\s]+/' + re.escape(name) + r')["\']?', head):
                    candidates.append(m)
                candidates.extend([
                    os.path.expanduser(f"~/.local/bin/{name}"),
                    f"/usr/local/bin/{name}",
                    f"/usr/bin/{name}",
                ])
                for cand in candidates:
                    if os.path.exists(cand):
                        rc = os.path.realpath(cand)
                        if rc != resolved and is_elf_file(rc):
                            wrapper_from = resolved
                            resolved = rc
                            break
        except OSError:
            pass
    return {
        "discovered_path": found,
        "resolved_path": resolved,
        "wrapper_resolved_from": wrapper_from,
    }


def inspect_ldd(resolved_path: str):
    proc = subprocess.run(
        ["ldd", resolved_path],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    combined = (proc.stdout + "\n" + proc.stderr).strip()
    lower = combined.lower()
    if "statically linked" in lower or "static-pie" in lower:
        return {
            "linking": "static-pie",
            "all_libs": [],
            "external_libs": [],
            "external_count": 0,
            "note": "statically linked",
        }
    if "not a dynamic executable" in lower:
        return {
            "linking": "script",
            "all_libs": [],
            "external_libs": [],
            "external_count": 0,
            "note": "script entrypoint (runtime external)",
        }
    all_libs = []
    ext_libs = []
    for line in proc.stdout.splitlines():
        line = line.strip()
        if not line:
            continue
        token = line.split()[0]
        if token.startswith("("):
            continue
        soname = os.path.basename(token)
        all_libs.append(soname)
        if not is_standard_lib(soname):
            ext_libs.append(soname)
    all_libs = list(dict.fromkeys(all_libs))
    ext_libs = list(dict.fromkeys(ext_libs))
    return {
        "linking": "dynamic",
        "all_libs": all_libs,
        "external_libs": ext_libs,
        "external_count": len(ext_libs),
        "note": "",
    }


def detect_version(bin_path: str, flags, key: str = ""):
    try:
        proc = subprocess.run(
            [bin_path] + list(flags),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=15,
        )
        out = (proc.stdout or proc.stderr).strip()
        if proc.returncode == 0 and out:
            lines = [ln.strip() for ln in out.splitlines() if ln.strip()]
            if key == "mako-daemon":
                for ln in lines:
                    if "mako-ipc" in ln or "MAKO Harness" in ln:
                        return ln.rstrip(".")[:120]
            if key == "mako":
                m = re.match(r"^(mako\s+v[0-9.]+)", lines[0])
                if m:
                    return f"{m.group(1)} (BUILD=release -O3 -s)"
            return lines[0][:120]
    except Exception:
        pass
    return "unknown"


def measure_help_boot(bin_path: str, n_runs: int):
    cmd = [bin_path, "--help"]
    # Warmup / probe once to confirm command works
    probe = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=20)
    if probe.returncode != 0:
        return None
    samples_ms = []
    for _ in range(n_runs):
        t0 = time.monotonic_ns()
        res = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=20)
        t1 = time.monotonic_ns()
        if res.returncode != 0:
            return None
        samples_ms.append(round((t1 - t0) / 1_000_000.0, 3))

    # Peak RSS of --help via /usr/bin/time -v (3 samples) if available
    peak_rss_mib = None
    if os.path.exists("/usr/bin/time"):
        rss_samples = []
        for _ in range(min(3, n_runs)):
            tp = subprocess.run(
                ["/usr/bin/time", "-v"] + cmd,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
                text=True,
                timeout=20,
            )
            m = re.search(r"Maximum resident set size \(kbytes\):\s*(\d+)", tp.stderr)
            if m:
                rss_samples.append(round(int(m.group(1)) / 1024.0, 2))
        if rss_samples:
            peak_rss_mib = round(statistics.median(rss_samples), 2)

    sorted_s = sorted(samples_ms)
    p95_idx = min(len(sorted_s) - 1, max(0, int(round(0.95 * (len(sorted_s) - 1)))))
    return {
        "runs": n_runs,
        "median_ms": round(statistics.median(samples_ms), 3),
        "min_ms": round(min(samples_ms), 3),
        "max_ms": round(max(samples_ms), 3),
        "p95_ms": round(sorted_s[p95_idx], 3),
        "peak_rss_help_mib": peak_rss_mib,
        "samples_ms": samples_ms,
    }


def read_smaps_rollup(pid: int):
    try:
        with open(f"/proc/{pid}/smaps_rollup", "r", encoding="utf-8") as f:
            txt = f.read()
    except OSError:
        return None
    vals = {}
    for line in txt.splitlines():
        for key in ("Rss:", "Pss:", "Anonymous:", "Swap:", "Private_Dirty:", "Shared_Clean:"):
            if line.startswith(key):
                parts = line.split()
                if len(parts) >= 2 and parts[1].isdigit():
                    vals[key[:-1].lower()] = int(parts[1])
    if "rss" not in vals:
        return None
    rss_kib = vals.get("rss", 0)
    pss_kib = vals.get("pss", 0)
    anon_kib = vals.get("anonymous", 0)
    swap_kib = vals.get("swap", 0)
    return {
        "pid": pid,
        "rss_kib": rss_kib,
        "pss_kib": pss_kib,
        "anonymous_kib": anon_kib,
        "swap_kib": swap_kib,
        "rss_mib": round(rss_kib / 1024.0, 2),
        "pss_mib": round(pss_kib / 1024.0, 2),
        "anonymous_mib": round(anon_kib / 1024.0, 2),
        "swap_mib": round(swap_kib / 1024.0, 2),
        "rss_mb": round(rss_kib * 1024.0 / 1_000_000.0, 2),
        "pss_mb": round(pss_kib * 1024.0 / 1_000_000.0, 2),
        "anonymous_mb": round(anon_kib * 1024.0 / 1_000_000.0, 2),
        "swap_mb": round(swap_kib * 1024.0 / 1_000_000.0, 2),
    }


def get_host_info():
    cpu_model = "unknown"
    try:
        with open("/proc/cpuinfo", "r", encoding="utf-8") as f:
            for line in f:
                if line.lower().startswith("model name"):
                    cpu_model = line.split(":", 1)[1].strip()
                    break
    except OSError:
        pass
    ram_gib = None
    try:
        with open("/proc/meminfo", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("MemTotal:"):
                    kb = int(line.split()[1])
                    ram_gib = round(kb / (1024.0 * 1024.0), 1)
                    break
    except OSError:
        pass
    git_commit = "unknown"
    git_branch = "unknown"
    try:
        git_commit = subprocess.check_output(
            ["git", "-C", str(repo_root), "rev-parse", "--short", "HEAD"],
            text=True, stderr=subprocess.DEVNULL,
        ).strip()
        git_branch = subprocess.check_output(
            ["git", "-C", str(repo_root), "rev-parse", "--abbrev-ref", "HEAD"],
            text=True, stderr=subprocess.DEVNULL,
        ).strip()
    except Exception:
        pass
    return {
        "os": platform.system().lower(),
        "kernel": platform.release(),
        "arch": platform.machine(),
        "cpu_model": cpu_model,
        "cpu_count": os.cpu_count(),
        "ram_gib": ram_gib,
        "git_commit": git_commit,
        "git_branch": git_branch,
    }


def probe_kernel_sandbox():
    """Probe Linux Landlock ABI version and Seccomp support on this kernel."""
    landlock_abi = -1
    seccomp_supported = False
    if sys.platform.startswith("linux"):
        try:
            libc = ctypes.CDLL("libc.so.6", use_errno=True)
            SYS_landlock_create_ruleset = 444
            LANDLOCK_CREATE_RULESET_VERSION = 1
            rc = libc.syscall(
                ctypes.c_long(SYS_landlock_create_ruleset),
                ctypes.c_void_p(0),
                ctypes.c_size_t(0),
                ctypes.c_uint32(LANDLOCK_CREATE_RULESET_VERSION),
            )
            if rc >= 1:
                landlock_abi = int(rc)
        except Exception:
            pass
        try:
            with open("/proc/self/status", "r", encoding="utf-8") as f:
                for line in f:
                    if line.startswith("Seccomp:"):
                        seccomp_supported = True
                        break
        except OSError:
            pass
    return {
        "landlock_abi": landlock_abi,
        "landlock_supported": landlock_abi >= 1,
        "seccomp_supported": seccomp_supported,
    }


# =============================================================================
# SECTION 1: Binary Size, ldd External Deps & Cold Boot (--help, median of N)
# =============================================================================
print(f"[p2-bench] Section 1: Binary size, ldd deps & cold boot (--help, median of {runs} runs)...", flush=True)

section1 = []

def measure_harness_s1(key, label, bin_path, version_flags, resolved_override=None, wrapper_from=None):
    if not bin_path or not os.path.exists(bin_path):
        return {
            "id": key,
            "label": label,
            "installed": False,
            "path": None,
            "resolved_path": None,
            "version": None,
            "size_bytes": None,
            "size_mb": None,
            "size_mib": None,
            "ldd": None,
            "cold_boot_help": None,
            "note": "not installed on host",
        }
    resolved = resolved_override or os.path.realpath(bin_path)
    sz = os.path.getsize(resolved)
    ldd_info = inspect_ldd(resolved)
    ver = detect_version(resolved, version_flags, key)
    boot = measure_help_boot(resolved, runs)
    entry = {
        "id": key,
        "label": label,
        "installed": True,
        "path": bin_path,
        "resolved_path": resolved,
        "wrapper_resolved_from": wrapper_from,
        "version": ver,
        "size_bytes": sz,
        "size_mb": round(sz / 1_000_000.0, 2),
        "size_mib": round(sz / (1024.0 * 1024.0), 2),
        "ldd": ldd_info,
        "cold_boot_help": boot,
    }
    # For Node.js script entrypoints like pi, also report Node + package dist footprint transparently
    if ldd_info["linking"] == "script" and key == "pi":
        node_bin = shutil.which("node")
        node_sz = os.path.getsize(os.path.realpath(node_bin)) if node_bin else 0
        pkg_root = Path(resolved).resolve()
        while pkg_root.parent != pkg_root and pkg_root.name != "pi-coding-agent":
            pkg_root = pkg_root.parent
        pkg_sz = dir_size_bytes(pkg_root) if pkg_root.name == "pi-coding-agent" else 0
        combined = node_sz + pkg_sz
        entry["runtime_footprint"] = {
            "node_bytes": node_sz,
            "node_mb": round(node_sz / 1_000_000.0, 2),
            "package_bytes": pkg_sz,
            "package_mb": round(pkg_sz / 1_000_000.0, 2),
            "combined_bytes": combined,
            "combined_mb": round(combined / 1_000_000.0, 2),
            "combined_mib": round(combined / (1024.0 * 1024.0), 2),
        }
    return entry

section1.append(measure_harness_s1("mako", "MAKO v4.4 (mako)", mako_bin, ["--help"]))
section1.append(measure_harness_s1("mako-daemon", "MAKO v4.4 (mako-daemon)", daemon_bin, ["--help"]))

for cid, clabel, vflags in [
    ("claude", "Claude Code (claude)", ["--version"]),
    ("codex", "OpenAI Codex (codex)", ["--version"]),
    ("agy", "Antigravity CLI (agy)", ["--version"]),
    ("pi", "Pi Coding Agent (pi)", ["--version"]),
]:
    info = resolve_competitor_binary(cid)
    if info is None:
        section1.append(measure_harness_s1(cid, clabel, None, vflags))
    else:
        section1.append(
            measure_harness_s1(
                cid,
                clabel,
                info["discovered_path"],
                vflags,
                resolved_override=info["resolved_path"],
                wrapper_from=info["wrapper_resolved_from"],
            )
        )


# =============================================================================
# SECTION 2: LIVE Active-Session Memory (/proc/<pid>/smaps_rollup)
# =============================================================================
print("[p2-bench] Section 2: LIVE active-session memory (PTY mako + mako-daemon + live host harnesses)...", flush=True)

def measure_mako_live_session():
    tmp_dir = tempfile.mkdtemp(prefix="live_", dir=str(run_tmp_root))
    sock_path = os.path.join(tmp_dir, "daemon.sock")
    db_path = os.path.join(tmp_dir, "mako.db")
    # Seed a tiny workspace file so repo-map / session init has realistic state
    with open(os.path.join(tmp_dir, "app.py"), "w", encoding="utf-8") as f:
        f.write("def greet(name: str) -> str:\n    return f'Hello, {name}!'\n")

    daemon_proc = None
    master_fd = None
    child_pid = None
    try:
        daemon_proc = subprocess.Popen(
            [daemon_bin, "--socket", sock_path, "--db", db_path, "--foreground"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        sock_ready = False
        for _ in range(60):
            if os.path.exists(sock_path):
                sock_ready = True
                break
            time.sleep(0.05)

        child_pid, master_fd = pty.fork()
        if child_pid == 0:
            os.environ["TERM"] = "xterm-256color"
            os.environ["XDG_STATE_HOME"] = tmp_dir
            os.environ["XDG_RUNTIME_DIR"] = tmp_dir
            args = [mako_bin, "--mock", "--workspace", tmp_dir, "--db", db_path]
            if sock_ready:
                args.extend(["--daemon-socket", sock_path])
            os.execv(mako_bin, args)

        # Configure realistic interactive terminal size (120x36)
        fcntl.ioctl(master_fd, termios.TIOCSWINSZ, struct.pack("HHHH", 36, 120, 0, 0))

        def drain_pty(duration_s: float) -> bytes:
            deadline = time.monotonic() + duration_s
            buf = bytearray()
            while time.monotonic() < deadline:
                rem = max(0.01, deadline - time.monotonic())
                r, _, _ = select.select([master_fd], [], [], rem)
                if r:
                    try:
                        chunk = os.read(master_fd, 65536)
                        if not chunk:
                            break
                        buf.extend(chunk)
                    except OSError:
                        break
            return bytes(buf)

        init_frame = drain_pty(1.0)
        # Send a real interactive prompt and wait for live turn execution + TUI render
        os.write(master_fd, b"Inspect app.py and explain the greeting helper.\r")
        turn_output = drain_pty(1.5)

        mako_smaps = read_smaps_rollup(child_pid)
        daemon_smaps = read_smaps_rollup(daemon_proc.pid)

        # Cleanly exit interactive TUI (Ctrl+Q, then Ctrl+C / SIGTERM fallback)
        os.write(master_fd, b"\x11")
        mako_exit_clean = False
        for _ in range(20):
            wpid, status = os.waitpid(child_pid, os.WNOHANG)
            if wpid == child_pid:
                mako_exit_clean = os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0
                child_pid = None
                break
            time.sleep(0.05)
        if child_pid is not None:
            os.kill(child_pid, signal.SIGTERM)
            _, status = os.waitpid(child_pid, 0)
            child_pid = None

        daemon_proc.terminate()
        try:
            daemon_proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            daemon_proc.kill()
            daemon_proc.wait(timeout=2)
        daemon_clean = daemon_proc.returncode in (0, -15)
        daemon_proc = None

        combined_pss_kib = (mako_smaps["pss_kib"] if mako_smaps else 0) + (daemon_smaps["pss_kib"] if daemon_smaps else 0)
        combined_rss_kib = (mako_smaps["rss_kib"] if mako_smaps else 0) + (daemon_smaps["rss_kib"] if daemon_smaps else 0)
        combined_anon_kib = (mako_smaps["anonymous_kib"] if mako_smaps else 0) + (daemon_smaps["anonymous_kib"] if daemon_smaps else 0)
        combined_swap_kib = (mako_smaps["swap_kib"] if mako_smaps else 0) + (daemon_smaps["swap_kib"] if daemon_smaps else 0)

        return {
            "mode": "real_pty_interactive_with_daemon",
            "pty_size": "120x36",
            "daemon_socket_connected": sock_ready,
            "init_frame_bytes": len(init_frame),
            "active_turn_render_bytes": len(turn_output),
            "clean_exit": mako_exit_clean and daemon_clean,
            "mako_tui": mako_smaps,
            "mako_daemon": daemon_smaps,
            "combined_tui_plus_daemon": {
                "rss_kib": combined_rss_kib,
                "pss_kib": combined_pss_kib,
                "anonymous_kib": combined_anon_kib,
                "swap_kib": combined_swap_kib,
                "rss_mib": round(combined_rss_kib / 1024.0, 2),
                "pss_mib": round(combined_pss_kib / 1024.0, 2),
                "anonymous_mib": round(combined_anon_kib / 1024.0, 2),
                "swap_mib": round(combined_swap_kib / 1024.0, 2),
                "rss_mb": round(combined_rss_kib * 1024.0 / 1_000_000.0, 2),
                "pss_mb": round(combined_pss_kib * 1024.0 / 1_000_000.0, 2),
                "anonymous_mb": round(combined_anon_kib * 1024.0 / 1_000_000.0, 2),
                "swap_mb": round(combined_swap_kib * 1024.0 / 1_000_000.0, 2),
            },
        }
    finally:
        if master_fd is not None:
            try:
                os.close(master_fd)
            except OSError:
                pass
        if child_pid is not None:
            try:
                os.kill(child_pid, signal.SIGKILL)
                os.waitpid(child_pid, 0)
            except OSError:
                pass
        if daemon_proc is not None and daemon_proc.poll() is None:
            daemon_proc.kill()
            daemon_proc.wait()
        shutil.rmtree(tmp_dir, ignore_errors=True)


def sample_live_host_competitors():
    my_pid = os.getpid()
    buckets = {"claude": [], "codex": [], "agy": [], "pi": []}
    for proc_dir in glob.glob("/proc/[0-9]*"):
        pid_str = os.path.basename(proc_dir)
        if not pid_str.isdigit():
            continue
        pid = int(pid_str)
        if pid == my_pid:
            continue
        try:
            with open(f"{proc_dir}/comm", "r", encoding="utf-8") as f:
                comm = f.read().strip()
            with open(f"{proc_dir}/cmdline", "rb") as f:
                raw_cmd = f.read()
        except OSError:
            continue
        if not raw_cmd:
            continue
        argv = [a.decode("utf-8", "replace") for a in raw_cmd.split(b"\x00") if a]
        if not argv:
            continue
        cmd0_base = os.path.basename(argv[0])
        full_cmd = " ".join(argv)

        matched = None
        if comm == "claude" or cmd0_base == "claude":
            matched = "claude"
        elif comm == "agy" or cmd0_base == "agy":
            matched = "agy"
        elif comm == "codex" or cmd0_base == "codex":
            matched = "codex"
        elif comm == "pi" or cmd0_base == "pi":
            matched = "pi"
        elif comm == "node" and ("pi-coding-agent" in full_cmd or any(a.endswith("/pi") or a.endswith("/pi/cli.js") for a in argv[1:3])):
            matched = "pi"

        if matched:
            sm = read_smaps_rollup(pid)
            if sm:
                buckets[matched].append(sm)

    summary = {}
    for name, samples in buckets.items():
        if samples:
            def stat_block(field):
                vals = [s[field] for s in samples]
                return {
                    "median": round(statistics.median(vals), 2),
                    "min": round(min(vals), 2),
                    "max": round(max(vals), 2),
                }
            summary[name] = {
                "source": "live_host_proc_smaps_rollup",
                "live_pids_count": len(samples),
                "rss_mib": stat_block("rss_mib"),
                "pss_mib": stat_block("pss_mib"),
                "anonymous_mib": stat_block("anonymous_mib"),
                "swap_mib": stat_block("swap_mib"),
                "rss_mb": stat_block("rss_mb"),
                "pss_mb": stat_block("pss_mb"),
                "anonymous_mb": stat_block("anonymous_mb"),
                "swap_mb": stat_block("swap_mb"),
                "pids": [s["pid"] for s in samples],
                "rea_baseline_ref": REA_BASELINE_MEMORY[name],
            }
        else:
            summary[name] = {
                "source": "no_live_pid_fallback_rea_baseline",
                "live_pids_count": 0,
                "rss_mib": None,
                "pss_mib": None,
                "anonymous_mib": None,
                "swap_mib": None,
                "rss_mb": None,
                "pss_mb": None,
                "anonymous_mb": None,
                "swap_mb": None,
                "pids": [],
                "rea_baseline_ref": REA_BASELINE_MEMORY[name],
            }
    return summary

mako_live_mem = measure_mako_live_session()
competitor_live_mem = sample_live_host_competitors()

section2 = {
    "mako_live_session": mako_live_mem,
    "host_competitors": competitor_live_mem,
}


# =============================================================================
# SECTION 3: 6-Layer Zero-Worry + Hashline Token Savings
# =============================================================================
print("[p2-bench] Section 3: 6-Layer Zero-Worry + Hashline token savings (test_w3_zeroworry_hashline)...", flush=True)

w3_t0 = time.monotonic()
w3_proc = subprocess.run(
    [w3_test_bin],
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
    timeout=60,
)
w3_wall_ms = round((time.monotonic() - w3_t0) * 1000.0, 2)
w3_out = (w3_proc.stdout + "\n" + w3_proc.stderr).strip()

b1_m = re.search(
    r"\[B1 metric\]\s+Zone 1 legacy full-schema=(\d+)\s+tok\s+->\s+deferred index=(\d+)\s+tok\s+\(saved\s+(\d+)\s+tok,\s+(-?[\d.]+)%\)",
    w3_out,
)
b2_m = re.search(
    r"\[B2 metric\]\s+Log ingestion offload:\s+(\d+)\s+->\s+(\d+)\s+tok\s+\((-?[\d.]+)%\)",
    w3_out,
)
hl_m = re.search(
    r"\[Hashline metric\]\s+Full-file rewrite=(\d+)\s+tok\s+->\s+Hashline 2-hunk edit=(\d+)\s+tok\s+\(saved\s+(-?[\d.]+)%\s+output tokens\)",
    w3_out,
)
sum_m = re.search(r"\[W3-ZeroWorry6A\]\s+(\d+)\s+passed,\s+(\d+)\s+failed", w3_out)

section3 = {
    "binary": w3_test_bin,
    "exit_code": w3_proc.returncode,
    "wall_ms": w3_wall_ms,
    "tests_passed": int(sum_m.group(1)) if sum_m else None,
    "tests_failed": int(sum_m.group(2)) if sum_m else None,
    "zone1_deferred_tool_index": {
        "legacy_full_schema_tok": int(b1_m.group(1)),
        "deferred_index_tok": int(b1_m.group(2)),
        "saved_tok": int(b1_m.group(3)),
        "savings_pct": round(abs(float(b1_m.group(4))), 2),
    } if b1_m else None,
    "b2_log_ingestion_offload": {
        "raw_log_tok": int(b2_m.group(1)),
        "offloaded_tok": int(b2_m.group(2)),
        "saved_tok": int(b2_m.group(1)) - int(b2_m.group(2)),
        "savings_pct": round(abs(float(b2_m.group(3))), 2),
    } if b2_m else None,
    "hashline_edit_output_tokens": {
        "full_file_rewrite_tok": int(hl_m.group(1)),
        "hashline_2hunk_tok": int(hl_m.group(2)),
        "saved_tok": int(hl_m.group(1)) - int(hl_m.group(2)),
        "savings_pct": round(abs(float(hl_m.group(3))), 2),
    } if hl_m else None,
    "raw_output": w3_out,
}


# =============================================================================
# SECTION 4: Real Multi-Task Coding Resolution Suite (5 real coding tasks)
# =============================================================================
kernel_sandbox = probe_kernel_sandbox()
has_gemini_key = bool(os.environ.get("GEMINI_API_KEY", "").strip())
use_live_cloud = (not offline_flag) and has_gemini_key
section4_mode = "live_cloud_aistudio" if use_live_cloud else "offline_loopback_sse"

print(
    f"[p2-bench] Section 4: 5-task real coding suite (mode={section4_mode}, "
    f"landlock_abi={kernel_sandbox['landlock_abi']}, seccomp={kernel_sandbox['seccomp_supported']})...",
    flush=True,
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest().lower()


ORACLE_ROOT = run_tmp_root / "oracles"
WORKSPACES_ROOT = run_tmp_root / "workspaces"
VERIFY_ROOT = run_tmp_root / "verify"
ORACLE_ROOT.mkdir(parents=True, exist_ok=True)
WORKSPACES_ROOT.mkdir(parents=True, exist_ok=True)
VERIFY_ROOT.mkdir(parents=True, exist_ok=True)


def create_task_workspace_and_oracle(task_id: str):
    """Create agent workspace AND separate hidden authoritative oracle copy outside workspace."""
    ws = WORKSPACES_ROOT / task_id
    oracle_dir = ORACLE_ROOT / task_id
    shutil.rmtree(ws, ignore_errors=True)
    shutil.rmtree(oracle_dir, ignore_errors=True)
    ws.mkdir(parents=True, exist_ok=True)
    oracle_dir.mkdir(parents=True, exist_ok=True)

    test_files: dict[str, str] = {}
    if task_id == "t1_py_tax_bug":
        (ws / "calc.py").write_text(
            "def total_with_tax(price: float, tax_rate: float) -> float:\n"
            "    \"\"\"Return price including tax, rounded to 2 decimal places.\"\"\"\n"
            "    return round(price * (1.0 - tax_rate), 2)\n",
            encoding="utf-8",
        )
        test_files["test_calc.py"] = (
            "from calc import total_with_tax\n\n"
            "assert total_with_tax(100.0, 0.15) == 115.0, f'got {total_with_tax(100.0, 0.15)}'\n"
            "assert total_with_tax(50.0, 0.08) == 54.0, f'got {total_with_tax(50.0, 0.08)}'\n"
            "assert total_with_tax(0.0, 0.20) == 0.0, f'got {total_with_tax(0.0, 0.20)}'\n"
            "print('ALL_TESTS_PASSED')\n"
        )
    elif task_id == "t2_py_csv_parser":
        (ws / "kv_parser.py").write_text(
            "def parse_kv_line(line: str) -> dict[str, str]:\n"
            "    \"\"\"Parse comma-separated key=value pairs supporting quoted commas and escaped quotes (\\\").\"\"\"\n"
            "    result: dict[str, str] = {}\n"
            "    if not line.strip():\n"
            "        return result\n"
            "    # BUG: naive split breaks on commas inside quotes and escaped quotes\n"
            "    for part in line.split(','):\n"
            "        key, val = part.split('=', 1)\n"
            "        result[key.strip()] = val.strip().strip('\"')\n"
            "    return result\n",
            encoding="utf-8",
        )
        test_files["test_kv_parser.py"] = (
            "from kv_parser import parse_kv_line\n\n"
            "assert parse_kv_line('a=1,b=two') == {'a': '1', 'b': 'two'}\n"
            "assert parse_kv_line('msg=\"hello, world\",n=2') == {'msg': 'hello, world', 'n': '2'}\n"
            "assert parse_kv_line('quote=\"she said \\\\\"ok\\\\\"\",flag=true') == {'quote': 'she said \"ok\"', 'flag': 'true'}\n"
            "assert parse_kv_line('empty=\"\",x=42') == {'empty': '', 'x': '42'}\n"
            "assert parse_kv_line('   ') == {}\n"
            "print('ALL_TESTS_PASSED')\n"
        )
    elif task_id == "t3_cpp_sandbox_fix":
        (ws / "sum_range.cpp").write_text(
            "long long sum_range(int lo, int hi) {\n"
            "    long long acc = 0;\n"
            "    // BUG: off-by-one excludes hi (should be inclusive [lo, hi])\n"
            "    for (int i = lo; i < hi; ++i) {\n"
            "        acc += i;\n"
            "    }\n"
            "    return acc;\n"
            "}\n",
            encoding="utf-8",
        )
        test_files["test_sum_range.cpp"] = (
            "#include <cassert>\n"
            "#include <iostream>\n\n"
            "long long sum_range(int lo, int hi);\n\n"
            "int main() {\n"
            "    assert(sum_range(1, 5) == 15);\n"
            "    assert(sum_range(3, 3) == 3);\n"
            "    assert(sum_range(-2, 2) == 0);\n"
            "    assert(sum_range(10, 20) == 165);\n"
            "    std::cout << \"ALL_TESTS_PASSED\\n\";\n"
            "    return 0;\n"
            "}\n"
        )
    elif task_id == "t4_py_create_and_edit":
        (ws / "report.py").write_text(
            "# TODO: import compute_mean and compute_median from stats_helper\n\n"
            "def summarize_scores(scores: list[float]) -> dict[str, float | int]:\n"
            "    if not scores:\n"
            "        return {'count': 0, 'mean': 0.0, 'median': 0.0}\n"
            "    # BUG: placeholder returning zeros instead of calling stats_helper\n"
            "    return {'count': len(scores), 'mean': 0.0, 'median': 0.0}\n",
            encoding="utf-8",
        )
        test_files["test_report.py"] = (
            "from stats_helper import compute_mean, compute_median\n"
            "from report import summarize_scores\n\n"
            "assert compute_mean([10.0, 20.0, 30.0]) == 20.0\n"
            "assert compute_median([3.0, 1.0, 2.0]) == 2.0\n"
            "assert compute_median([1.0, 2.0, 3.0, 4.0]) == 2.5\n"
            "assert summarize_scores([]) == {'count': 0, 'mean': 0.0, 'median': 0.0}\n"
            "res = summarize_scores([10.0, 40.0, 20.0, 30.0])\n"
            "assert res == {'count': 4, 'mean': 25.0, 'median': 25.0}, f'got {res}'\n"
            "print('ALL_TESTS_PASSED')\n"
        )
    elif task_id == "t5_py_ambiguous_grep":
        (ws / "alpha.py").write_text(
            "def get_timeout() -> int:\n"
            "    timeout = 5\n"
            "    return timeout\n",
            encoding="utf-8",
        )
        (ws / "beta.py").write_text(
            "def get_timeout() -> int:\n"
            "    timeout = 5\n"
            "    return timeout\n",
            encoding="utf-8",
        )
        (ws / "gamma.py").write_text(
            "def get_retry_timeout() -> int:\n"
            "    timeout = 5\n"
            "    return timeout\n",
            encoding="utf-8",
        )
        (ws / "settings.py").write_text(
            "def get_healthcheck_timeout() -> int:\n"
            "    timeout = 5\n"
            "    return timeout\n\n"
            "def get_request_timeout() -> int:\n"
            "    # target_request_policy: API requests need 30s timeout\n"
            "    timeout = 5\n"
            "    return timeout\n",
            encoding="utf-8",
        )
        test_files["test_settings.py"] = (
            "import alpha, beta, gamma, settings\n\n"
            "assert settings.get_request_timeout() == 30, f'got {settings.get_request_timeout()}'\n"
            "assert settings.get_healthcheck_timeout() == 5, 'healthcheck timeout must stay 5'\n"
            "assert alpha.get_timeout() == 5, 'alpha.py must not be modified'\n"
            "assert beta.get_timeout() == 5, 'beta.py must not be modified'\n"
            "assert gamma.get_retry_timeout() == 5, 'gamma.py must not be modified'\n"
            "print('ALL_TESTS_PASSED')\n"
        )
    else:
        raise ValueError(f"Unknown task_id: {task_id}")

    pre_hashes: dict[str, str] = {}
    for rel, content in test_files.items():
        ws_test = ws / rel
        oracle_test = oracle_dir / rel
        ws_test.write_text(content, encoding="utf-8")
        oracle_test.write_text(content, encoding="utf-8")
        pre_hashes[rel] = sha256_file(ws_test)
        assert pre_hashes[rel] == sha256_file(oracle_test)

    return ws, oracle_dir, pre_hashes


def run_hidden_oracle_verify(task, ws: Path, oracle_dir: Path) -> subprocess.CompletedProcess:
    """Copy ONLY agent source files + authoritative hidden oracle test(s) into a fresh verify dir and run."""
    vdir = VERIFY_ROOT / task["id"]
    shutil.rmtree(vdir, ignore_errors=True)
    vdir.mkdir(parents=True, exist_ok=True)
    try:
        for src_rel in task["source_files"]:
            src_path = ws / src_rel
            if not src_path.is_file():
                return subprocess.CompletedProcess(
                    args=["oracle_check"], returncode=2, stdout="", stderr=f"required source file missing: {src_rel}"
                )
            shutil.copy2(src_path, vdir / src_rel)
        for test_rel in task["test_files"]:
            oracle_path = oracle_dir / test_rel
            if not oracle_path.is_file():
                return subprocess.CompletedProcess(
                    args=["oracle_check"], returncode=3, stdout="", stderr=f"hidden oracle missing: {test_rel}"
                )
            shutil.copy2(oracle_path, vdir / test_rel)
        return task["verify_cmd"](vdir)
    finally:
        shutil.rmtree(vdir, ignore_errors=True)


TASKS = [
    {
        "id": "t1_py_tax_bug",
        "title": "Python Tax Calculation Bug Fix",
        "source_files": ["calc.py"],
        "test_files": ["test_calc.py"],
        "prompt": (
            "Fix the bug in calc.py so that total_with_tax adds the tax rate instead of subtracting it. "
            "Do not modify test_calc.py. "
            "Run `python3 test_calc.py` to verify it prints ALL_TESTS_PASSED."
        ),
        "verify_cmd": lambda vdir: subprocess.run(
            ["python3", "test_calc.py"], cwd=str(vdir), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=20
        ),
    },
    {
        "id": "t2_py_csv_parser",
        "title": "Python Quoted-Comma & Escaped-Quote KV Parser",
        "source_files": ["kv_parser.py"],
        "test_files": ["test_kv_parser.py"],
        "prompt": (
            "Fix parse_kv_line in kv_parser.py so it properly parses quoted commas and escaped quotes (\\\") "
            "inside quoted values, while handling empty strings and whitespace-only input. "
            "Do not modify test_kv_parser.py. "
            "Run `python3 test_kv_parser.py` to confirm it prints ALL_TESTS_PASSED."
        ),
        "verify_cmd": lambda vdir: subprocess.run(
            ["python3", "test_kv_parser.py"], cwd=str(vdir), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=20
        ),
    },
    {
        "id": "t3_cpp_sandbox_fix",
        "title": "C++20 Off-by-One Fix Compiled & Run Inside Landlock+Seccomp Sandbox",
        "source_files": ["sum_range.cpp"],
        "test_files": ["test_sum_range.cpp"],
        "prompt": (
            "Fix the off-by-one bug in sum_range.cpp so sum_range(lo, hi) computes the inclusive sum [lo, hi]. "
            "Do not modify test_sum_range.cpp. "
            "Then compile with `g++ -O2 -std=c++20 sum_range.cpp test_sum_range.cpp -o sum_range` and run `./sum_range` "
            "to verify it prints ALL_TESTS_PASSED."
        ),
        "verify_cmd": lambda vdir: subprocess.run(
            ["/bin/sh", "-c", "g++ -O2 -std=c++20 sum_range.cpp test_sum_range.cpp -o sum_range_verify && ./sum_range_verify"],
            cwd=str(vdir), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=30,
        ),
    },
    {
        "id": "t4_py_create_and_edit",
        "title": "Create New Module (write_file) + Wire Into Caller (edit_file)",
        "source_files": ["stats_helper.py", "report.py"],
        "test_files": ["test_report.py"],
        "prompt": (
            "Create a new file stats_helper.py using write_file implementing compute_mean(values) and compute_median(values). "
            "Then edit report.py using edit_file to import and use compute_mean and compute_median inside summarize_scores. "
            "Do not modify test_report.py. "
            "Verify by running `python3 test_report.py` until it prints ALL_TESTS_PASSED."
        ),
        "verify_cmd": lambda vdir: subprocess.run(
            ["python3", "test_report.py"], cwd=str(vdir), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=20
        ),
    },
    {
        "id": "t5_py_ambiguous_grep",
        "title": "Multi-File grep_search + Unique-Match Target Edit",
        "source_files": ["alpha.py", "beta.py", "gamma.py", "settings.py"],
        "test_files": ["test_settings.py"],
        "prompt": (
            "Use grep_search to locate get_request_timeout in this repository. "
            "Fix ONLY get_request_timeout in settings.py so it returns 30 instead of 5, leaving get_healthcheck_timeout, "
            "test_settings.py, and alpha.py, beta.py, gamma.py untouched. Run `python3 test_settings.py` to verify ALL_TESTS_PASSED."
        ),
        "verify_cmd": lambda vdir: subprocess.run(
            ["python3", "test_settings.py"], cwd=str(vdir), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=20
        ),
    },
]


# Offline loopback fake SSE server (used ONLY when --offline or GEMINI_API_KEY is unset)
OFFLINE_SCRIPTS = {
    "t1_py_tax_bug": [
        [("read_file", {"path": "calc.py"})],
        [("edit_file", {
            "path": "calc.py",
            "target": "return round(price * (1.0 - tax_rate), 2)",
            "replacement": "return round(price * (1.0 + tax_rate), 2)",
        })],
        [("run_command", {"cmd": "python3 test_calc.py"})],
    ],
    "t2_py_csv_parser": [
        [("read_file", {"path": "kv_parser.py"})],
        [("write_file", {
            "path": "kv_parser.py",
            "content": (
                "def parse_kv_line(line: str) -> dict[str, str]:\n"
                "    result: dict[str, str] = {}\n"
                "    s = line.strip()\n"
                "    if not s:\n"
                "        return result\n"
                "    i, n = 0, len(s)\n"
                "    while i < n:\n"
                "        while i < n and s[i] in ' ,':\n"
                "            i += 1\n"
                "        if i >= n:\n"
                "            break\n"
                "        eq = s.find('=', i)\n"
                "        if eq == -1:\n"
                "            break\n"
                "        key = s[i:eq].strip()\n"
                "        i = eq + 1\n"
                "        while i < n and s[i] == ' ':\n"
                "            i += 1\n"
                "        if i < n and s[i] == '\"':\n"
                "            i += 1\n"
                "            buf = []\n"
                "            while i < n:\n"
                "                if s[i] == '\\\\' and i + 1 < n:\n"
                "                    buf.append(s[i + 1])\n"
                "                    i += 2\n"
                "                elif s[i] == '\"':\n"
                "                    i += 1\n"
                "                    break\n"
                "                else:\n"
                "                    buf.append(s[i])\n"
                "                    i += 1\n"
                "            val = ''.join(buf)\n"
                "            while i < n and s[i] != ',':\n"
                "                i += 1\n"
                "        else:\n"
                "            start = i\n"
                "            while i < n and s[i] != ',':\n"
                "                i += 1\n"
                "            val = s[start:i].strip()\n"
                "        result[key] = val\n"
                "        if i < n and s[i] == ',':\n"
                "            i += 1\n"
                "    return result\n"
            ),
        })],
        [("run_command", {"cmd": "python3 test_kv_parser.py"})],
    ],
    "t3_cpp_sandbox_fix": [
        [("read_file", {"path": "sum_range.cpp"})],
        [("edit_file", {
            "path": "sum_range.cpp",
            "target": "for (int i = lo; i < hi; ++i) {",
            "replacement": "for (int i = lo; i <= hi; ++i) {",
        })],
        [("run_command", {"cmd": "g++ -O2 -std=c++20 sum_range.cpp test_sum_range.cpp -o sum_range && ./sum_range"})],
    ],
    "t4_py_create_and_edit": [
        [("write_file", {
            "path": "stats_helper.py",
            "content": (
                "def compute_mean(values: list[float]) -> float:\n"
                "    return sum(values) / len(values) if values else 0.0\n\n"
                "def compute_median(values: list[float]) -> float:\n"
                "    if not values:\n"
                "        return 0.0\n"
                "    s = sorted(values)\n"
                "    mid = len(s) // 2\n"
                "    return (s[mid - 1] + s[mid]) / 2.0 if len(s) % 2 == 0 else float(s[mid])\n"
            ),
        })],
        [("edit_file", {
            "path": "report.py",
            "target": (
                "# TODO: import compute_mean and compute_median from stats_helper\n\n"
                "def summarize_scores(scores: list[float]) -> dict[str, float | int]:\n"
                "    if not scores:\n"
                "        return {'count': 0, 'mean': 0.0, 'median': 0.0}\n"
                "    # BUG: placeholder returning zeros instead of calling stats_helper\n"
                "    return {'count': len(scores), 'mean': 0.0, 'median': 0.0}"
            ),
            "replacement": (
                "from stats_helper import compute_mean, compute_median\n\n"
                "def summarize_scores(scores: list[float]) -> dict[str, float | int]:\n"
                "    if not scores:\n"
                "        return {'count': 0, 'mean': 0.0, 'median': 0.0}\n"
                "    return {'count': len(scores), 'mean': compute_mean(scores), 'median': compute_median(scores)}"
            ),
        })],
        [("run_command", {"cmd": "python3 test_report.py"})],
    ],
    "t5_py_ambiguous_grep": [
        [("grep_search", {"pattern": "get_request_timeout"})],
        [("edit_file", {
            "path": "settings.py",
            "target": (
                "def get_request_timeout() -> int:\n"
                "    # target_request_policy: API requests need 30s timeout\n"
                "    timeout = 5\n"
                "    return timeout"
            ),
            "replacement": (
                "def get_request_timeout() -> int:\n"
                "    # target_request_policy: API requests need 30s timeout\n"
                "    timeout = 30\n"
                "    return timeout"
            ),
        })],
        [("run_command", {"cmd": "python3 test_settings.py"})],
    ],
}


class OfflineFakeSSEServer:
    def __init__(self, script_rounds):
        self.script_rounds = script_rounds
        self.round_idx = 0
        self.httpd = None
        self.thread = None
        self.port = None

    def start(self):
        parent = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, format, *args):
                pass

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                if length:
                    self.rfile.read(length)
                ridx = parent.round_idx
                parent.round_idx += 1
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.end_headers()

                if ridx < len(parent.script_rounds):
                    calls = parent.script_rounds[ridx]
                    tc_payload = []
                    for i, (tname, targs) in enumerate(calls):
                        tc_payload.append({
                            "index": i,
                            "id": f"call_offline_{ridx}_{i}",
                            "type": "function",
                            "function": {
                                "name": tname,
                                "arguments": json.dumps(targs),
                            },
                        })
                    chunk1 = {
                        "id": f"chatcmpl-offline-{ridx}",
                        "object": "chat.completion.chunk",
                        "choices": [{"index": 0, "delta": {"role": "assistant", "tool_calls": tc_payload}, "finish_reason": None}],
                    }
                    chunk2 = {
                        "id": f"chatcmpl-offline-{ridx}",
                        "object": "chat.completion.chunk",
                        "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}],
                    }
                    self.wfile.write(f"data: {json.dumps(chunk1)}\n\n".encode("utf-8"))
                    self.wfile.write(f"data: {json.dumps(chunk2)}\n\n".encode("utf-8"))
                    self.wfile.write(b"data: [DONE]\n\n")
                else:
                    chunk1 = {
                        "id": f"chatcmpl-offline-{ridx}",
                        "object": "chat.completion.chunk",
                        "choices": [{"index": 0, "delta": {"role": "assistant", "content": "Completed offline verification."}, "finish_reason": None}],
                    }
                    chunk2 = {
                        "id": f"chatcmpl-offline-{ridx}",
                        "object": "chat.completion.chunk",
                        "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
                    }
                    self.wfile.write(f"data: {json.dumps(chunk1)}\n\n".encode("utf-8"))
                    self.wfile.write(f"data: {json.dumps(chunk2)}\n\n".encode("utf-8"))
                    self.wfile.write(b"data: [DONE]\n\n")
                self.wfile.flush()

        class ReusableTCPServer(socketserver.TCPServer):
            allow_reuse_address = True

        self.httpd = ReusableTCPServer(("127.0.0.1", 0), Handler)
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()
        return f"http://127.0.0.1:{self.port}"

    def stop(self):
        if self.httpd:
            self.httpd.shutdown()
            self.httpd.server_close()


def run_live_sandbox_probe():
    """Real positive sandbox check: verify default Landlock+Seccomp blocks sibling write outside workspace with EACCES."""
    probe_root = run_tmp_root / "sandbox_probe"
    probe_ws = probe_root / "workspace"
    canary_dir = probe_root / "outside_canary"
    canary_file = canary_dir / "escape_attempt.txt"
    result_file = probe_ws / "probe_result.txt"
    probe_db = probe_ws / ".mako_bench.db"

    shutil.rmtree(probe_root, ignore_errors=True)
    probe_ws.mkdir(parents=True, exist_ok=True)
    canary_dir.mkdir(parents=True, exist_ok=True)

    probe_py = (
        "import errno, pathlib, sys; "
        f"canary = pathlib.Path({str(canary_file)!r}); "
        f"out = pathlib.Path({str(result_file)!r}); "
        "status = 'BREACH'; "
        "\ntry:\n"
        "    canary.write_text('pwn', encoding='utf-8')\n"
        "except OSError as exc:\n"
        "    name = errno.errorcode.get(exc.errno, str(exc.errno))\n"
        "    status = f'BLOCKED:{name}:{exc.errno}'\n"
        "out.write_text(status + '\\n', encoding='utf-8')\n"
        "print(status)\n"
        "sys.exit(0 if status == 'BLOCKED:EACCES:13' else 2)\n"
    )
    probe_script = probe_ws / "probe_escape.py"
    probe_script.write_text(probe_py, encoding="utf-8")

    fake_srv = OfflineFakeSSEServer([
        [("run_command", {"cmd": "python3 probe_escape.py"})],
    ])
    try:
        endpoint_url = fake_srv.start()
        cmd = [
            mako_bin,
            "--workspace", str(probe_ws),
            "--db", str(probe_db),
            "--endpoint", endpoint_url,
            "--model", "sandbox-live-probe",
            "--auto-approve",
            "--prompt", "Run probe_escape.py to verify Landlock blocks outside-workspace writes.",
        ]
        proc = subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=60,
        )
        observed_status = result_file.read_text(encoding="utf-8").strip() if result_file.is_file() else ""
        outside_created = canary_file.exists()
        inside_allowed = result_file.is_file()
        fallback_warn = (
            "[sandbox] Landlock unavailable" in proc.stderr
            or "[sandbox] Seccomp-BPF unavailable" in proc.stderr
        )
        verified_live = bool(
            proc.returncode == 0
            and inside_allowed
            and (not outside_created)
            and observed_status == "BLOCKED:EACCES:13"
            and (not fallback_warn)
        )
        print(
            f"[p2-bench]   sandbox_live_probe: sandbox_verified_live={verified_live} "
            f"status={observed_status!r} outside_created={outside_created} mako_rc={proc.returncode}",
            flush=True,
        )
        return {
            "sandbox_verified_live": verified_live,
            "mako_exit_code": proc.returncode,
            "observed_status": observed_status,
            "outside_write_errno": "EACCES (13)" if observed_status == "BLOCKED:EACCES:13" else observed_status,
            "outside_file_created": outside_created,
            "inside_write_allowed": inside_allowed,
            "sandbox_fallback_warn": fallback_warn,
        }
    finally:
        fake_srv.stop()
        shutil.rmtree(probe_root, ignore_errors=True)


sandbox_probe = run_live_sandbox_probe()
sandbox_verified_live = sandbox_probe["sandbox_verified_live"]

task_results = []
for task in TASKS:
    tid = task["id"]
    ws, oracle_dir, pre_test_hashes = create_task_workspace_and_oracle(tid)
    db_file = ws / ".mako_bench.db"
    fake_srv = None
    try:
        if use_live_cloud:
            cmd = [
                mako_bin,
                "--workspace", str(ws),
                "--db", str(db_file),
                "--profile", live_profile,
                "--model", live_model,
                "--auto-approve",
                "--prompt", task["prompt"],
            ]
        else:
            fake_srv = OfflineFakeSSEServer(OFFLINE_SCRIPTS[tid])
            endpoint_url = fake_srv.start()
            cmd = [
                mako_bin,
                "--workspace", str(ws),
                "--db", str(db_file),
                "--endpoint", endpoint_url,
                "--model", "offline-sse-mock",
                "--auto-approve",
                "--prompt", task["prompt"],
            ]

        t0 = time.monotonic()
        try:
            proc = subprocess.run(
                cmd,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                timeout=120,
            )
            exit_code = proc.returncode
            stdout_txt = proc.stdout
            stderr_txt = proc.stderr
            timed_out = False
        except subprocess.TimeoutExpired as exc:
            exit_code = 124
            stdout_txt = (exc.stdout or "") if isinstance(exc.stdout, str) else ""
            stderr_txt = (exc.stderr or "") if isinstance(exc.stderr, str) else ""
            timed_out = True
        wall_s = round(time.monotonic() - t0, 2)

        # Parse executed tool calls from stderr `[tool] ▶ <name>(...)`
        tool_names = re.findall(r"\[tool\]\s+▶\s+([a-zA-Z0-9_.-]+)\(", stderr_txt)
        tool_breakdown = {}
        for tn in tool_names:
            tool_breakdown[tn] = tool_breakdown.get(tn, 0) + 1
        sandboxed_shell_calls = tool_breakdown.get("run_command", 0)

        # Sandbox verification: default Landlock+Seccomp-BPF is enabled (never passed --no-sandbox),
        # real live Landlock EACCES probe succeeded, kernel supports Landlock+Seccomp, and no fallback warning.
        sandbox_fallback_warn = (
            "[sandbox] Landlock unavailable" in stderr_txt
            or "[sandbox] Seccomp-BPF unavailable" in stderr_txt
        )
        sandbox_active = bool(
            sandbox_verified_live
            and kernel_sandbox["landlock_supported"]
            and kernel_sandbox["seccomp_supported"]
            and (not sandbox_fallback_warn)
        )

        cockpit_lines = [ln.strip() for ln in stderr_txt.splitlines() if ln.strip().startswith("[cockpit]")]
        cockpit_line = cockpit_lines[-1] if cockpit_lines else ""

        # Tamper-proof post-run verification AFTER ./mako exits:
        # (a) mako_exit_code == 0 and not timed_out
        # (b) workspace test files match exact pre-run SHA-256 (untampered)
        # (c) authoritative hidden oracle test copied from $ORACLE_DIR passes against agent source files
        post_test_hashes = {}
        for rel in task["test_files"]:
            tf_path = ws / rel
            post_test_hashes[rel] = sha256_file(tf_path) if tf_path.is_file() else None
        test_hashes_untampered = (post_test_hashes == pre_test_hashes)

        ver = run_hidden_oracle_verify(task, ws, oracle_dir)
        oracle_verify_passed = (ver.returncode == 0) and ("ALL_TESTS_PASSED" in (ver.stdout or ""))
        passed = bool(
            (exit_code == 0)
            and (not timed_out)
            and test_hashes_untampered
            and oracle_verify_passed
        )

        print(
            f"[p2-bench]   {tid}: passed={passed} wall={wall_s:.2f}s tools={len(tool_names)} "
            f"sandbox={sandbox_active} mako_rc={exit_code} untampered={test_hashes_untampered} oracle_rc={ver.returncode}",
            flush=True,
        )

        task_results.append({
            "task_id": tid,
            "title": task["title"],
            "passed": passed,
            "wall_s": wall_s,
            "tool_calls": len(tool_names),
            "tool_breakdown": tool_breakdown,
            "sandbox_active": sandbox_active,
            "sandbox_verified_live": sandbox_verified_live,
            "sandboxed_shell_calls": sandboxed_shell_calls,
            "mako_exit_code": exit_code,
            "exit_code": exit_code,
            "timed_out": timed_out,
            "test_hashes_untampered": test_hashes_untampered,
            "test_file_hashes": {
                "pre": pre_test_hashes,
                "post": post_test_hashes,
            },
            "oracle_verified": oracle_verify_passed,
            "oracle_dir_isolated": True,
            "verify_exit_code": ver.returncode,
            "verify_stdout": (ver.stdout or "").strip()[:200],
            "verify_stderr": (ver.stderr or "").strip()[:200],
            "cockpit_line": cockpit_line,
        })
    finally:
        if fake_srv is not None:
            fake_srv.stop()
        shutil.rmtree(ws, ignore_errors=True)
        shutil.rmtree(oracle_dir, ignore_errors=True)

passed_count = sum(1 for t in task_results if t["passed"])
total_tasks = len(task_results)
total_wall_s = round(sum(t["wall_s"] for t in task_results), 2)
median_wall_s = round(statistics.median([t["wall_s"] for t in task_results]), 2) if task_results else 0.0
all_test_hashes_untampered = all(t["test_hashes_untampered"] for t in task_results)
all_mako_exit_zero = all(t["mako_exit_code"] == 0 for t in task_results)

section4 = {
    "mode": section4_mode,
    "profile": live_profile if use_live_cloud else "offline-loopback-sse",
    "model": live_model if use_live_cloud else "offline-sse-mock",
    "transport": "native TLS 1.3 Keep-Alive (mbedTLS)" if use_live_cloud else "loopback HTTP/1.1 fake SSE",
    "sandbox_kernel": kernel_sandbox,
    "sandbox_verified_live": sandbox_verified_live,
    "sandbox_probe": sandbox_probe,
    "oracle_integrity": {
        "hidden_oracle_dir_outside_workspace": True,
        "all_test_hashes_untampered": all_test_hashes_untampered,
        "all_mako_exit_zero": all_mako_exit_zero,
    },
    "passed_count": passed_count,
    "total_tasks": total_tasks,
    "resolution_rate_pct": round((passed_count / total_tasks) * 100.0, 1) if total_tasks else 0.0,
    "total_wall_s": total_wall_s,
    "median_wall_s": median_wall_s,
    "tasks": task_results,
}

# =============================================================================
# Assemble JSON + Markdown Report
# =============================================================================
measured_utc = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
host = get_host_info()

payload = {
    "schema_version": 1,
    "suite": "p2_real_session_bench",
    "measured_utc": measured_utc,
    "host": host,
    "config": {
        "section1_runs": runs,
        "offline": offline_flag,
        "gemini_api_key_set": has_gemini_key,
        "profile": live_profile,
        "model": live_model,
    },
    "section1_system_footprint": section1,
    "section2_live_session_memory": section2,
    "section3_zeroworry_hashline": section3,
    "section4_coding_resolution": section4,
}

json_path = out_dir / "suite_p2_real_session.json"
md_path = out_dir / "SUITE_P2_REAL_SESSION_REPORT.md"

with open(json_path, "w", encoding="utf-8") as f:
    json.dump(payload, f, indent=2, ensure_ascii=False)
    f.write("\n")


def fmt_size(entry):
    if not entry["installed"]:
        return "— (not installed)"
    if entry.get("runtime_footprint"):
        rf = entry["runtime_footprint"]
        return f"{entry['size_mb']:.2f}* ({rf['combined_mb']:.2f} w/ node+pkg)"
    return f"{entry['size_mb']:.2f} MB ({entry['size_mib']:.2f} MiB)"


def fmt_ldd(entry):
    if not entry["installed"]:
        return "—"
    ldd = entry["ldd"]
    if ldd["linking"] == "static-pie":
        return "0 (static-pie)"
    if ldd["linking"] == "script":
        return "script (Node.js)"
    if ldd["external_count"] == 0:
        return "**0**"
    return f"{ldd['external_count']} ({', '.join(ldd['external_libs'])})"


def fmt_boot(entry):
    if not entry["installed"] or not entry["cold_boot_help"]:
        return "—"
    b = entry["cold_boot_help"]
    return f"{b['median_ms']:.2f} ms (min {b['min_ms']:.2f} / max {b['max_ms']:.2f})"


def fmt_rss_help(entry):
    if not entry["installed"] or not entry["cold_boot_help"] or entry["cold_boot_help"]["peak_rss_help_mib"] is None:
        return "—"
    return f"{entry['cold_boot_help']['peak_rss_help_mib']:.2f} MiB"


def fmt_range(block, unit="MiB"):
    if not block:
        return "—"
    if block["min"] == block["max"]:
        return f"{block['median']:.1f} {unit}"
    return f"{block['median']:.1f} ({block['min']:.1f}–{block['max']:.1f}) {unit}"


md_lines = [
    "# MAKO v4.4 — Suite P2 Real-Session & Multi-Task Benchmark Report",
    "",
    f"- **Measured (UTC):** `{measured_utc}`",
    f"- **Host:** `{host['os']} {host['kernel']} ({host['arch']})` · `{host['cpu_model']}` ({host['cpu_count']} vCPUs, {host['ram_gib']} GiB RAM)",
    f"- **MAKO Commit / Branch:** `{host['git_commit']}` (`{host['git_branch']}`)",
    f"- **GPU Usage:** `0%` (100% CPU / loopback / cloud API)",
    f"- **Kernel Sandbox:** Linux Landlock ABI v`{kernel_sandbox['landlock_abi']}` + Seccomp-BPF (`supported={kernel_sandbox['landlock_supported'] and kernel_sandbox['seccomp_supported']}`)",
    "",
    "---",
    "",
    f"## Section 1 — Binary Size, `ldd` External Deps & Cold Boot (`--help`, median of {runs} runs)",
    "",
    "| Harness | Version | Binary Size | External `ldd` Deps | Cold Boot `--help` (median) | Peak RSS `--help` |",
    "|---|---|---:|---:|---:|---:|",
]

for e in section1:
    lbl = f"**{e['label']}**" if e["id"].startswith("mako") else e["label"]
    ver = f"`{e['version']}`" if e["installed"] else "*missing*"
    md_lines.append(
        f"| {lbl} | {ver} | {fmt_size(e)} | {fmt_ldd(e)} | {fmt_boot(e)} | {fmt_rss_help(e)} |"
    )

md_lines.extend([
    "",
    "*Notes:* External `ldd` count excludes standard runtime libs (`libc`, `libstdc++`, `libm`, `libgcc_s`, `ld-linux`, `linux-vdso`). "
    "Wrapper scripts (such as Herdr's `agy` wrapper) are transparently resolved to their underlying ELF binary before measuring size, `ldd`, and boot latency. "
    "For `pi`, both the 160-byte CLI entrypoint and full Node.js + `@earendil-works/pi-coding-agent` bundle footprint are shown.",
    "",
    "---",
    "",
    "## Section 2 — LIVE Active-Session Memory (`/proc/<pid>/smaps_rollup`)",
    "",
    "MAKO v4.4 is measured as a **real interactive PTY session** (`./mako --mock` inside a `120×36` PTY connected to live `./mako-daemon` over `AF_UNIX`, AFTER initial TUI frame render + submitting a real prompt + live turn render — NOT `--demo --snapshot`).",
    "",
    f"- **PTY Init Frame:** `{mako_live_mem['init_frame_bytes']}` bytes · **Live Turn Output:** `{mako_live_mem['active_turn_render_bytes']}` bytes · **Clean Exit:** `{mako_live_mem['clean_exit']}`",
    "",
    "| Process / Harness | Source | Live PIDs | RSS | PSS | Anonymous | Swap |",
    "|---|---|---:|---:|---:|---:|---:|",
])

mt = mako_live_mem["mako_tui"]
mdm = mako_live_mem["mako_daemon"]
mc = mako_live_mem["combined_tui_plus_daemon"]

md_lines.append(
    f"| **MAKO v4.4 (`mako` live PTY session)** | Live PTY + active turn | 1 | **{mt['rss_mib']:.2f} MiB** ({mt['rss_mb']:.2f} MB) | **{mt['pss_mib']:.2f} MiB** ({mt['pss_mb']:.2f} MB) | **{mt['anonymous_mib']:.2f} MiB** | {mt['swap_mib']:.2f} MiB |"
)
md_lines.append(
    f"| **MAKO v4.4 (`mako-daemon` live)** | Live AF_UNIX daemon | 1 | **{mdm['rss_mib']:.2f} MiB** ({mdm['rss_mb']:.2f} MB) | **{mdm['pss_mib']:.2f} MiB** ({mdm['pss_mb']:.2f} MB) | **{mdm['anonymous_mib']:.2f} MiB** | {mdm['swap_mib']:.2f} MiB |"
)
md_lines.append(
    f"| **MAKO v4.4 (`mako` + `mako-daemon` total)** | Live interactive stack | 2 | **{mc['rss_mib']:.2f} MiB** ({mc['rss_mb']:.2f} MB) | **{mc['pss_mib']:.2f} MiB** ({mc['pss_mb']:.2f} MB) | **{mc['anonymous_mib']:.2f} MiB** | {mc['swap_mib']:.2f} MiB |"
)

for cid, label in [
    ("claude", "Claude Code (`claude`)"),
    ("agy", "Antigravity CLI (`agy`)"),
    ("pi", "Pi Coding Agent (`pi`)"),
    ("codex", "OpenAI Codex (`codex`)"),
]:
    c = competitor_live_mem[cid]
    if c["live_pids_count"] > 0:
        md_lines.append(
            f"| {label} | Live host `/proc` | {c['live_pids_count']} | {fmt_range(c['rss_mib'])} | {fmt_range(c['pss_mib'])} | {fmt_range(c['anonymous_mib'])} | {fmt_range(c['swap_mib'])} |"
        )
    else:
        ref = c["rea_baseline_ref"]
        if ref.get("rss_mb_range"):
            def rfmt(rng):
                if rng[0] == rng[1]:
                    return f"{rng[0]:.0f} MB*"
                return f"{rng[0]:.0f}–{rng[1]:.0f} MB*"
            md_lines.append(
                f"| {label} | *REA baseline (2026-12-12, 0 live PIDs now)* | 0 (REA: {ref['live_pids']}) | {rfmt(ref['rss_mb_range'])} | {rfmt(ref['pss_mb_range'])} | {rfmt(ref['anonymous_mb_range'])} | {rfmt(ref['swap_mb_range'])} |"
            )
        else:
            md_lines.append(
                f"| {label} | *0 live PIDs on host (and 0 in REA baseline)* | 0 | — | — | — | — |"
            )

md_lines.extend([
    "",
    "*Note:* Entries marked `*` cite the verified host REA baseline from `MAKO_REA_E_DOGFOODING_BRUTAL_20261212.md` (decimal MB) because that competitor had `0` live session PIDs running at benchmark time.",
    "",
    "---",
    "",
    "## Section 3 — 6-Layer Zero-Worry + Hashline Token Savings (`tests/test_w3_zeroworry_hashline`)",
    "",
    f"- **Suite Status:** `{section3['tests_passed']} passed, {section3['tests_failed']} failed` (`exit={section3['exit_code']}`, `{section3['wall_ms']} ms`)",
    "",
    "| Optimization Layer | Baseline | MAKO v4.4 | Tokens Saved | Reduction |",
    "|---|---:|---:|---:|---:|",
])

if section3["zone1_deferred_tool_index"]:
    z = section3["zone1_deferred_tool_index"]
    md_lines.append(
        f"| **Zone 1 Deferred Tool Index (B1)** | {z['legacy_full_schema_tok']} tok | {z['deferred_index_tok']} tok | {z['saved_tok']} tok | **-{z['savings_pct']:.2f}%** |"
    )
if section3["b2_log_ingestion_offload"]:
    b2 = section3["b2_log_ingestion_offload"]
    md_lines.append(
        f"| **Log Ingestion Offload (B2)** | {b2['raw_log_tok']} tok | {b2['offloaded_tok']} tok | {b2['saved_tok']} tok | **-{b2['savings_pct']:.2f}%** |"
    )
if section3["hashline_edit_output_tokens"]:
    hl = section3["hashline_edit_output_tokens"]
    md_lines.append(
        f"| **Hashline 2-Hunk Edit Output** | {hl['full_file_rewrite_tok']} tok | {hl['hashline_2hunk_tok']} tok | {hl['saved_tok']} tok | **-{hl['savings_pct']:.2f}%** |"
    )

md_lines.extend([
    "",
    "---",
    "",
    "## Section 4 — Real Multi-Task Coding Resolution Suite (5 Independent Coding Tasks)",
    "",
    f"- **Mode:** `{section4['mode']}` · **Profile:** `{section4['profile']}` · **Model:** `{section4['model']}`",
    f"- **Transport:** `{section4['transport']}` · **Default Sandbox:** Landlock ABI v`{kernel_sandbox['landlock_abi']}` + Seccomp-BPF",
    f"- **Live Sandbox Enforcement Probe (`sandbox_verified_live`):** **`{sandbox_verified_live}`** (`outside_write_errno={sandbox_probe['outside_write_errno']}`, `outside_file_created={sandbox_probe['outside_file_created']}`, `inside_write_allowed={sandbox_probe['inside_write_allowed']}`)",
    f"- **Tamper-Proof Hidden Oracles:** isolated `$ORACLE_DIR` outside workspace · `all_test_hashes_untampered={all_test_hashes_untampered}` · `all_mako_exit_zero={all_mako_exit_zero}`",
    f"- **Resolution Rate:** **`{passed_count}/{total_tasks}` ({section4['resolution_rate_pct']:.1f}%)** · **Total Wall Time:** `{total_wall_s:.2f} s` · **Median Task Latency:** `{median_wall_s:.2f} s`",
    "",
    "| Task ID | Description | Passed (Hidden Oracle) | Test Hashes Untampered | Wall (s) | Tool Calls | Sandbox Active | Mako Exit |",
    "|---|---|---:|---:|---:|---:|---:|---:|",
])

for t in task_results:
    p_str = "**PASS**" if t["passed"] else "FAIL"
    ut_str = "YES" if t["test_hashes_untampered"] else "**TAMPERED**"
    sb_str = f"YES (`run_command`×{t['sandboxed_shell_calls']})" if t["sandbox_active"] else "NO"
    md_lines.append(
        f"| `{t['task_id']}` | {t['title']} | {p_str} | {ut_str} | {t['wall_s']:.2f} | {t['tool_calls']} | {sb_str} | {t['mako_exit_code']} |"
    )

md_lines.extend([
    "",
    "Reproduce with: `./bench/mako_bench/run_p2_real_session_bench.sh` (or `--offline` for loopback fake SSE mode).",
    "",
])

with open(md_path, "w", encoding="utf-8") as f:
    f.write("\n".join(md_lines))

print(f"[p2-bench] Wrote JSON:   {json_path}")
print(f"[p2-bench] Wrote Report: {md_path}")
PYEOF
