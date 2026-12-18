# MAKO Harness v4 — Reproducible Benchmark Suite

This directory provides reproducible, auditable benchmarks for **MAKO Harness v4** across all three evaluation suites defined in the v4 engineering plan:

1. **Suite 1 — System & Runtime Microbenchmarks** (`run_suite1_system.sh`)
2. **Suite P2 — Live Active-Session Memory, Token Savings & 5-Task Real Coding Resolution** (`run_p2_real_session_bench.sh`)
3. **Suite 2 — Supervisor & TTSR 100-Trajectory Replay** (`make test-f3a`)
4. **Suite 3 — End-to-End Paired Local Model Evaluation** (protocol & template below)

---

## Suite P2 — Live Active-Session Memory, Token Savings & Multi-Task Coding Resolution

`run_p2_real_session_bench.sh` is a self-contained, zero-GPU reproducible benchmark suite (`bash` + `python3`) measuring **MAKO v4.4** across four sections:

1. **Binary Size, `ldd` External Deps & Cold Boot (`--help`, median of 15 runs):** compares `./mako` and `./mako-daemon` against locally installed harnesses (`claude`, `codex`, `agy`, `pi`).
2. **LIVE Active-Session Memory (`/proc/<pid>/smaps_rollup`):** spawns a real interactive MAKO PTY session (`./mako --mock` inside a `120×36` PTY after submitting a live prompt + turn render) connected to live `./mako-daemon`, alongside live host competitor PIDs (citing the verified REA baseline where a competitor has 0 live PIDs).
3. **6-Layer Zero-Worry + Hashline Token Savings:** runs `./tests/test_w3_zeroworry_hashline` to capture exact live savings for Zone 1 deferred tool index, B2 log ingestion offload, and Hashline 2-hunk edits.
4. **Real Multi-Task Coding Resolution Suite (5 Tasks):** runs 5 real Python & C++20 coding tasks (`t1_py_tax_bug`, `t2_py_csv_parser`, `t3_cpp_sandbox_fix` compiled with `g++ -O2` inside Landlock+Seccomp-BPF, `t4_py_create_and_edit`, `t5_py_ambiguous_grep`) through `./mako --profile nuvem-aistudio --model gemini-3.5-flash-lite --auto-approve` over native TLS 1.3 Keep-Alive + default Landlock+Seccomp-BPF sandbox, verifying each task independently AFTER `./mako` exits (with automatic loopback fake SSE fallback via `--offline` or when `GEMINI_API_KEY` is unset).

### Exact Reproduction Command

```bash
# Live cloud mode (requires GEMINI_API_KEY; 0% GPU):
./bench/mako_bench/run_p2_real_session_bench.sh

# Offline loopback fake SSE mode (still exercises real ./mako binary + Landlock+Seccomp-BPF):
./bench/mako_bench/run_p2_real_session_bench.sh --offline
```

### Outputs

- Machine-readable JSON: `bench/mako_bench/results/suite_p2_real_session.json`
- Human-readable Markdown report: `bench/mako_bench/results/SUITE_P2_REAL_SESSION_REPORT.md`

---

## Suite 1 — System & Runtime Microbenchmarks

Compares **MAKO v4** (`BUILD=release`, `-O3 -s`) head-to-head against locally installed agentic CLI harnesses on the same host (auto-detecting `claude`, `codex`, `agy`, `collie`, `herdr`, and `pi`; missing binaries are skipped gracefully).

### What Is Measured

| Metric | Methodology |
|---|---|
| **Binary Size (MB / MiB)** | Resolved symlink target via `readlink -f` and `stat -c%s` (for script entrypoints like `pi`, also records Node.js runtime + JS bundle footprint transparently). |
| **External Shared Libs (`ldd`)** | Count and exact SONAME list from `ldd` beyond standard runtime libraries (`libc`, `libstdc++`, `libm`, `libgcc_s`, `ld-linux`, `linux-vdso`). Static / static-PIE binaries report `0`. |
| **Cold Start Latency (ms)** | Median of `N=5` runs using `CLOCK_MONOTONIC` nanosecond timestamps (`time.monotonic_ns()`) across `--help` (apples-to-apples across all harnesses), `--version` (where supported), and MAKO's full-init `--demo --snapshot --plain`. |
| **Peak RSS (MiB)** | Median of `N=5` runs parsed from `/usr/bin/time -v` (`Maximum resident set size (kbytes)` divided by `1024`). |
| **240×70 TUI Frame Latency (`p50` / `p95` / `p99`)** | Runs `./tests/bench_tui_frame` (1,000 frames after 50 warmup frames at `-O3`, verifying 24-byte POD `Cell` layout and incremental `p95 <= 500 us` SLA). |

### Exact Reproduction Command

```bash
# From the MAKO repository root:
./bench/mako_bench/run_suite1_system.sh
```

Useful options:

```bash
# Override iteration count (default: 5)
./bench/mako_bench/run_suite1_system.sh --runs 7

# Reuse already-built binaries without re-running make
./bench/mako_bench/run_suite1_system.sh --no-build \
  --mako ./mako \
  --mako-daemon ./mako-daemon \
  --bench-tui ./tests/bench_tui_frame

# Write outputs to a custom directory
./bench/mako_bench/run_suite1_system.sh --out-dir /tmp/mako_suite1
```

