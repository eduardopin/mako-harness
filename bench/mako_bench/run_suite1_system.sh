#!/usr/bin/env bash
# MAKO Harness v4 — Suite 1 Reproducible Comparative System Microbenchmark
#
# Measures MAKO v4 (BUILD=release, -O3 -s) head-to-head against locally installed
# agentic CLI harnesses on the same host (claude, codex, agy, collie, herdr, pi).
# Lightweight CLI/system microbenchmarks only — zero GPU or model inference usage.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

RUNS=5
NO_BUILD=0
OUT_DIR="${SCRIPT_DIR}/results"
MAKO_BIN=""
DAEMON_BIN=""
BENCH_TUI_BIN=""

usage() {
  cat <<EOF
Usage: $0 [options]

Options:
  --runs <N>            Iterations per measurement for median (default: 5)
  --out-dir <dir>       Output directory for JSON and Markdown report
                        (default: bench/mako_bench/results)
  --mako <path>         Path to mako binary (default: <repo>/mako)
  --mako-daemon <path>  Path to mako-daemon binary (default: <repo>/mako-daemon)
  --bench-tui <path>    Path to bench_tui_frame binary (default: <repo>/tests/bench_tui_frame)
  --no-build            Skip 'make BUILD=release' and use existing binaries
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
    --bench-tui)
      BENCH_TUI_BIN="$2"
      shift 2
      ;;
    --no-build)
      NO_BUILD=1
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

for tool in python3 /usr/bin/time ldd readlink stat; do
  if ! command -v "${tool}" >/dev/null 2>&1 && [[ ! -x "${tool}" ]]; then
    echo "ERROR: required tool not found: ${tool}" >&2
    exit 1
  fi
done

if [[ "${NO_BUILD}" -eq 0 ]]; then
  echo "[suite1] Building MAKO v4 release binaries (-O3 -s) + bench_tui_frame..."
  make -C "${REPO_ROOT}" -j"$(nproc)" BUILD=release mako mako-daemon tests/bench_tui_frame
fi

MAKO_BIN="${MAKO_BIN:-${REPO_ROOT}/mako}"
DAEMON_BIN="${DAEMON_BIN:-${REPO_ROOT}/mako-daemon}"
BENCH_TUI_BIN="${BENCH_TUI_BIN:-${REPO_ROOT}/tests/bench_tui_frame}"

for req in "${MAKO_BIN}" "${DAEMON_BIN}" "${BENCH_TUI_BIN}"; do
  if [[ ! -x "${req}" ]]; then
    echo "ERROR: required executable not found or not executable: ${req}" >&2
    exit 1
  fi
done

mkdir -p "${OUT_DIR}"

PI_BIN=""
if command -v pi >/dev/null 2>&1; then
  PI_BIN="$(command -v pi)"
fi

echo "[suite1] Running Suite 1 measurements (median of ${RUNS} runs)..."

python3 - "${REPO_ROOT}" "${OUT_DIR}" "${RUNS}" "${MAKO_BIN}" "${DAEMON_BIN}" "${BENCH_TUI_BIN}" "${PI_BIN}" <<'PYEOF'
import datetime
import json
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import time
from pathlib import Path

repo_root = Path(sys.argv[1]).resolve()
out_dir = Path(sys.argv[2]).resolve()
runs = int(sys.argv[3])
mako_bin = sys.argv[4]
daemon_bin = sys.argv[5]
bench_tui_bin = sys.argv[6]
pi_bin = sys.argv[7]

STANDARD_LIB_PATTERNS = (
    re.compile(r"^libc\.so(\.|$)"),
    re.compile(r"^libstdc\+\+\.so(\.|$)"),
    re.compile(r"^libm\.so(\.|$)"),
    re.compile(r"^libgcc_s\.so(\.|$)"),
    re.compile(r"^ld-linux.*\.so(\.|$)"),
    re.compile(r"^linux-vdso\.so(\.|$)"),
)


def is_standard_lib(soname: str) -> bool:
    base = os.path.basename(soname.strip())
    return any(p.match(base) for p in STANDARD_LIB_PATTERNS)


