# MAKO Harness — Technical Architecture Deep Dive

**MAKO Harness** is a ~105,000-line pure **C++20** native coding agent runtime, 24-bit terminal IDE, detached daemon, and deterministic supervision engine built by **CG/lab (Eduardo José Pin)**.

Most coding agents are thin Node.js or Python scripts wrapping cloud APIs. They assume near-infinite cloud prefill throughput, mutate prompt prefixes between turns, dump raw 50 KB logs into context, and rely on another LLM call to detect loops. On **Local AI** hardware, every one of those shortcuts turns a 1-second turn into a 3-minute stall.

MAKO was engineered from first principles to run **deterministically, offline-first, and natively paired with [CG/lab WarpGrid](https://github.com/cglab-public/warpgrid)**.

---

## System Topology

```text
+=============================================================================+
|  FRONTENDS & WIRE PROTOCOLS                                                 |
|  • mako (24-bit TUI + libvterm + inline Cockpit)    • mako --prompt (CLI)   |
|  • mako mcp (stdio MCP Server & Client)             • mako acp (Zed/JB)     |
|  • mako-dash (GTK live monitor)                     • Collie remote wire    |
+======================================+======================================+
                                       |
+======================================v======================================+
|  AGENT RUNTIME & DETERMINISTIC CONTROL PLANE (src/core, src/runtime)        |
|  ┌──────────────────────┐ ┌─────────────────────┐ ┌───────────────────────┐ |
|  │ PrefixCacheGuardian  │ │   LoopGuard + L1-L7 │ │  3-Tier Compactor     │ |
|  │ Zone 1 Frozen (64t)  │ │   SupervisorFunnel  │ │  N0 Offload (0 tok)   │ |
|  │ Zone 2 Append-Only   │ │   <1.5ms p95, 0 tok │ │  N1 Ledger Snapshot   │ |
|  │ Zone 3 Dynamic Tail  │ │   Linear-Time TTSR  │ │  N2 HiCache Handoff   │ |
|  └──────────────────────┘ └──────────┬──────────┘ └───────────────────────┘ |
|  ┌──────────────────────┐            │ Gray-zone  ┌───────────────────────┐ |
|  │ Hashline CAS Editor  │            │ [0.4,0.7]  │  Harness² Engine      │ |
|  │ LINE#HH| (40-61%     │            v            │  .mako/harness/       │ |
|  │ output token saving) │ ┌─────────────────────┐ │  EXPERIENCE.md (Z3)   │ |
|  └──────────────────────┘ │ mako-watchdog (L8)  │ │  Worktree Subagents   │ |
|                           │ Isolated AF_UNIX    │ └───────────────────────┘ |
|                           │ Advisory-Only SLM   │                           |
|                           └─────────────────────┘                           |
+======================================+======================================+
                                       |
         +-----------------------------+-----------------------------+
         |                                                           |
+========v========================+     +============================v========+
| STORAGE & EXECUTION SANDBOX     |     | NATIVE INFERENCE & TELEMETRY        |
| • MakoStore (SQLite3 WAL + FTS5)|     | ★ CG/lab WarpGrid (Recommended)     |
|   DAG tree + byte pagination    |     |   - GET /status + SSE stream        |
| • Shadow Git (.mako/checkpoints)|     |   - Authenticated AF_UNIX / Bearer  |
|   3-way restore, zero .git touch|     |   - 64-tok RadixPrefixCache sync    |
| • Landlock + Seccomp-BPF + Bwrap|     |   - 262K ctx (Q4_1_G32+HOST)        |
| • mako-daemon (epoll + PTY)     |     | • OpenAI / Anthropic / Gemini /     |
| • OTel/Langfuse JSONL + Redact  |     |   llama.cpp / vLLM / Ollama         |
+=================================+     +=====================================+
```

---

## 1. Three-Zone `PrefixCacheGuardian` (98.9% KV Cache Hit Rate)

**Source:** [`include/harness/cache_guardian.hpp`](../include/harness/cache_guardian.hpp), [`src/core/cache_guardian.cpp`](../src/core/cache_guardian.cpp)

Local inference engines such as **CG/lab WarpGrid** store key-value attention states in a **RadixPrefixCache** tree (64-token blocks across GPU VRAM, host RAM, and NVMe SSD via `--ssd-cache`). Mutating even a single byte in token #120 invalidates the entire remaining KV cache (e.g., 75,000 tokens), forcing a multi-minute cold prefill.

MAKO enforces a strict three-zone wire layout with per-block **SHA-256 verification**:

1. **Zone 1 — Frozen Static Prefix (64-token aligned):**
   - Contains the system prompt plus a **Deferred Tool Index** (compact deterministic sorted 1-line tool summaries rather than re-injecting bloated JSON schemas).
   - Padded/aligned to `block_alignment` (default `64` tokens, matching WarpGrid's RadixPrefixCache blocks).
   - Verified on every round via per-block SHA-256 hashes; `strict_freeze = true` rejects silent prefix mutations and allows sub-agents to share the exact same Zone 1 prefix blocks.
2. **Zone 2 — Strictly Append-Only History:**
   - Every completed turn stores its exact serialized suffix in `Message::wire_suffix`, guaranteeing Turn 1's wire bytes remain bit-identical on Turn 200.
   - Oversized tool outputs are compressed and offloaded to `.mako/artifacts/<sha12>.txt` **at ingestion time** — before they ever enter Zone 2 — so history never needs destructive mid-stream rewriting.
3. **Zone 3 — Dynamic Tail:**
   - Holds only the latest tool output, situational `EXPERIENCE.md` hints, `LoopGuard` nudges, or graceful wrap-up directives.
   - Only this tiny tail (~64–500 tokens) is prefilled on warm turns.

**Measured result on CG/lab WarpGrid (RTX 4050 6 GiB, Qwen4-35B-A3B):**
- **98.9% RadixPrefixCache hit rate** across 237 consecutive tool rounds (`Mut: 0`).
- **1.30s warm TTFT** vs. cold prefill stalls (`15.6x` speedup).

---

## 2. Co-Engineered Integration with CG/lab WarpGrid

**Source:** [`include/warpgrid/telemetry_client.hpp`](../include/warpgrid/telemetry_client.hpp), [`src/warpgrid/telemetry_client.cpp`](../src/warpgrid/telemetry_client.cpp)

While MAKO works with `llama.cpp`, vLLM, Ollama, OpenAI, Anthropic, and Gemini, it is **specifically engineered as the reference harness for [CG/lab WarpGrid](https://github.com/cglab-public/warpgrid)** via WarpGrid's native v1 telemetry and control contract (`schema_version: 1`):

- **Zero-Backpressure Read-Only Telemetry (`WarpGridTelemetryClient`):**
  - Polls `GET /status` and consumes `GET /v1/telemetry/stream` (SSE with `Last-Event-ID` automatic reconnect).
  - Uses a **bounded circular drop-buffer (default capacity 64)**: if the UI slows down, oldest telemetry frames are dropped so MAKO **never stalls or backpressures WarpGrid inference**.
  - Surfaces live `slots[0].parse_mode`, `tool_buf_bytes`, `kv_blocks_used`, `decode_tps`, HiCache tier occupancy, and `vram_used_mib` directly inside the TUI Cockpit.
- **Bidirectional 256K Context Sync:**
  - Automatically detects WarpGrid's active `max_seq_len` (e.g., `262,144` tokens running `Q4_1_G32+HOST` with **0 MiB KV VRAM** and **0 MiB host swap** on a 6 GiB GPU) and adjusts compaction/handoff ceilings dynamically.
- **Authenticated Control Plane (`WarpGridControlClient`):**
  - Connects via private `AF_UNIX` socket (`warpgrid-ctrl.sock`, enforcing `0600` permissions + `SO_PEERCRED` same-UID) or HTTP with mandatory non-empty `Authorization: Bearer <token>`.
  - Explicitly **refuses unauthenticated HTTP control requests** (preventing CSRF and DNS-rebinding attacks against local inference servers).
  - Supports `slot_pin_prefix`, `slot_evict`, `submit_model_reload`, `submit_quant_switch`, and `query_job`.
- **Zero-Token Decision Engine (`WarpGridAdvisor`):**
  - Evaluates `WarpGridSnapshot` in **`< 0.1 ms`** with graceful offline noop fallback, triggering HiCache-aware N2 handoff *before* KV saturation or NVMe tier thrashing.

---

## 3. Seven-Layer Deterministic `SupervisorFunnel` & `LoopGuard`

**Source:** [`include/supervisor/supervisor_funnel.hpp`](../include/supervisor/supervisor_funnel.hpp), [`include/harness/loop_guard.hpp`](../include/harness/loop_guard.hpp)

Instead of burning extra LLM tokens to police a runaway agent, MAKO executes a **7-layer deterministic C++20 supervision pipeline** in **`< 1.5 ms p95`** with **0 AI tokens** directly inside `AgentEngine::run_turn()` — running **mid-turn** (after every tool round across TUI, headless `--prompt`, and `collie-serve`) as well as at turn close:

| Layer | Latency | Responsibility |
|---|---|---|
| **L1 — FSM & Hard Rules** | `< 0.01 ms` | Turn, wall-clock, uncached-token, and USD caps; malformed tool JSON; dangerous shell rules (`rm -rf /`, `curl \| sh`, force-push to `main`, credential exfiltration). |
| **L2 — Heuristics & Hashes** | `< 0.10 ms` | FNV-1a/SHA-256 `(tool, canonical_args)` repeat detector; **A-B-A-B edit/revert ping-pong** cycle detector; 4-gram Jaccard text loop guard (`>= 0.85`); `LoopGuard` exact identical-call/identical-output wrap-up (`<= 4` rounds) and rotating read-only shell template spin caps (`grep -c "a"` / `grep -c "b"` collapse to one template). |
| **L3 — Statistical Burn** | `< 0.05 ms` | Weighted burn rate (`1.25W / 0.1R / 5O`), CUSUM drift of `Δtokens / Δprogress`, and `<think>` reasoning runaway detection. |
| **L4 — WarpGrid Telemetry** | `< 0.20 ms` | Monitors WarpGrid `loop_stop_events`, prefix-cache hit collapse (`> 25 pts`), sustained KV occupancy `> 90%`, and NVMe tier thrashing. |
| **L5 — Evidence Validator** | `< 0.80 ms` | Cross-checks assistant completion claims (`"all tests pass"`, `"fixed"`, `"testes passaram"`, `"corrigido"`) against real ground truth (`exit_code`, `last_test_after_last_edit` invalidated on every subsequent edit, lexical `argv[0]`/subcommand verification matcher rejecting `echo pytest`, `touch verify.tmp`, `||`, pipes, and trailing non-verify segments). |
| **L6 — Context Drift** | `< 0.50 ms` | BM25/Jaccard lexical overlap between objective/allowed-scope and modified file paths, plus post-compaction acceptance-checklist drop detection. |
| **L7 — Risk × Ambiguity Gate** | `< 0.05 ms` | Hard hits act immediately (`< 1 ms`), emitting live `[supervisor][mid-turn]` notices, injecting `[MAKO:SUPERVISOR]` directives, and forcing wrap-up on `Block`; non-critical warnings enforce cooldown (`>= 3 turns / 15s`); gray-zone scores `[0.40, 0.70]` emit `EscalateL8` for opt-in `mako-watchdog` integration. |

Also built in: `ShadowModeRecorder` (append-only `shadow_decisions.jsonl`), fixed-schema numeric `FeatureVector` export for tabular LogReg/GBDT training, confusion matrices (`Precision/Recall/FPR/F1`), and latency histograms (`p50/p95/p99 µs`).

---

## 4. Linear-Time TTSR Engine (ReDoS-Proof Stream Rules)

**Source:** [`include/supervisor/ttsr_dfa.hpp`](../include/supervisor/ttsr_dfa.hpp), [`src/supervisor/ttsr_dfa.cpp`](../src/supervisor/ttsr_dfa.cpp)

MAKO's **Time-Traveling Stream Rules (TTSR)** intercept streaming model tokens in real time to inject targeted reminders or catch forbidden patterns without backtracking:

- Implements an RE2-style **Thompson NFA + L1-cache-compact Lazy DFA** (`int16_t` SoA transition table with byte equivalence-class compression and exact ground-state first-byte fast-skip).
- **Mathematically immune to ReDoS / catastrophic backtracking**: worst-case **`O(N × M)`** guaranteed (`< 5 µs` per 64–256 B chunk; ReDoS torture inputs complete in `< 1 ms`).
- Stateful `feed_chunk(std::string_view)` fires each rule at most once per session and resets cleanly on handoff.

---

## 5. On-Demand Isolated `mako-watchdog` (L8 Advisory Process)

**Source:** [`include/watchdog/watchdog_worker.hpp`](../include/watchdog/watchdog_worker.hpp), [`src/watchdog/watchdog_worker.cpp`](../src/watchdog/watchdog_worker.cpp)

When L7 hits an ambiguous gray-zone trajectory, MAKO can consult an **isolated OS worker process (`mako-watchdog`)**:

- **Zero idle RAM footprint:** Communicates over a private `AF_UNIX 0600` socket (`O_NOFOLLOW`, `0700` private dir, exclusive `flock`, `SO_PEERCRED` UID verification). After `600s` idle on `epoll_wait`, it unloads its model and exits so MAKO's base RSS stays ~6 MiB.
- **Pluggable CPU SLM Seam (`CpuSlmBackend` / `libwarpgrid_cpu`):** Scores 1-token logits (`p_ok`, `p_warn`, `p_stop`, `cause_code`, `micro_suggestion <= 8 words`) with Decision 2A hysteresis (`p_stop >= 8/9` or 2 consecutive WARNs).
- **Structural Anti-Prompt-Injection Invariant:**
  - The `WatchdogVerdict` enum contains **only** `AdvisoryOk`, `AdvisoryWarn`, and `AdvisoryRequestPause` — it is structurally impossible for the watchdog to approve a tool, edit a file, or kill a process (`advisory_only = true`, `can_approve = false`, `can_kill = false`).
  - Untrusted agent/tool traces are sanitized and framed inside `<untrusted_agent_trace>...</untrusted_agent_trace>` before scoring.

---

## 6. Hashline Edit Protocol (40–61% Output Token Savings)

**Source:** [`include/harness/hashline.hpp`](../include/harness/hashline.hpp), [`src/core/hashline.cpp`](../src/core/hashline.cpp)

Traditional coding agents force the LLM to regenerate huge blocks of existing "old code" just to change three lines — burning slow local decode tokens and inviting whitespace-mismatch errors.

MAKO annotates read file lines with canonical 2-hex-character content hashes:

```text
12#a4|int x = 1;
13#f0|int y = compute(x);
```

Edits reference compact anchors (`LINE#HH`) via `ReplaceRange`, `InsertAfter`, or `DeleteRange`, with optional 12-hex SHA-256 `expected_range_sha12` mid-range drift verification:
- Saves **40–61% output decode tokens** on file edits.
- Atomically rejects stale or drifted lines and returns surgical refreshed `LINE#HH|` context.

---

## 7. Three-Tier Deterministic Compactor

**Source:** [`include/harness/compactor.hpp`](../include/harness/compactor.hpp), [`src/core/compactor.cpp`](../src/core/compactor.cpp)

1. **Tier N0 — Deterministic Tool Output Pruning (0 LLM tokens):** Large tool outputs are externalized to `.harness/artifacts/<sha12>.txt` with compact inline pointers.
2. **Tier N1 — Ground Truth Ledger Snapshot:** Sovereign factual ledger (edited files, verified decisions, test outcomes) takes precedence over conversational narrative.
3. **Tier N2 — HiCache-Aware Silent Auto-Handoff:** Triggered proactively before effective context or WarpGrid HiCache saturates; writes structured handoff state (`.mako/handoffs/`) and verifies live Git branch + `HEAD` SHA on pickup.

---

## 8. Unified `MakoStore` (SQLite3 WAL) & Isolated Shadow Git

**Source:** [`include/storage/mako_store.hpp`](../include/storage/mako_store.hpp), [`include/storage/shadow_git.hpp`](../include/storage/shadow_git.hpp)

- **`MakoStore` (`.mako/mako.db`):** Single SQLite3 WAL database (`0600` permissions) unifying:
  - **DAG Conversation Tree** (`parent_id`, `fork_from`, recursive CTE branch traversal and lowest common ancestor).
  - **Byte-Offset Pagination** (`O(page)` streaming reads across 100K+ turn sessions).
  - **Trigger-Synced FTS5 Search** (cross-session BM25-ranked snippets).
  - **Atomic Hard Goal Budgets** (tokens / USD / wall-clock enforcement).
- **Isolated Shadow Git (`.mako/checkpoints.git`):**
  - Uses `GIT_DIR` + `GIT_WORK_TREE` completely isolated from the user's real `.git/` directory, index, and `HEAD`.
  - Supports 3-way instant restoration: `FilesOnly`, `ConversationOnly`, or `Both` (atomically restoring disk files and forking the conversation DAG).

---

## 9. Modular Harness² & Worktree Subagents

**Source:** [`include/harness/harness2.hpp`](../include/harness/harness2.hpp), [`include/harness/worktree_subagent.hpp`](../include/harness/worktree_subagent.hpp)

- **8-File Workspace Harness (`.mako/harness/`):** `system_prompt.md`, `guardrails.md`, `memory.md`, `tool_guidance.md`, `EXPERIENCE.md`, `subagents.json`, `scripts/`, `plugins/`.
- **Situational `EXPERIENCE.md` Retrieval:** Zero-token deterministic keyword matching injects relevant workspace lessons into **Zone 3** — keeping Zone 1's KV prefix 100% frozen.
- **Isolated Git Worktree Subagents:** Specialist agents (`research`, `architect`, `coder`, `verifier`, or custom personas in `subagents.json`) execute in isolated worktrees while sharing Zone 1's cached prefix.

---

## 10. Defense-in-Depth Security, Detached Daemon & Open Protocols

**Source:** `src/runtime/sandbox_kernel.cpp`, `src/runtime/sandbox_otel.cpp`, `src/runtime/shell_safety.cpp`, `src/daemon/`, `src/runtime/mcp_runtime.cpp`, `src/runtime/protocols.cpp`, `src/tui/`, [SECURITY.md](../SECURITY.md)

- **OS Confinement & Platform Support Tiers:** **Linux (`x86_64` and `aarch64`) is Tier-1**, enforcing **Landlock + Seccomp-BPF** child process sandboxing by default, opt-in Bubblewrap isolation, unified lexical shell safety classification (`shell_safety.cpp`) with **fail-closed headless `AUTO`** (`exit=3` when no interactive approver is attached), symlink-escape rejection, compare-and-swap (CAS) file patching, and automatic credential redaction in logs and `--trace` OpenTelemetry/Langfuse JSONL traces. macOS and Windows builds are currently **Tier-2 experimental** (no kernel sandboxing yet; Windows streaming subprocess/HTTP helpers are not yet at Linux parity).
- **Detached `mako-daemon`:** `epoll` + `signalfd` daemon with persistent PTY sessions over `AF_UNIX` (`0700`/`0600`), surviving terminal disconnects, paired with `mako-dash` (GTK monitor) and a 24-bit TUI embedding `libvterm`.
- **Open Ecosystem Protocols:** Native **MCP** (both client and `mako mcp` stdio server), **ACP** (`mako acp` for Zed, JetBrains, and ACP-compatible editors), **LSP** diagnostics client, and **Collie** durable remote wire.

---

## 11. Autonomous Goal Loops, Governance, Failover & Provenance (v4.5)

**Source:** `src/runtime/goal_runner.cpp`, `src/core/diagnostics.cpp`, `src/runtime/policy_rules.cpp`, `src/runtime/provider_failover.cpp`, `src/runtime/speculative_reads.cpp`, `src/core/harness_compare.cpp`, `src/ecosystem/skill_crystallize.cpp`, `src/cli/cli_stats.cpp`, `src/daemon/daemon_rss.cpp`

- **Autonomous CLI `--goal` / `--goal-verify` (`goal_runner.cpp`, plus interactive TUI `/goal`):** Snapshots options before any model or hook runs, enforces atomic SQLite `goals` spend caps on CLI (`--max-tokens`, post-request `--max-usd` settled before any tool/write/retry, `--max-wall-sec`, `--max-verify-retries`), feeds linear-time `[ERROR_DIAGNOSTICS]` (`diagnostics.cpp`) back into repair turns, and **unconditionally enforces Landlock + Seccomp-BPF** on `--goal-verify` (failing closed on `--no-sandbox`).
- **3-Failure Repeat Cutoff & Poll Guard (`loop_guard.cpp`):** Blocks commands/tools that fail repeatedly (3 failures -> deterministic wrap-up) while allowing bounded polling tools without false positives.
- **Declarative `[policy]` & Safe `HookAction::Rewrite` (`policy_rules.cpp`, `tools_registry.cpp`):** Supports restrictive `path_deny` / `command_deny` workspace policies (cannot loosen built-in safety) and pre-approval argument rewrites capped at 1 rewrite on the same tool with full post-rewrite policy, symlink, and shell-safety re-validation plus SHA-256 audit logs.
- **Safe Provider Failover & Speculative Reads (`provider_failover.cpp`, `speculative_reads.cpp`):** `--fallback-endpoint` allows a single pre-emission failover on transient errors (`429/500/502/503/504`, connection/timeout), enforcing a **default-deny local→cloud privacy barrier** unless `--allow-cloud-failover` is explicitly set, stripping primary API keys on failover, and stamping per-round failover endpoint provenance (`failover:<host[:port]>`) into `UsageStats` for accurate `--max-usd` caps and `mako stats`. Opt-in `--speculative-reads` pre-executes eligible read-only workspace tools while streaming and discards speculative results on truncation, cancellation, or error.
- **Cost Provenance, Harness² A/B & Safe Skill Drafts (`cli_stats.cpp`, `harness_compare.cpp`, `skill_crystallize.cpp`, `daemon_rss.cpp`):** `mako stats` separates `measured_usd`, `estimated_usd`, and `unknown_cost_tokens` in SQLite; `mako harness-compare` runs side-by-side TOML harness evaluations; `mako skill crystallize` saves redacted draft skills into `.mako/skills-drafts/` for human review; `mako-daemon` reports live RSS telemetry.

---

## Codebase Map

| Directory | Role |
|---|---|
| `src/core/`, `include/harness/` | `PrefixCacheGuardian`, `LoopGuard`, `Diagnostics`, `HarnessCompare`, `ThreeTierCompactor`, `Hashline`, `Harness2`, `FastTokenizer`, `Cockpit`, `AgentBus`, `Spaces`, `Config` |
| `src/runtime/` | Modular runtime (`<= 1,500` LOC per file): `agent_loop*.cpp`, `goal_runner.cpp`, `policy_rules.cpp`, `provider_failover.cpp`, `speculative_reads.cpp`, `tools_*.cpp`, `shell_safety.cpp`, `sandbox_kernel.cpp` + `sandbox_otel.cpp`, `cli_providers*.cpp`, `mcp_*.cpp`, `protocols*.cpp`, `lsp_*.cpp`, `memory*.cpp`, `worktree_subagent.cpp`, `hooks*.cpp`, `collie_*.cpp` |
| `src/warpgrid/`, `include/warpgrid/` | Native **CG/lab WarpGrid** v1 Telemetry (`GET /status`, SSE), Authenticated Control (`AF_UNIX`/`Bearer`), and `WarpGridAdvisor` |
| `src/supervisor/`, `include/supervisor/` | L1–L7 `SupervisorFunnel` (mid-turn + end-of-turn), `LinearRegex` (TTSR Thompson NFA + Lazy DFA), `ShadowModeRecorder` |
| `src/watchdog/`, `include/watchdog/` | Standalone `mako-watchdog` process (L8 advisory-only `CpuSlmBackend` + tabular baseline; opt-in worker) |
| `src/storage/`, `include/storage/` | `MakoStore` (SQLite3 WAL + DAG + FTS5 + `turn_costs` + `goals`) and `ShadowGit` 3-way checkpoint tracker |
| `src/ecosystem/` | Safe Hermes `skill_crystallize.cpp` draft extractor, skills/agents discovery, model catalog |
| `src/tui/`, `include/tui/` | 24-bit TrueColor TUI workbench, inline Cockpit bars, draggable scrollbars, diff review, embedded `libvterm` |
| `src/daemon/`, `include/daemon/` | Detached `mako-daemon` (`epoll`, `signalfd`, `PtyManager`, `daemon_rss.cpp`, IPC protocol) |
| `src/dash/` | `mako-dash` native GTK live dashboard |
| `src/cli/` | `mako` entrypoint, headless CLI, subcommands (`mcp`, `acp`, `stats`, `harness-compare`, `skill crystallize`, `status-wg`, `collie-serve`, `--goal`, `--demo`), and modular TUI wiring (`tui_wiring_{core,session,commands,integrations,callbacks,collie}.cpp`, each `<= 1,500` LOC) |
| `tests/`, `bench/` | Deterministic offline C++20 unit suites (`50+` Make/CTest targets including `test_v45_wave1/2/3`), `tests/journey_e2e.py` (40-check live binary E2E), packaging gates, and hot-path benchmarks |