### Outputs

- Machine-readable JSON: `bench/mako_bench/results/suite1_measured.json`
- Human-readable Markdown report: `bench/mako_bench/results/SUITE1_REPORT.md`

---

## Suite 2 — Supervisor & TTSR 100-Trajectory Replay Benchmark

Evaluates MAKO's deterministic **L1–L7 Shadow-Mode Supervision Funnel** and **linear-time TTSR DFA** across **100 labeled trajectories** (60 failure trajectories + 40 hard-negative legitimate trajectories) with zero LLM calls and zero GPU usage.

### Enforced SLAs

- **Failure Detection Recall:** `>= 90.0%` (target `>= 95.0%`)
- **False Positive Rate (FPR):** `<= 2.0%`
- **L1–L6 Evaluation Latency (`p95`):** `< 1.5 ms` (`1500 us`)
- **TTSR DFA Chunk Latency (`p95`):** `< 5 us` and ReDoS immunity `< 1 ms` on `(a+)+b` & `a?^25 a^25`
- **L8 Advisory-Only Invariant:** L8 never autonomously kills or approves actions

### Exact Reproduction Command

```bash
# From the MAKO repository root:
make -j$(nproc) BUILD=release test-f3a
```

Source: `tests/test_f3a_supervisor_suite2.cpp`

---

## Suite 3 — End-to-End Paired Local Model Evaluation (Template)

Suite 3 measures end-to-end coding agent quality, token economy, and KV-cache synergy when pairing **MAKO v4** (and optionally a baseline harness) against the **exact same local inference backend** (e.g., **WarpGrid**, vLLM, or llama.cpp) and frozen model checkpoint.

> **Note:** Suite 3 requires a running local inference server and GPU; it is intentionally kept separate from Suite 1 & Suite 2 so CI and lightweight hosts can run Suites 1–2 deterministically without touching the GPU.

### Experimental Design (Paired A/B Protocol)

1. **Pin the inference server & model:**
   - Single fixed model GGUF/checkpoint, fixed temperature (`0.0`), fixed seed (`42`), fixed context window (`--hard-ctx`, `--effective-ctx`).
   - Warm up the server once and verify `/status` (`schema_version == 1` on WarpGrid) before starting.
2. **Task battery (`tasks.jsonl`):**
   - 10–30 isolated git repository tasks (bug fix, targeted refactor, test generation) each with a deterministic verification command (`pytest`, `ctest`, `cargo test`, `make test`).
   - Run every task in a fresh git worktree (`git worktree add --detach`) so runs cannot contaminate each other.
3. **Alternating paired order (AB / BA):**
   - Alternate harness order per task to neutralize thermal throttling and OS page-cache drift.
   - Reset or flush KV slots between pairs when measuring cold TTFT; keep session warm when measuring multi-turn prefix cache hit rate.
4. **Metrics recorded per task & aggregated across the battery:**
   - **Task Pass@1 (%)** — deterministic test command exit code `0`
   - **Prompt / Completion / Cached Tokens** — from MAKO cockpit JSON / WarpGrid `/status`
   - **Token Economy Ratio** — total tokens consumed vs baseline harness
   - **TTFT `p50`/`p95` (ms)** and **Decode Throughput (tok/s)**
   - **Prefix Cache Hit Rate (%)** & **KV Pressure Interventions** (`WarpGridAdvisor`)
   - **Wall-Clock Time to Green (s)** and **Peak Harness RSS (MiB)**

### Example Runner Template

```bash
#!/usr/bin/env bash
set -euo pipefail

ENDPOINT="${ENDPOINT:-http://127.0.0.1:8080}"
MODEL="${MODEL:-local-model}"
WARPGRID_CTRL="${WARPGRID_CTRL:-/run/user/$(id -u)/warpgrid/warpgrid-ctrl.sock}"
OUT_JSONL="${OUT_JSONL:-bench/mako_bench/results/suite3_paired.jsonl}"

# 1. Verify WarpGrid telemetry contract (schema_version == 1)
./mako status-wg --endpoint "${ENDPOINT}"

# 2. Execute headless paired turn against an isolated worktree
run_mako_task() {
  local task_id="$1"
  local worktree="$2"
  local prompt="$3"
  local verify_cmd="$4"

  local t0 t1 elapsed_ms status
  t0=$(date +%s%N)
  ./mako \
    --workspace "${worktree}" \
    --endpoint "${ENDPOINT}" \
    --model "${MODEL}" \
    --warpgrid-ctrl "${WARPGRID_CTRL}" \
    --prompt "${prompt}" \
    --trace "/tmp/mako_suite3_${task_id}.jsonl"
  t1=$(date +%s%N)
  elapsed_ms=$(( (t1 - t0) / 1000000 ))

  if (cd "${worktree}" && bash -c "${verify_cmd}"); then
    status="pass"
  else
    status="fail"
  fi
  printf '{"task_id":"%s","harness":"mako","status":"%s","elapsed_ms":%d}\n' \
    "${task_id}" "${status}" "${elapsed_ms}" >> "${OUT_JSONL}"
}
```