def run_cmd_capture(cmd, timeout=15):
    return subprocess.run(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
    )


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
            "note": "not a dynamic executable (script entrypoint)",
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

    # Preserve order while deduplicating
    all_libs = list(dict.fromkeys(all_libs))
    ext_libs = list(dict.fromkeys(ext_libs))
    return {
        "linking": "dynamic",
        "all_libs": all_libs,
        "external_libs": ext_libs,
        "external_count": len(ext_libs),
        "note": "",
    }


def detect_version(bin_path: str, flags):
    try:
        proc = run_cmd_capture([bin_path] + list(flags), timeout=10)
        if proc.returncode == 0:
            out = (proc.stdout or proc.stderr).strip()
            if out:
                return out.splitlines()[0].strip()[:120]
    except Exception:
        pass
    return "unknown"


def measure_command(bin_path: str, args, n_runs: int):
    cmd = [bin_path] + list(args)

    # First verify command succeeds once before recording samples
    probe = subprocess.run(
        cmd,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        timeout=15,
    )
    if probe.returncode != 0:
        return None

    wall_ms_samples = []
    for _ in range(n_runs):
        t0 = time.monotonic_ns()
        res = subprocess.run(
            cmd,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=15,
        )
        t1 = time.monotonic_ns()
        if res.returncode != 0:
            return None
        wall_ms_samples.append(round((t1 - t0) / 1_000_000.0, 3))

    rss_kib_samples = []
    rss_mib_samples = []
    for _ in range(n_runs):
        res = subprocess.run(
            ["/usr/bin/time", "-v"] + cmd,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
            timeout=15,
        )
        if res.returncode != 0:
            return None
        m = re.search(r"Maximum resident set size \(kbytes\):\s*(\d+)", res.stderr)
        if not m:
            return None
        kb = int(m.group(1))
        rss_kib_samples.append(kb)
        rss_mib_samples.append(round(kb / 1024.0, 2))

    return {
        "command": " ".join([os.path.basename(bin_path)] + list(args)),
        "runs": n_runs,
        "wall_ms_median": round(statistics.median(wall_ms_samples), 3),
        "wall_ms_min": round(min(wall_ms_samples), 3),
        "wall_ms_max": round(max(wall_ms_samples), 3),
        "wall_ms_samples": wall_ms_samples,
        "peak_rss_mib_median": round(statistics.median(rss_mib_samples), 2),
        "peak_rss_mib_min": round(min(rss_mib_samples), 2),
        "peak_rss_mib_max": round(max(rss_mib_samples), 2),
        "peak_rss_kib_samples": rss_kib_samples,
    }


def dir_size_bytes(path: Path) -> int:
    total = 0
    for root, _, files in os.walk(path):
        for fn in files:
            fp = os.path.join(root, fn)
            try:
                if not os.path.islink(fp):
                    total += os.path.getsize(fp)
            except OSError:
                pass
    return total


