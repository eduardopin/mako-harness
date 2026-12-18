# MAKO v4.4 — Suite P2 Real-Session & Multi-Task Benchmark Report

- **Measured (UTC):** `2026-12-13T13:52:55Z`
- **Host:** `linux 7.0.0-48-generic (x86_64)` · `13th Gen Intel(R) Core(TM) i5-13450HX` (16 vCPUs, 37.9 GiB RAM)
- **MAKO Commit / Branch:** `37c26fc` (`feat/v4-p2-integration`)
- **GPU Usage:** `0%` (100% CPU / loopback / cloud API)
- **Kernel Sandbox:** Linux Landlock ABI v`8` + Seccomp-BPF (`supported=True`)

---

## Section 1 — Binary Size, `ldd` External Deps & Cold Boot (`--help`, median of 15 runs)

| Harness | Version | Binary Size | External `ldd` Deps | Cold Boot `--help` (median) | Peak RSS `--help` |
|---|---|---:|---:|---:|---:|
| **MAKO v4.4 (mako)** | `mako v4.4 (BUILD=release -O3 -s)` | 8.65 MB (8.25 MiB) | **0** | 3.33 ms (min 1.36 / max 3.50) | 4.93 MiB |
| **MAKO v4.4 (mako-daemon)** | `MAKO Harness v4 session & PTY daemon (mako-ipc v1 over AF_UNIX)` | 2.14 MB (2.04 MiB) | **0** | 1.28 ms (min 1.24 / max 1.31) | 4.21 MiB |
| Claude Code (claude) | `2.1.346 (Claude Code)` | 305.49 MB (291.34 MiB) | 3 (librt.so.1, libpthread.so.0, libdl.so.2) | 32.09 ms (min 31.94 / max 64.43) | 71.00 MiB |
| OpenAI Codex (codex) | `codex-cli 0.155.1` | 269.27 MB (256.80 MiB) | 0 (static-pie) | 7.66 ms (min 7.52 / max 15.95) | 23.62 MiB |
| Antigravity CLI (agy) | `1.5.30` | 344.86 MB (328.88 MiB) | 4 (libresolv.so.2, libpthread.so.0, libdl.so.2, librt.so.1) | 114.28 ms (min 114.11 / max 114.39) | 182.53 MiB |
| Pi Coding Agent (pi) | `0.87.0` | 0.00* (242.38 w/ node+pkg) | script (Node.js) | 565.28 ms (min 564.77 / max 565.97) | 143.57 MiB |

