<div align="center">

# MAKO Harness

### The Native C++20 Local AI Coding Agent & 24-bit Terminal IDE
**Engineered from scratch to pair with [CG/lab WarpGrid](https://github.com/cglab-public/warpgrid) — sustaining 98.9% KV Prefix-Cache hits and 256K local context on a 6 GiB GPU.**

[![CI](https://github.com/eduardopin/mako-harness/actions/workflows/ci.yml/badge.svg)](https://github.com/eduardopin/mako-harness/actions/workflows/ci.yml)
[![License: PolyForm Noncommercial 1.0.0](https://img.shields.io/badge/License-PolyForm%20Noncommercial%201.0.0-f59e0b.svg)](./LICENSE)
[![Commercial License](https://img.shields.io/badge/Commercial%20License-CG%2Flab-0ea5e9.svg)](./COMMERCIAL_LICENSE.md)
[![C++20 Native](https://img.shields.io/badge/C%2B%2B20-105K%20LOC%20%7C%200%20Node.js-10b981.svg)](#quick-start)
[![Built for WarpGrid](https://img.shields.io/badge/Recommended%20Engine-CG%2Flab%20WarpGrid-22d3ee.svg)](https://github.com/cglab-public/warpgrid)
[![Live Product Page](https://img.shields.io/badge/GitHub%20Pages-Live%20Interactive%20Demo-6366f1.svg)](https://eduardopin.github.io/mako-harness/)

[Live Interactive Page](https://eduardopin.github.io/mako-harness/) · [Releases (Linux x86_64 / arm64)](https://github.com/eduardopin/mako-harness/releases/latest) · [Technical Architecture](./docs/ARCHITECTURE.md) · [Security Policy](./SECURITY.md) · [Commercial Licensing](./COMMERCIAL_LICENSE.md)

</div>

---

> **Why your local 35B coding model feels slow usually isn't your GPU — it's your agent harness silently destroying your KV cache on every turn.**
>
> Cloud-first harnesses (Node.js / Python / Electron) mutate system prompts, shuffle tool definitions, dump raw 50 KB logs into history, and spin blindly on no-op shell loops. On local GPUs, a single prefix mutation turns a **1.3-second turn** into a **3-minute cold prefill stall**.
>
> **MAKO Harness** is a single **~105,000-line native C++20 binary** built for **Local AI** first: zero Node.js or Python runtime overhead, a 64-token-aligned immutable 3-zone `PrefixCacheGuardian`, a `<1.5 ms` 7-layer deterministic supervisor, Landlock + Seccomp-BPF sandboxing, and native telemetry/control integration with **[CG/lab WarpGrid](https://github.com/cglab-public/warpgrid)**.
>
> **If you care about fast, private, sovereign Local AI coding — drop a ⭐ Star on this repo and [CG/lab WarpGrid](https://github.com/cglab-public/warpgrid) to help more engineers escape cloud lock-in!**

---

## Built for [CG/lab WarpGrid](https://github.com/cglab-public/warpgrid) (Recommended Stack)

MAKO speaks OpenAI, Anthropic, Gemini, `llama.cpp`, vLLM, and Ollama out of the box — **but it is specially engineered and recommended to run with [CG/lab WarpGrid](https://github.com/cglab-public/warpgrid)**.

Together, **MAKO + CG/lab WarpGrid** form a tightly co-designed bare-metal C++20 Local AI stack that turns consumer hardware (even a **6 GiB RTX 4050 laptop** or a **32–128 GiB workstation**) into an autonomous **256K-context** engineering environment:

| Measured Capability (`RTX 4050 6 GiB` · `Qwen4-35B-A3B`) | Typical Cloud-First Harness | **MAKO Harness + CG/lab WarpGrid** |
|---|---|---|
| **Runtime Footprint** | Node.js / Python / Electron (300–800 MB RAM) | Single native **C++20** binary (~6 MiB idle RSS, zero Node/Python) |
| **Multi-Turn KV Prefix Reuse** | Mutates early messages/tool schemas, busting KV cache | 64-tok frozen Zone 1 + immutable `wire_suffix` → **98.9% hit rate** (237 rounds, `Mut: 0`) |
| **Warm Turn TTFT (7K–75K ctx)** | Re-prefills cold prompt (20s–227s stall) | **1.30s warm TTFT** (`15.6x` speedup via WarpGrid `RadixPrefixCache`) |
| **256K Context on 6 GiB VRAM** | Hardcoded 32K–64K cap or OOM | Auto-syncs WarpGrid **`262,144` ctx** (`Q4_1_G32+HOST`, **0 MiB KV VRAM**, **0 MiB swap**) |
| **Edit Decode Efficiency** | Forces model to reprint huge verbatim old-code blocks | **Hashline Protocol (`LINE#HH\|`)** saves **40–61% output tokens** with atomic drift rejection |
| **Runaway Loop Governance** | Burns 100 rounds on exit-0 shell greps | Live `LoopGuard` + **L1–L7 `SupervisorFunnel`** (`<1.5 ms p95`, **0 AI tokens**) |
| **Live Inference Observability** | Frozen spinner while server buffers tool JSON | Native `/status` + SSE `/v1/telemetry/stream` (`tool_json` bytes, HiCache blocks, VRAM, `CTX/EFF/TOT`) |
| **Execution Sandbox** | Unconfined host shell | Linux **Landlock + Seccomp-BPF** + Bubblewrap + CAS writes + Shadow Git checkpoints |

### Why MAKO Unlocks WarpGrid's Full Potential
1. **64-Token Block Alignment (`PrefixCacheGuardian`):** Zone 1 freezes system prompts and a compact sorted Deferred Tool Index on exact 64-token boundaries with per-block SHA-256 verification — matching WarpGrid's `RadixPrefixCache` and `--ssd-cache` tiers 1:1.
2. **Zero-Backpressure SSE Telemetry (`WarpGridTelemetryClient`):** Consumes WarpGrid's `GET /status` and `GET /v1/telemetry/stream` (`Last-Event-ID` reconnect) through a bounded 64-slot circular drop-buffer — MAKO **never** slows down GPU inference.
3. **Authenticated Control Plane (`WarpGridControlClient`):** Talks to WarpGrid over `AF_UNIX 0600` (`SO_PEERCRED` same-UID) or `Bearer`-authenticated HTTP (`slot_pin_prefix`, `slot_evict`, `submit_model_reload`, `submit_quant_switch`) and refuses unauthenticated HTTP control calls (CSRF/DNS-rebinding defense).
4. **HiCache-Aware Auto-Handoff (`WarpGridAdvisor` + L4 Supervisor):** Detects KV saturation (`>90%`), prefix-hit collapses, or NVMe tier thrashing in `<0.2 ms` (0 tokens) and triggers clean N2 handoffs *before* throughput degrades.

---

## How MAKO Works Under the Hood

Read the full engineering breakdown in **[docs/ARCHITECTURE.md](./docs/ARCHITECTURE.md)**.

```text
+-------------------------------------------------------------------------+
|  24-bit TUI (libvterm + Cockpit) | Headless CLI | MCP | ACP | Collie    |
+-------------------------------------------------------------------------+
|  AgentEngine (src/runtime/agent_loop.cpp)                               |
|   ├── PrefixCacheGuardian  Zone 1 Frozen (64t) | Zone 2 Append | Zone 3 |
|   ├── SupervisorFunnel     L1-L7 deterministic (<1.5 ms p95, 0 tokens)  |
|   │    ├── LinearRegex     RE2-style Thompson NFA + Lazy DFA (TTSR)     |
|   │    ├── LoopGuard       Exit-0 no-op + read-only spin template cap   |
|   │    └── mako-watchdog   L8 isolated AF_UNIX advisory-only SLM worker |
|   ├── Hashline Editor      LINE#HH| anchors (40-61% fewer decode tok)   |
|   ├── 3-Tier Compactor     N0 artifact offload -> N1 ledger -> N2 hand  |
|   ├── Harness² Engine      .mako/harness/ + Zone 3 EXPERIENCE.md        |
|   └── Storage & Sandbox    SQLite3 WAL DAG+FTS5 | Shadow Git | Landlock |
+-------------------------------------------------------------------------+
|  ★ CG/lab WarpGrid (Native v1 Telemetry + Control + 256K HiCache)       |
|    + llama.cpp | vLLM | Ollama | OpenAI | Anthropic | Gemini            |
+-------------------------------------------------------------------------+
```

### Core Engineering Pillars

- **3-Zone `PrefixCacheGuardian` (`src/core/cache_guardian.cpp`):** Freezes Zone 1 on 64-token boundaries, seals every completed turn's `Message::wire_suffix` in Zone 2, and offloads huge tool logs into `.mako/artifacts/` at ingestion time so warm turns only prefill the tiny Zone 3 tail.
- **7-Layer Deterministic `SupervisorFunnel` (`src/supervisor/supervisor_funnel.cpp`, mid-turn + end-of-turn inside `AgentEngine::run_turn()`):** Runs in **`<1.5 ms p95`** using **0 AI tokens** across TUI, headless `--prompt`, and `collie-serve`:
  - **L1:** Hard budgets, malformed tool JSON, dangerous shell patterns (`rm -rf /`, `curl | sh`, force push to `main`).
  - **L2:** FNV-1a/SHA-256 repeat detection, A-B-A-B edit/revert ping-pong detector, 4-gram Jaccard text loops, and `LoopGuard` read-only template spin caps.
  - **L3:** Weighted token burn rate, CUSUM progress-drift, and `<think>` runaway detection.
  - **L4:** Live CG/lab WarpGrid telemetry guard (`loop_stop_events`, cache hit collapse, KV >90%, NVMe thrash).
  - **L5:** Evidence Validator — catches hallucinated `"all tests pass"` / `"fixed"` claims against real exit codes and git diffs.
  - **L6:** Context Drift (BM25/Jaccard scope overlap + post-compaction checklist integrity).
  - **L7 → L8 (`mako-watchdog`):** Escalates ambiguous gray-zone trajectories to an isolated `AF_UNIX 0600` advisory-only CPU SLM worker that unloads after 600s idle and is structurally incapable of approving tools or killing processes.
- **ReDoS-Proof Linear-Time TTSR (`src/supervisor/ttsr_dfa.cpp`):** Thompson NFA + L1-cache-compact Lazy DFA (`<5 µs` per streaming chunk, guaranteed `O(N × M)` worst-case) for real-time Time-Traveling Stream Rules.
- **Hashline Edit Protocol (`src/core/hashline.cpp`):** References lines by 2-hex content anchors (`12#a4|...`) with optional SHA-12 mid-range drift checks — slashing local decode tokens by **40–61%**.
- **Sovereign SQLite3 WAL + Shadow Git (`src/storage/`):** Unified `.mako/mako.db` (DAG conversation branching with recursive CTE/LCA, `O(page)` byte-offset pagination for 100K+ turns, FTS5 BM25 cross-session search) plus an isolated `.mako/checkpoints.git` for instant 3-way restore (`FilesOnly`, `ConversationOnly`, `Both`) that never touches your real `.git/`.
- **24-bit Terminal Workbench & Detached Daemon (`src/tui/`, `src/daemon/`):** Embedded `libvterm` terminal, multi-space project tree, draggable chat scrollbars, side-by-side diff approval (`[a]`/`[r]`/`[A]`/`[z]`), inline `CTX`/`EFF`/`TOT` Cockpit bars, persistent `mako-daemon` PTY sessions, plus native **MCP**, **ACP** (Zed/JetBrains), **LSP**, and **Collie** remote wire.
- **Autonomous `--goal` Loop & Mandatory Sandboxed Verifier (`src/runtime/goal_runner.cpp`):** Runs an autonomous CLI edit → verify → repair loop (`--goal` / `--goal-verify`, plus interactive `/goal` in TUI) bounded on CLI by transactional SQLite caps (`--max-tokens`, post-request `--max-usd`, `--max-wall-sec`, `--max-verify-retries`), feeding Mingbird linear-time compiler/test diagnostics (`[ERROR_DIAGNOSTICS]`) back to the model while refusing `--no-sandbox` fail-closed.
- **Cost Provenance, A/B Harness Benchmarking & Safe Skill Drafts (`src/cli/cli_stats.cpp`, `src/core/harness_compare.cpp`, `src/ecosystem/skill_crystallize.cpp`):** `mako stats` tracks `measured`, `estimated`, and `unknown` token costs in SQLite (with post-failover endpoint provenance), `mako harness-compare` benchmarks two TOML harness configs head-to-head on the same prompt, and `mako skill crystallize` extracts redacted reusable skill drafts for human review.
- **Resilience & Declarative Governance (`src/runtime/policy_rules.cpp`, `src/runtime/provider_failover.cpp`, `src/runtime/speculative_reads.cpp`):** Restrictive `[policy]` path/command rules, safe pre-approval `HookAction::Rewrite` (max 1 rewrite, same tool, full post-rewrite re-validation), ordered `--fallback-endpoint` failover with a default-deny local→cloud privacy barrier, opt-in `--speculative-reads` during streaming, and daemon RSS telemetry (`src/daemon/daemon_rss.cpp`).
- **Defense-in-Depth Security ([SECURITY.md](./SECURITY.md), `src/runtime/sandbox_otel.cpp`, `src/runtime/shell_safety.cpp`):** Linux **Landlock + Seccomp-BPF** child confinement as primary kernel boundary, unified lexical shell safety classifier + **fail-closed headless `AUTO`** (`exit=3` without an interactive approver), opt-in Bubblewrap, CAS disk writes, symlink-escape rejection, automatic credential redaction, and OpenTelemetry/Langfuse JSONL trace export (`--trace`).

---

## Quick Start

### 1. Install Verified Linux Release Bundle (`x86_64` / `aarch64`)

Download the latest release tarball and `SHA256SUMS` from **[GitHub Releases](https://github.com/eduardopin/mako-harness/releases/latest)** (zero external `.so` dependencies, `<= 12 MiB` stripped):

```bash
sha256sum -c SHA256SUMS
tar -xzf warpgrid-mako-suite-*-linux-*.tar.gz
cd warpgrid-mako-suite-*-linux-*
./verify_bundle.sh && ./install.sh
```

### 2. Or Build from Source (Linux, C++20)

```bash
git clone https://github.com/eduardopin/mako-harness.git
cd mako-harness
make -j2 mako
python3 tests/journey_e2e.py .   # Run 40-check real-user E2E verification
```

### 2. Pair with [CG/lab WarpGrid](https://github.com/cglab-public/warpgrid) *(Recommended)*

Start **CG/lab WarpGrid** locally (e.g. `http://127.0.0.1:38471`), configure MAKO, and launch:

```bash
cp warp-harness.toml.example warp-harness.toml
# Edit warp-harness.toml -> set provider = "warpgrid" and your WarpGrid endpoint
./mako --config warp-harness.toml
```

### 3. Preview the 24-bit TUI Offline (No Model Required)

```bash
./mako --demo
```

### 4. Headless CLI, Autonomous `--goal`, Cost Provenance, MCP/ACP & Live Telemetry

```bash
./mako --prompt "Audit src/core/loop_guard.cpp for edge cases"   # Single headless turn
./mako --goal "Fix failing unit test" --goal-verify "ctest --output-on-failure" --max-tokens 60000 --max-wall-sec 180
./mako stats --json                                               # Measured / estimated / unknown cost provenance
./mako harness-compare --baseline a.toml --candidate b.toml --prompt "Summarize src/core" --json
./mako skill crystallize --name release-check                     # Export redacted draft skill for review
./mako mcp                                                        # Run as stdio MCP server
./mako acp                                                        # Run as ACP editor bridge (Zed/JetBrains)
./mako status-wg --endpoint http://127.0.0.1:38471                # Inspect live CG/lab WarpGrid telemetry
```

---

## Contributing & Community

Want to help shape the fastest native Local AI coding stack?

- **Star this repo** and **[CG/lab WarpGrid](https://github.com/cglab-public/warpgrid)** to support bare-metal Local AI engineering.
- Check **[CONTRIBUTING.md](./CONTRIBUTING.md)** for high-impact contribution areas (new local model adapters, WarpGrid telemetry widgets, 24-bit TUI themes, MCP/ACP/LSP bridges, cross-platform Windows/macOS builds, and deterministic tests).
- All PRs require accepting our **[Contributor License Agreement (CLA.md)](./CLA.md)**.

---

## Licensing (Source-Available Noncommercial + Commercial Dual License)

MAKO Harness is **source-available** software owned by **CG/lab (Eduardo José Pin)** and dual-licensed:

1. **Noncommercial Use (Free):** Licensed under the **[PolyForm Noncommercial License 1.0.0](./LICENSE)** (`SPDX: PolyForm-Noncommercial-1.0.0`).
   - **FREE for:** Personal projects, hobbyists, learning, open-source experimentation, universities, public research labs, charities, and noncommercial organizations.
   - **NOT PERMITTED without a Commercial License:** Any commercial use — including internal use at for-profit companies/startups, paid consulting or client work, CI/CD pipelines for commercial software, SaaS/managed hosting, OEM bundling, or selling forks/derivatives.
2. **Commercial & Enterprise Licensing:** All commercial, enterprise, OEM, distribution, and acquisition rights are **exclusively reserved by CG/lab (Eduardo José Pin)**. See **[COMMERCIAL_LICENSE.md](./COMMERCIAL_LICENSE.md)** or email `eduardo.pin@gmail.com` to request a commercial license.
3. **Contributor License Agreement:** Every contribution is accepted under **[CLA.md](./CLA.md)** so CG/lab maintains clean, unencumbered commercial ownership and relicensing rights.

---

<div align="center">

<sub>`#LocalAI` `#WarpGrid` `#MAKOHarness` `#CodingAgent` `#Cpp20` `#LocalLLM` `#OfflineAI` `#PrefixCache` `#TerminalIDE` `#MCP` `#ACP` `#AgentHarness` `#SovereignAI`</sub>

**Built with bare-metal C++20 by [CG/lab (Eduardo José Pin)](https://github.com/cglab-public/warpgrid)**

</div>