def host_metadata():
    cpu_model = "unknown"
    try:
        with open("/proc/cpuinfo", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("model name"):
                    cpu_model = line.split(":", 1)[1].strip()
                    break
    except OSError:
        pass

    mem_gib = None
    try:
        with open("/proc/meminfo", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("MemTotal:"):
                    kb = int(line.split()[1])
                    mem_gib = round(kb / (1024.0 * 1024.0), 1)
                    break
    except OSError:
        pass

    git_sha = "unknown"
    try:
        r = run_cmd_capture(["git", "-C", str(repo_root), "rev-parse", "--short", "HEAD"])
        if r.returncode == 0:
            git_sha = r.stdout.strip()
    except Exception:
        pass

    return {
        "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "os": platform.system().lower(),
        "kernel": platform.release(),
        "arch": platform.machine(),
        "cpu_model": cpu_model,
        "cpu_cores": os.cpu_count(),
        "ram_gib": mem_gib,
        "git_commit": git_sha,
    }


targets = [
    {
        "id": "mako",
        "label": "MAKO v4 (mako)",
        "path": mako_bin,
        "version_flags": ["--help"],
        "modes": {
            "help": ["--help"],
            "demo_snapshot": ["--demo", "--snapshot", "--plain"],
        },
        "is_mako": True,
    },
    {
        "id": "mako-daemon",
        "label": "MAKO v4 (mako-daemon)",
        "path": daemon_bin,
        "version_flags": ["--help"],
        "modes": {
            "help": ["--help"],
        },
        "is_mako": True,
    },
    {
        "id": "claude",
        "label": "Claude Code (claude)",
        "path": str(Path.home() / ".local/bin/claude"),
        "version_flags": ["--version"],
        "modes": {
            "help": ["--help"],
            "version": ["--version"],
        },
        "is_mako": False,
    },
    {
        "id": "codex",
        "label": "OpenAI Codex (codex)",
        "path": str(Path.home() / ".local/bin/codex"),
        "version_flags": ["--version"],
        "modes": {
            "help": ["--help"],
            "version": ["--version"],
        },
        "is_mako": False,
    },
    {
        "id": "agy",
        "label": "Antigravity CLI (agy)",
        "path": str(Path.home() / ".local/bin/agy"),
        "version_flags": ["--version"],
        "modes": {
            "help": ["--help"],
            "version": ["--version"],
        },
        "is_mako": False,
    },
    {
        "id": "collie",
        "label": "Collie (collie)",
        "path": str(Path.home() / ".local/bin/collie"),
        "version_flags": ["--version"],
        "modes": {
            "help": ["--help"],
            "version": ["--version"],
        },
        "is_mako": False,
    },
    {
        "id": "herdr",
        "label": "Herdr (herdr)",
        "path": str(Path.home() / ".local/bin/herdr"),
        "version_flags": ["--version"],
        "modes": {
            "help": ["--help"],
            "version": ["--version"],
        },
        "is_mako": False,
    },
]

if pi_bin:
    targets.append(
        {
            "id": "pi",
            "label": "Pi Coding Agent (pi)",
            "path": pi_bin,
            "version_flags": ["--version"],
            "modes": {
                "help": ["--help"],
                "version": ["--version"],
            },
            "is_mako": False,
        }
    )

harnesses = []
skipped = []

for t in targets:
    p = t["path"]
    if not p or not os.path.exists(p) or not os.access(p, os.X_OK):
        skipped.append({"id": t["id"], "path": p, "reason": "not installed or not executable"})
        continue

    resolved = os.path.realpath(p)
    size_bytes = os.path.getsize(resolved)
    ldd_info = inspect_ldd(resolved)
    version_str = detect_version(p, t["version_flags"])
    if t["id"] == "mako":
        version_str = "mako v4 (BUILD=release -O3 -s)"
    elif t["id"] == "mako-daemon":
        version_str = "mako-daemon v4 (mako-ipc v1)"

    runtime_footprint = None
    if ldd_info["linking"] == "script":
        node_path = shutil.which("node")
        node_bytes = os.path.getsize(os.path.realpath(node_path)) if node_path else 0
        dist_dir = Path(resolved).parent.parent
        bundle_bytes = dir_size_bytes(dist_dir) if dist_dir.is_dir() else size_bytes
        node_ldd = inspect_ldd(os.path.realpath(node_path)) if node_path else None
        runtime_footprint = {
            "interpreter": os.path.realpath(node_path) if node_path else "unknown",
            "interpreter_size_bytes": node_bytes,
            "interpreter_size_mb": round(node_bytes / 1_000_000.0, 2),
            "bundle_dir": str(dist_dir),
            "bundle_size_bytes": bundle_bytes,
            "bundle_size_mb": round(bundle_bytes / 1_000_000.0, 2),
            "combined_size_mb": round((node_bytes + bundle_bytes) / 1_000_000.0, 2),
            "interpreter_ldd_external_count": node_ldd["external_count"] if node_ldd else None,
            "interpreter_ldd_external_libs": node_ldd["external_libs"] if node_ldd else [],
        }

    measurements = {}
    for mode_name, mode_args in t["modes"].items():
        print(f"[suite1] Measuring {t['id']} ({' '.join(mode_args)}) x {runs}...", flush=True)
        m = measure_command(p, mode_args, runs)
        if m is not None:
            measurements[mode_name] = m

    harnesses.append(
        {
            "id": t["id"],
            "label": t["label"],
            "is_mako": t["is_mako"],
            "path": p,
            "resolved_path": resolved,
            "version": version_str,
            "size_bytes": size_bytes,
            "size_mb": round(size_bytes / 1_000_000.0, 2),
            "size_mib": round(size_bytes / (1024.0 * 1024.0), 2),
            "ldd": ldd_info,
            "runtime_footprint": runtime_footprint,
            "measurements": measurements,
        }
    )

# Run bench_tui_frame
print("[suite1] Running tests/bench_tui_frame (240x70 x 1,000 frames)...", flush=True)
tui_proc = run_cmd_capture([bench_tui_bin], timeout=30)
if tui_proc.returncode != 0:
    print(f"ERROR: bench_tui_frame failed (rc={tui_proc.returncode}):\n{tui_proc.stderr}", file=sys.stderr)
    sys.exit(1)

tui_stdout = tui_proc.stdout
cell_match = re.search(
    r"sizeof\(Cell\)=(\d+),\s*alignof\(Cell\)=(\d+),\s*trivially_copyable=(\d+),\s*unique_obj_rep=(\d+)",
    tui_stdout,
)
tui_metrics = {}
row_specs = [
    ("full_redraw", r"Full redraw\s*:"),
    ("incremental_5pct", r"Incremental 5%\s*:"),
    ("incremental_1pct", r"Incremental 1%\s*:"),
    ("zero_diff_memcmp", r"Zero-diff memcmp\s*:"),
]
for key, prefix in row_specs:
    m = re.search(
        prefix
        + r"\s*avg=\s*([0-9.]+)\s*us\s+p50=\s*([0-9.]+)\s*us\s+p95=\s*([0-9.]+)\s*us\s+p99=\s*([0-9.]+)\s*us\s+avg_bytes=\s*([0-9.]+)",
        tui_stdout,
    )
    if m:
        tui_metrics[key] = {
            "avg_us": float(m.group(1)),
            "p50_us": float(m.group(2)),
            "p95_us": float(m.group(3)),
            "p99_us": float(m.group(4)),
            "avg_bytes": int(round(float(m.group(5)))),
        }

tui_benchmark = {
    "binary": bench_tui_bin,
    "grid": "240x70",
    "total_cells": 16800,
    "frames": 1000,
    "warmup_frames": 50,
    "sla_incremental_p95_us": 500.0,
    "passed": ("[PASS]" in tui_stdout and tui_proc.returncode == 0),
    "cell_layout": {
        "sizeof_bytes": int(cell_match.group(1)) if cell_match else None,
        "alignof_bytes": int(cell_match.group(2)) if cell_match else None,
        "trivially_copyable": bool(int(cell_match.group(3))) if cell_match else None,
        "unique_obj_rep": bool(int(cell_match.group(4))) if cell_match else None,
    },
    "metrics": tui_metrics,
}

payload = {
    "suite": "MAKO Harness v4 — Suite 1 System Microbenchmarks",
    "schema_version": 1,
    "host": host_metadata(),
    "methodology": {
        "runs_per_metric": runs,
        "aggregation": "median",
        "wall_clock_method": "CLOCK_MONOTONIC nanosecond timer (Python time.monotonic_ns) around direct subprocess exec",
        "rss_method": "/usr/bin/time -v 'Maximum resident set size (kbytes)' / 1024",
        "standard_ldd_excluded": [
            "libc.so*",
            "libstdc++.so*",
            "libm.so*",
            "libgcc_s.so*",
            "ld-linux*.so*",
            "linux-vdso.so*",
        ],
        "mako_build_flags": "BUILD=release (-O3 -s)",
    },
    "harnesses": harnesses,
    "skipped": skipped,
    "tui_frame_benchmark": tui_benchmark,
}

json_path = out_dir / "suite1_measured.json"
with open(json_path, "w", encoding="utf-8") as f:
    json.dump(payload, f, indent=2)
    f.write("\n")

# Generate Markdown Report
mako_entry = next(h for h in harnesses if h["id"] == "mako")
mako_help = mako_entry["measurements"]["help"]
mako_demo = mako_entry["measurements"].get("demo_snapshot")

md_lines = [
    "# MAKO Harness v4 — Suite 1 Comparative System Microbenchmark Report",
    "",
    f"- **Measured (UTC):** `{payload['host']['timestamp_utc']}`",
    f"- **Host:** `{payload['host']['os']} {payload['host']['kernel']} ({payload['host']['arch']})` · `{payload['host']['cpu_model']}` ({payload['host']['cpu_cores']} vCPUs, {payload['host']['ram_gib']} GiB RAM)",
    f"- **MAKO Commit / Build:** `{payload['host']['git_commit']}` · `BUILD=release` (`-O3 -s`)",
    f"- **Methodology:** Median of `{runs}` runs per command (`CLOCK_MONOTONIC` nanosecond wall timer + `/usr/bin/time -v` Peak RSS). External `ldd` count excludes standard `libc`, `libstdc++`, `libm`, `libgcc_s`, `ld-linux`, `linux-vdso`.",
    "",
    "## 1. Comparative System Footprint & Cold Start (`--help` Apples-to-Apples)",
    "",
    "| Harness | Version | Binary Size (MB) | External `ldd` Libs | Cold Start `--help` (ms) | Peak RSS `--help` (MiB) | Cold Start `--version` (ms) | Peak RSS `--version` (MiB) |",
    "|---|---|---:|---:|---:|---:|---:|---:|",
]

for h in harnesses:
    help_m = h["measurements"].get("help")
    ver_m = h["measurements"].get("version")

    size_str = f"{h['size_mb']:.2f}"
    if h["runtime_footprint"]:
        rf = h["runtime_footprint"]
        size_str = f"{h['size_mb']:.2f}* ({rf['combined_size_mb']:.2f} w/ node+dist)"

    ldd_str = str(h["ldd"]["external_count"])
    if h["ldd"]["linking"] == "static-pie":
        ldd_str = "0 (static-pie)"
    elif h["ldd"]["linking"] == "script":
        ldd_str = "script (Node.js)"
    elif h["ldd"]["external_count"] > 0:
        ldd_str = f"{h['ldd']['external_count']} ({', '.join(h['ldd']['external_libs'])})"

    help_ms = f"{help_m['wall_ms_median']:.2f}" if help_m else "—"
    help_rss = f"{help_m['peak_rss_mib_median']:.2f}" if help_m else "—"
    ver_ms = f"{ver_m['wall_ms_median']:.2f}" if ver_m else "—"
    ver_rss = f"{ver_m['peak_rss_mib_median']:.2f}" if ver_m else "—"

    label = f"**{h['label']}**" if h["is_mako"] else h["label"]
    md_lines.append(
        f"| {label} | `{h['version']}` | {size_str} | {ldd_str} | {help_ms} | {help_rss} | {ver_ms} | {ver_rss} |"
    )

if mako_demo:
    md_lines.extend(
        [
            "",
            "### MAKO Full TUI Initialization Snapshot (`--demo --snapshot --plain`)",
            "",
            "| Command | Cold Start Median (ms) | Min / Max (ms) | Peak RSS Median (MiB) | Min / Max (MiB) |",
            "|---|---:|---:|---:|---:|",
            f"| `mako --demo --snapshot --plain` | **{mako_demo['wall_ms_median']:.2f}** | {mako_demo['wall_ms_min']:.2f} / {mako_demo['wall_ms_max']:.2f} | **{mako_demo['peak_rss_mib_median']:.2f}** | {mako_demo['peak_rss_mib_min']:.2f} / {mako_demo['peak_rss_mib_max']:.2f} |",
        ]
    )

# Relative comparison table vs MAKO v4
md_lines.extend(
    [
        "",
        "## 2. Relative Advantage of MAKO v4 (`mako --help`) vs Installed Harnesses",
        "",
        "| Competitor | Binary Size vs MAKO | Cold Start (`--help`) vs MAKO | Peak RSS (`--help`) vs MAKO |",
        "|---|---:|---:|---:|",
    ]
)

for h in harnesses:
    if h["is_mako"]:
        continue
    help_m = h["measurements"].get("help")
    if not help_m:
        continue
    eff_mb = h["runtime_footprint"]["combined_size_mb"] if h["runtime_footprint"] else h["size_mb"]
    size_ratio = eff_mb / mako_entry["size_mb"] if mako_entry["size_mb"] > 0 else 0.0
    lat_ratio = help_m["wall_ms_median"] / mako_help["wall_ms_median"] if mako_help["wall_ms_median"] > 0 else 0.0
    rss_ratio = help_m["peak_rss_mib_median"] / mako_help["peak_rss_mib_median"] if mako_help["peak_rss_mib_median"] > 0 else 0.0
    size_note = " (node+dist)" if h["runtime_footprint"] else ""
    if size_ratio < 0.95:
        size_cmp = f"{size_ratio:.2f}x smaller{size_note}"
    elif size_ratio <= 1.05:
        size_cmp = f"{size_ratio:.2f}x (~parity){size_note}"
    else:
        size_cmp = f"{size_ratio:.1f}x larger{size_note}"

    if lat_ratio < 0.95:
        lat_cmp = f"{lat_ratio:.2f}x faster"
    elif lat_ratio <= 1.05:
        lat_cmp = f"{lat_ratio:.2f}x (~parity)"
    else:
        lat_cmp = f"{lat_ratio:.1f}x slower"

    if rss_ratio < 0.95:
        rss_cmp = f"{rss_ratio:.2f}x lower RSS"
    elif rss_ratio <= 1.05:
        rss_cmp = f"{rss_ratio:.2f}x (~parity)"
    else:
        rss_cmp = f"{rss_ratio:.1f}x higher RSS"

    md_lines.append(
        f"| {h['label']} | {size_cmp} | {lat_cmp} | {rss_cmp} |"
    )

md_lines.extend(
    [
        "",
        "## 3. MAKO v4 240×70 TUI Engine Frame Latency (`tests/bench_tui_frame`)",
        "",
        f"- **Cell POD Layout:** `sizeof(Cell) = {tui_benchmark['cell_layout']['sizeof_bytes']} B`, "
        f"`alignof = {tui_benchmark['cell_layout']['alignof_bytes']}`, "
        f"`trivially_copyable = {tui_benchmark['cell_layout']['trivially_copyable']}`, "
        f"`unique_obj_rep = {tui_benchmark['cell_layout']['unique_obj_rep']}`",
        f"- **Grid:** `240×70` (`16,800` cells) × `1,000` frames (50 warmup) · **SLA (`incremental p95 <= 500 us`):** `{'PASS' if tui_benchmark['passed'] else 'FAIL'}`",
        "",
        "| Workload | Avg (us) | p50 (us) | p95 (us) | p99 (us) | Avg Emitted Bytes |",
        "|---|---:|---:|---:|---:|---:|",
    ]
)

tui_labels = [
    ("full_redraw", "Full redraw (100% dirty)"),
    ("incremental_5pct", "Incremental 5% (840 cells)"),
    ("incremental_1pct", "Incremental 1% (168 cells)"),
    ("zero_diff_memcmp", "Zero-diff (`memcmp` skip)"),
]
for key, title in tui_labels:
    row = tui_metrics.get(key)
    if row:
        md_lines.append(
            f"| {title} | {row['avg_us']:.1f} | {row['p50_us']:.1f} | **{row['p95_us']:.1f}** | {row['p99_us']:.1f} | {row['avg_bytes']} |"
        )

if skipped:
    md_lines.extend(["", "## Skipped Harnesses", ""])
    for s in skipped:
        md_lines.append(f"- `{s['id']}` (`{s['path']}`): {s['reason']}")

md_lines.extend(
    [
        "",
        "---",
        "",
        "*Note on `pi`:* `readlink -f $(command -v pi)` resolves to a 160-byte Node.js wrapper script (`cli.js`). The table transparently reports both the script size (`0.00* MB`) and the required Node.js binary + JS bundle footprint (`node` + `dist/`).",
        "",
        "Reproduce with: `./bench/mako_bench/run_suite1_system.sh`",
        "",
    ]
)

md_path = out_dir / "SUITE1_REPORT.md"
with open(md_path, "w", encoding="utf-8") as f:
    f.write("\n".join(md_lines))

print(f"[suite1] Wrote {json_path}")
print(f"[suite1] Wrote {md_path}")
PYEOF
