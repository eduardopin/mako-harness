# Contributing to MAKO Harness

We welcome engineers, systems programmers, TUI enthusiasts, and Local AI researchers who want to build the fastest native C++20 coding agent harness on Earth.

---

## Licensing & Mandatory CLA

MAKO Harness is **source-available** under the **[PolyForm Noncommercial License 1.0.0](./LICENSE)** (free for personal, hobby, academic, and noncommercial use; commercial use requires a license from **CG/lab (Eduardo José Pin)** — see [COMMERCIAL_LICENSE.md](./COMMERCIAL_LICENSE.md)).

**Every Pull Request requires acceptance of our [Contributor License Agreement (CLA.md)](./CLA.md).**
By submitting a PR, you grant CG/lab (Eduardo José Pin) a perpetual, irrevocable, transferable license to distribute and commercially relicense your contribution while keeping your authorship in Git history. Please check the CLA box in the Pull Request template when opening a PR.

---

## High-Impact Areas to Contribute

Looking for a great first PR? Here are areas where community contributions shine:

- **Provider Adapters & Model Quirks** (`src/runtime/provider.cpp`, `src/core/model_catalog.cpp`): Native tool-call parsing and reasoning-tag handling for new local models (Qwen, DeepSeek, Llama, Gemma, Mistral).
- **CG/lab WarpGrid Deep Telemetry** (`src/warpgrid/telemetry_client.cpp`): New HiCache / multi-NVMe / multi-GPU metrics surfaced in the live TUI Cockpit.
- **24-bit TUI Themes & Ergonomics** (`src/tui/themes.cpp`, `src/tui/widgets_*.cpp`): Additional high-contrast themes, keyboard navigation polish, and terminal emulator compatibility.
- **MCP / ACP / LSP Ecosystem** (`src/runtime/mcp_runtime.cpp`, `src/runtime/protocols.cpp`, `src/runtime/lsp_client.cpp`): Editor integrations (Zed, Neovim, JetBrains) and MCP server tooling.
- **Deterministic Tests & Benchmarks** (`tests/`, `bench/`): ReDoS torture tests for TTSR, PrefixCacheGuardian invariants, LoopGuard edge cases, and Windows/macOS portability.

---

## Local Build & Test Workflow

### Prerequisites
- C++20 compiler (`g++ >= 11` or `clang++ >= 14`)
- `make` or `cmake`, `libcurl` / OpenSSL headers, `pthreads`

### Build & Run Tests

```bash
# 1. Fork https://github.com/eduardopin/mako-harness and create a focused branch
git checkout -b feat/your-improvement

# 2. Build the core binary (zero Node.js / Python dependencies)
make -j2 mako

# 3. Build and run deterministic C++20 test suites
make -j2 tests/test_b4_tui tests/test_p0_disk_tools tests/test_f3a_supervisor_suite2
./tests/test_b4_tui
./tests/test_p0_disk_tools
./tests/test_f3a_supervisor_suite2

# 4. Smoke-test the interactive 24-bit TUI without a model
./mako --demo
```

---

## Engineering Standards

1. **Zero bloated runtimes:** Keep the core binary pure C++20 — do not introduce Node.js, Python, or Electron runtime dependencies into `mako`.
2. **Never break Zone 1 / Zone 2 KV prefix stability:** Any change to prompt serialization (`src/core/cache_guardian.cpp`, `src/runtime/agent_loop.cpp`) must preserve 64-token alignment and immutable `wire_suffix` semantics.
3. **Deterministic, offline-runnable tests:** Unit tests must pass without calling external paid APIs.
4. **Keep PRs focused:** One logical change per PR, clear before/after benchmarks if touching hot paths (`ttsr_dfa.cpp`, `supervisor_funnel.cpp`, `tokenizer.cpp`).

---

## Security Disclosures

If you find a security vulnerability (Landlock/Seccomp bypass, symlink escape, command injection, credential leak, or `AF_UNIX` peer-cred issue), **do not open a public issue**. Report it privately via GitHub Security Advisories or email `eduardo.pin@gmail.com`.
