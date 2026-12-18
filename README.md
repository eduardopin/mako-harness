# MAKO Harness

**Native C++20 Agentic IDE & Local AI Coding Harness — engineered from the ground up to pair with [WarpGrid](https://github.com/eduardopin/warpgrid).**

[![License: Elastic License 2.0](https://img.shields.io/badge/License-Elastic%202.0%20(Source--Available)-0ea5e9.svg)](./LICENSE)
[![Language: C++20](https://img.shields.io/badge/C%2B%2B-20%20Native-10b981.svg)](#build-from-source)
[![Website](https://img.shields.io/badge/Docs%20%26%20Landing-GitHub%20Pages-22d3ee.svg)](https://eduardopin.github.io/mako-harness/)

> **Live Product Page:** [eduardopin.github.io/mako-harness](https://eduardopin.github.io/mako-harness/)

Most coding agents assume infinite cloud budgets and mutate conversation prefixes on every turn, silently destroying KV prefix caches on local inference engines. **MAKO Harness** is a single native C++20 binary built for **Local AI** first: zero Node.js or Python runtime overhead, an immutable 3-zone prefix architecture that sustains **98.9% RadixPrefixCache hits** across 100+ tool rounds, live WarpGrid telemetry, and Landlock + Seccomp-BPF sandboxing by default.

---

## Why MAKO + WarpGrid Is the Fastest Local AI Coding Stack

Pairing **MAKO Harness** with **[WarpGrid](https://github.com/eduardopin/warpgrid)** turns consumer hardware (even a 6 GiB RTX 4050 laptop or a 32–128 GiB workstation) into an autonomous 256K-context coding environment:

| Capability | Typical Cloud-First Harness | MAKO Harness + WarpGrid |
|---|---|---|
| **Runtime footprint** | Node.js / Python + Electron (~300–800 MB RAM) | Single native C++20 binary, zero Node/Python runtime |
| **Multi-turn Prefix Cache** | Mutates early messages / tool lists, busting KV cache | Immutable 3-zone `PrefixCacheGuardian` + `wire_suffix` (**98.9% hit rate** across 237 rounds) |
| **Warm Turn TTFT (7K–75K ctx)** | Re-prefills 30–230s on cache miss | **1.30s warm TTFT** (`15.6x` speedup on WarpGrid RadixPrefixCache) |
| **256K Context on 6 GiB GPU** | OOM or aggressive lossy truncation | Auto-syncs WarpGrid `262,144` ctx (`Q4_1_G32+HOST`, **0 MiB KV VRAM**, **0 MiB swap**) |
| **Loop & Budget Governance** | Blindly burns 100 rounds on no-op shell commands | Live `LoopGuard` (exit-0 no-op + read-only spin template detector + graceful wrap-up) + L1–L7 Supervisor |
| **Live Telemetry Cockpit** | Static token guesses | Real-time inline bars (`CTX`, `EFF`, `TOT`), WarpGrid HiCache tier, VRAM, live `tool_json` streaming |
| **Execution Sandbox** | Unconfined host shell | Linux **Landlock + Seccomp-BPF** child confinement + CAS diff verification |

---

## Core Features

- **24-bit Terminal Workbench (`mako`)**: Multi-space project tree, draggable chat scrollbars (primary + split pane), syntax-highlighted Markdown & diff review (`[a]` accept / `[r]` reject / `[A]` accept all / `[z]` checkpoint restore), embedded `libvterm` terminal, and an inline-labeled live **Cockpit** (`CTX`, `EFF`, `TOT`, `Verdict`, `HiC`, `VRAM`).
- **Prefix-Cache-First Agent Loop**: Freezes Zone 1 on 64-token boundaries, stores per-turn suffixes immutably (`Message::wire_suffix`) so Turn 2+ never invalidates Turn 1's KV cache, and compresses oversized tool outputs into `.mako/artifacts/` at ingestion time.
- **Native WarpGrid Integration**: Live `/status` telemetry polling (`slots[0].parse_mode`, `tool_buf_bytes`, `kv_blocks_used`, `decode_tps`, `vram_used_mib`), bidirectional `max_seq_len` sync (up to 256K+), and HiCache-aware auto-handoff before KV saturation.
- **Active Loop Protection & L1–L7 Supervision**: Detects exact zero-effect repeats (even with `exit_code == 0`), catches rotating read-only shell spin loops (`cat | grep -c`), forces clean tool-free summaries at round caps, and counts only uncached compute tokens against L1 budgets.
- **Open Protocols & Multi-Provider Ready**: Speaks **MCP** (Model Context Protocol, both client and stdio server), **ACP** (Agent Client Protocol for Zed/JetBrains), SQLite FTS5 Sovereign Memory (`MakoStore`), and connects to **WarpGrid**, `llama.cpp`, vLLM, Ollama, OpenAI, Anthropic, Gemini, and OpenRouter.
- **Defense-in-Depth Security**: Landlock + Seccomp-BPF child confinement on Linux, symlink-escape rejection, compare-and-swap (CAS) disk writes, and automatic credential redaction in logs and traces.

---

## Quick Start

### 1. Build from Source (Linux, C++20)

```bash
git clone https://github.com/eduardopin/mako-harness.git
cd mako-harness
make -j2 mako
```

### 2. Connect to WarpGrid (Recommended Local AI Setup)

Start [WarpGrid](https://github.com/eduardopin/warpgrid) locally (default endpoint `http://127.0.0.1:38471`), copy the example config, and launch MAKO:

```bash
cp warp-harness.toml.example warp-harness.toml
./mako --config warp-harness.toml
```

### 3. Try the Interactive Demo (No Model Required)

```bash
./mako --demo
```

### 4. Headless CLI, MCP Server, and ACP Bridge

```bash
./mako --prompt "Audit src/core/loop_guard.cpp for edge cases"   # Single headless turn
./mako mcp                                                        # Run as stdio MCP server
./mako acp                                                        # Run as ACP editor bridge
./mako status-wg --endpoint http://127.0.0.1:38471                # Inspect live WarpGrid telemetry
```

---

## Architecture Overview

```text
+-------------------------------------------------------------------+
|  MAKO 24-bit TUI / Headless CLI / MCP / ACP / Collie Remote Wire  |
+-------------------------------------------------------------------+
|  AgentEngine (src/runtime/agent_loop.cpp)                         |
|   ├── PrefixCacheGuardian  (Zone 1 frozen | Zone 2 append-only)   |
|   ├── LoopGuard            (exit-0 no-op + read-only spin cap)    |
|   ├── ThreeTierCompactor   (N0 offload -> N1 prune -> N2 handoff) |
|   ├── SupervisorFunnel     (L1-L7 safety, burn & drift telemetry) |
|   └── Sandbox + CAS Tools  (Landlock + Seccomp-BPF + checkpoints) |
+-------------------------------------------------------------------+
|  Providers: WarpGrid (Native 256K HiCache) | OpenAI | Anthropic   |
|             llama.cpp / vLLM / Ollama / OpenRouter / Gemini       |
+-------------------------------------------------------------------+
```

---

## License (Source-Available)

MAKO Harness is licensed under the **[Elastic License 2.0 (ELv2)](./LICENSE)** — Copyright (c) 2026 Eduardo Pin.

- **You CAN:** download, inspect, build, modify, and run MAKO Harness freely for personal projects, research, and internal business development.
- **You CANNOT:** fork and sell MAKO Harness, sublicense it as a commercial product, offer it as a hosted/managed competing service, or strip license/copyright notices without a commercial license from the author.
- Contributions are accepted under the CLA terms in [CONTRIBUTING.md](./CONTRIBUTING.md), allowing the maintainer to keep licensing consistent across future releases.
