# MAKO Harness v4 — Suite 1 Comparative System Microbenchmark Report

- **Measured (UTC):** `2026-12-12T23:51:10Z`
- **Host:** `linux 7.0.0-48-generic (x86_64)` · `13th Gen Intel(R) Core(TM) i5-13450HX` (16 vCPUs, 37.9 GiB RAM)
- **MAKO Commit / Build:** `2f6133c` · `BUILD=release` (`-O3 -s`)
- **Methodology:** Median of `5` runs per command (`CLOCK_MONOTONIC` nanosecond wall timer + `/usr/bin/time -v` Peak RSS). External `ldd` count excludes standard `libc`, `libstdc++`, `libm`, `libgcc_s`, `ld-linux`, `linux-vdso`.

## 1. Comparative System Footprint & Cold Start (`--help` Apples-to-Apples)

| Harness | Version | Binary Size (MB) | External `ldd` Libs | Cold Start `--help` (ms) | Peak RSS `--help` (MiB) | Cold Start `--version` (ms) | Peak RSS `--version` (MiB) |
|---|---|---:|---:|---:|---:|---:|---:|
| **MAKO v4 (mako)** | `mako v4 (BUILD=release -O3 -s)` | 6.85 | 0 | 3.50 | 4.70 | — | — |
| **MAKO v4 (mako-daemon)** | `mako-daemon v4 (mako-ipc v1)` | 2.12 | 0 | 1.56 | 4.26 | — | — |
| Claude Code (claude) | `2.1.346 (Claude Code)` | 305.49 | 3 (librt.so.1, libpthread.so.0, libdl.so.2) | 31.84 | 72.00 | 15.72 | 34.07 |
| OpenAI Codex (codex) | `codex-cli 0.155.1` | 269.27 | 0 (static-pie) | 7.57 | 24.35 | 7.62 | 23.90 |
| Antigravity CLI (agy) | `1.5.30` | 344.86 | 4 (libresolv.so.2, libpthread.so.0, libdl.so.2, librt.so.1) | 114.06 | 184.86 | 164.04 | 183.88 |
| Collie (collie) | `1.30.2+0fb1b4b4f9` | 119.47 | 2 (libpthread.so.0, libdl.so.2) | 264.25 | 62.71 | 214.46 | 63.27 |
| Herdr (herdr) | `herdr 0.9.5` | 30.29 | 0 (static-pie) | 1.29 | 3.56 | 1.27 | 3.09 |
| Pi Coding Agent (pi) | `0.87.0` | 0.00* (143.56 w/ node+dist) | script (Node.js) | 765.73 | 154.72 | 214.32 | 99.26 |

### MAKO Full TUI Initialization Snapshot (`--demo --snapshot --plain`)

| Command | Cold Start Median (ms) | Min / Max (ms) | Peak RSS Median (MiB) | Min / Max (MiB) |
|---|---:|---:|---:|---:|
| `mako --demo --snapshot --plain` | **3.49** | 3.48 / 3.59 | **5.98** | 5.73 / 6.13 |

## 2. Relative Advantage of MAKO v4 (`mako --help`) vs Installed Harnesses

| Competitor | Binary Size vs MAKO | Cold Start (`--help`) vs MAKO | Peak RSS (`--help`) vs MAKO |
|---|---:|---:|---:|
| Claude Code (claude) | 44.6x larger | 9.1x slower | 15.3x higher RSS |
| OpenAI Codex (codex) | 39.3x larger | 2.2x slower | 5.2x higher RSS |
| Antigravity CLI (agy) | 50.3x larger | 32.6x slower | 39.3x higher RSS |
| Collie (collie) | 17.4x larger | 75.5x slower | 13.3x higher RSS |
| Herdr (herdr) | 4.4x larger | 0.37x faster | 0.76x lower RSS |
| Pi Coding Agent (pi) | 21.0x larger (node+dist) | 218.7x slower | 32.9x higher RSS |

## 3. MAKO v4 240×70 TUI Engine Frame Latency (`tests/bench_tui_frame`)

- **Cell POD Layout:** `sizeof(Cell) = 24 B`, `alignof = 4`, `trivially_copyable = True`, `unique_obj_rep = True`
- **Grid:** `240×70` (`16,800` cells) × `1,000` frames (50 warmup) · **SLA (`incremental p95 <= 500 us`):** `PASS`

| Workload | Avg (us) | p50 (us) | p95 (us) | p99 (us) | Avg Emitted Bytes |
|---|---:|---:|---:|---:|---:|
| Full redraw (100% dirty) | 94.2 | 81.3 | **173.7** | 181.9 | 23627 |
| Incremental 5% (840 cells) | 28.9 | 27.0 | **40.5** | 42.9 | 2996 |
| Incremental 1% (168 cells) | 17.3 | 16.7 | **20.9** | 21.9 | 237 |
| Zero-diff (`memcmp` skip) | 6.9 | 6.8 | **7.7** | 9.8 | 0 |

---

*Note on `pi`:* `readlink -f $(command -v pi)` resolves to a 160-byte Node.js wrapper script (`cli.js`). The table transparently reports both the script size (`0.00* MB`) and the required Node.js binary + JS bundle footprint (`node` + `dist/`).

Reproduce with: `./bench/mako_bench/run_suite1_system.sh`