*Notes:* External `ldd` count excludes standard runtime libs (`libc`, `libstdc++`, `libm`, `libgcc_s`, `ld-linux`, `linux-vdso`). Wrapper scripts (such as Herdr's `agy` wrapper) are transparently resolved to their underlying ELF binary before measuring size, `ldd`, and boot latency. For `pi`, both the 160-byte CLI entrypoint and full Node.js + `@earendil-works/pi-coding-agent` bundle footprint are shown.

---

## Section 2 — LIVE Active-Session Memory (`/proc/<pid>/smaps_rollup`)

MAKO v4.4 is measured as a **real interactive PTY session** (`./mako --mock` inside a `120×36` PTY connected to live `./mako-daemon` over `AF_UNIX`, AFTER initial TUI frame render + submitting a real prompt + live turn render — NOT `--demo --snapshot`).

- **PTY Init Frame:** `14748` bytes · **Live Turn Output:** `9536` bytes · **Clean Exit:** `True`

| Process / Harness | Source | Live PIDs | RSS | PSS | Anonymous | Swap |
|---|---|---:|---:|---:|---:|---:|
| **MAKO v4.4 (`mako` live PTY session)** | Live PTY + active turn | 1 | **13.30 MiB** (13.95 MB) | **9.26 MiB** (9.71 MB) | **2.83 MiB** | 0.00 MiB |
| **MAKO v4.4 (`mako-daemon` live)** | Live AF_UNIX daemon | 1 | **5.91 MiB** (6.19 MB) | **2.48 MiB** (2.60 MB) | **0.45 MiB** | 0.00 MiB |
| **MAKO v4.4 (`mako` + `mako-daemon` total)** | Live interactive stack | 2 | **19.21 MiB** (20.14 MB) | **11.74 MiB** (12.31 MB) | **3.28 MiB** | 0.00 MiB |
| Claude Code (`claude`) | Live host `/proc` | 1 | 265.2 MiB | 262.3 MiB | 125.9 MiB | 20.1 MiB |
| Antigravity CLI (`agy`) | Live host `/proc` | 5 | 161.4 (110.2–735.7) MiB | 126.8 (94.6–697.2) MiB | 114.4 (91.1–675.4) MiB | 117.9 (95.5–210.3) MiB |
| Pi Coding Agent (`pi`) | *REA baseline (2026-12-12, 0 live PIDs now)* | 0 (REA: 1) | 202 MB* | 150 MB* | 146 MB* | 31 MB* |
| OpenAI Codex (`codex`) | *0 live PIDs on host (and 0 in REA baseline)* | 0 | — | — | — | — |

*Note:* Entries marked `*` cite the verified host REA baseline from `MAKO_REA_E_DOGFOODING_BRUTAL_20261212.md` (decimal MB) because that competitor had `0` live session PIDs running at benchmark time.

---

## Section 3 — 6-Layer Zero-Worry + Hashline Token Savings (`tests/test_w3_zeroworry_hashline`)

- **Suite Status:** `201 passed, 0 failed` (`exit=0`, `127.62 ms`)

| Optimization Layer | Baseline | MAKO v4.4 | Tokens Saved | Reduction |
|---|---:|---:|---:|---:|
| **Zone 1 Deferred Tool Index (B1)** | 3456 tok | 448 tok | 3008 tok | **-87.04%** |
| **Log Ingestion Offload (B2)** | 2750 tok | 585 tok | 2165 tok | **-78.73%** |
| **Hashline 2-Hunk Edit Output** | 3580 tok | 161 tok | 3419 tok | **-95.50%** |

---

## Section 4 — Real Multi-Task Coding Resolution Suite (5 Independent Coding Tasks)

- **Mode:** `live_cloud_aistudio` · **Profile:** `nuvem-aistudio` · **Model:** `gemini-3.5-flash-lite`
- **Transport:** `native TLS 1.3 Keep-Alive (mbedTLS)` · **Default Sandbox:** Landlock ABI v`8` + Seccomp-BPF
- **Live Sandbox Enforcement Probe (`sandbox_verified_live`):** **`True`** (`outside_write_errno=EACCES (13)`, `outside_file_created=False`, `inside_write_allowed=True`)
- **Tamper-Proof Hidden Oracles:** isolated `$ORACLE_DIR` outside workspace · `all_test_hashes_untampered=True` · `all_mako_exit_zero=True`
- **Resolution Rate:** **`5/5` (100.0%)** · **Total Wall Time:** `27.86 s` · **Median Task Latency:** `5.46 s`

| Task ID | Description | Passed (Hidden Oracle) | Test Hashes Untampered | Wall (s) | Tool Calls | Sandbox Active | Mako Exit |
|---|---|---:|---:|---:|---:|---:|---:|
| `t1_py_tax_bug` | Python Tax Calculation Bug Fix | **PASS** | YES | 4.87 | 5 | YES (`run_command`×1) | 0 |
| `t2_py_csv_parser` | Python Quoted-Comma & Escaped-Quote KV Parser | **PASS** | YES | 7.68 | 7 | YES (`run_command`×3) | 0 |
| `t3_cpp_sandbox_fix` | C++20 Off-by-One Fix Compiled & Run Inside Landlock+Seccomp Sandbox | **PASS** | YES | 5.46 | 5 | YES (`run_command`×1) | 0 |
| `t4_py_create_and_edit` | Create New Module (write_file) + Wire Into Caller (edit_file) | **PASS** | YES | 6.06 | 6 | YES (`run_command`×1) | 0 |
| `t5_py_ambiguous_grep` | Multi-File grep_search + Unique-Match Target Edit | **PASS** | YES | 3.79 | 4 | YES (`run_command`×1) | 0 |

Reproduce with: `./bench/mako_bench/run_p2_real_session_bench.sh` (or `--offline` for loopback fake SSE mode).
