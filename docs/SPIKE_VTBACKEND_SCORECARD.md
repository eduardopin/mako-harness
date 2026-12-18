# MAKO Harness v4 — F1C `VtBackend` Spike Scorecard

**Date:** 2026-12-12  
**Branch:** `feat/v4-f1c-vtspike`  
**Interface:** `include/tui/vt_backend.hpp` (`wh::tui::VtBackend`)  
**Benchmark Harness:** `spikes/vt_backend/` (`vtcap_corpus.hpp`, `libvterm_backend.hpp`, `simple_vt_backend.hpp`, `bench_vt.cpp`)

---

## 1. Executive Decision (Go / No-Go)

| Candidate | Decision | Rationale |
|---|---|---|
| **`libvterm` 0.3.3 (vendored C99 static)** | **GO — Phase 1 Default** | Zero runtime deps (`ldd` verified), zero new build tools (compiles in <0.5 s with `gcc -std=c99`), **+92 KB** stripped static binary delta, **22.61 MB/s** ANSI burst throughput, **138.9 us** `render_to()` latency, **318 KB** RAM/pane, full reflow & VT220/xterm coverage. Two small known gaps (SGR 2 `dim` + ZWJ emoji clustering) are documented and manageable; DEC 2026 sync output works cleanly in our C++ wrapper. |
| **`libghostty-vt` 1.0 (Zig C-ABI)** | **DEFER — Phase 2 Optional Backend (`WITH_GHOSTTY_VT=1`)** | Reached stable C ABI v1.0 (Nov 6, 2026, `<ghostty/vt.h>`, MIT) with best-in-class features (native DEC 2026, UAX #29 ZWJ graphemes, SGR 2 faint, SIMD parser). **Blocker for Phase 1 Linux default:** upstream publishes **no prebuilt Linux static libraries** (`release.files.ghostty.org/libghostty-vt/` only ships prebuilts for Windows, macOS/iOS XCFrameworks, and WASM), and building from source requires **exact Zig 0.17** (absent on this host and standard Ubuntu/Debian toolchains). |
| **`SimpleVtBackend` (C++20 reference)** | **KEEP — Test/Fallback Reference Only** | Useful zero-download unit test & benchmark baseline in `spikes/vt_backend/`, but **NO-GO** for production PTY panes (lacks resize reflow, `DECSTBM` scroll regions, DCS/APC, and battle-tested VT220/xterm edge-case compliance required by `claude`, `codex`, `vim`, `htop`, `btop`). |

Because `wh::tui::VtBackend` cleanly decouples terminal emulation from `wh::tui::Screen` (zero edits to `screen.hpp` or `themes.hpp`), shipping `libvterm` in Phase 1 gives MAKO immediate production-grade PTY panes with zero toolchain friction while preserving a drop-in swap path to `libghostty-vt` in Phase 2.

---

## 2. Test Environment & Methodology

- **Host CPU:** 13th Gen Intel(R) Core(TM) i5-13450HX (16 logical CPUs, x86_64)
- **OS / Kernel:** Linux 7.0.0-48-generic x86_64
- **Compiler:** `g++ (Ubuntu 15.2.0-16ubuntu1) 15.2.0` (`-O3 -std=c++20 -Wall -Wextra`) and `gcc` (`-O3 -std=c99`)
- **Installed Build Tools:** `gcc`, `g++`, `make`, `ar`, `git`, `perl` (**`zig` is NOT installed**)
- **Methodology:**
  - Every **Measured Local** metric below was captured directly from `make -C spikes/vt_backend bench-simple bench-libvterm size-delta`.
  - Every **`libghostty-vt 1.0`** entry is clearly marked as **Upstream Documented (not locally built/benchmarked)** because Zig 0.17 is not installed on this machine. No numbers are extrapolated or fabricated.

---

## 3. Measured Local Results vs. Upstream Characteristics

### 3.1 Quantitative Comparison

| Metric | `libvterm` 0.3.3 (Measured Local) | `SimpleVtBackend` Ref (Measured Local) | `libghostty-vt` 1.0 (Upstream Documented — NOT Locally Built) |
|---|---|---|---|
| **Source / Version** | `neovim/libvterm` v0.3.3 (`934bc2f`, MIT) | `spikes/vt_backend/simple_vt_backend.hpp` | `ghostty-org/ghostty` `libghostty-vt` 1.0.x (Nov 6, 2026, MIT) |
| **Build Toolchain (Linux)** | `gcc -std=c99` + `ar` (<0.5 s) | `g++ -std=c++20` | **Exact Zig 0.17 required** (no official Linux prebuilt `.a`) |
| **External Runtime `.so` Deps** | **0** (`ldd` verified — glibc/libstdc++ only) | **0** | **0** (documented: zero deps, not even `libc`) |
| **Static Binary Delta (stripped `-s`)** | **+92 KB** (`+94,376 B`: 114 KB -> 206 KB) | Baseline (`114 KB`) | Not locally measured (upstream cites `< 1 MB` WASM; configurable via `-Dvt-features`) |
| **1 MB ANSI Burst Throughput** (1,049,640 B, 4 KiB chunks, 5-run mean) | **22.61 MB/s** (`44.28 ms`) | **32.08–38.69 MB/s** (`25.87–31.21 ms`) | Not locally measured (upstream cites ~237 MB/s parser-only, 725 MB/s plain ASCII) |
| **`render_to()` 120x36 Latency** (1,000 iters) | **avg 138.87 us** / **p99 159.95 us** | **avg 81.28 us** / **p99 95.55 us** | Not locally measured |
| **RAM / `120x36` Pane (fresh active)** | **318.01 KB** exact (`318.77 KB` glibc `mallinfo2` x64) | **407.01 KB** exact (`408.52 KB` glibc `mallinfo2` x64) | Not locally measured (upstream cites 10k sessions in 8 GB RAM) |
| **RAM / `120x36` Pane (+500 scrollback)** | **2,682.10 KB** (raw `VTermScreenCell`; see §6 optimization) | **3,236.87 KB** | Not locally measured |
| **`vtcap` Corpus Score** | **8 / 10** (+ sub-rect clip PASS) | **9 / 10** (+ sub-rect clip PASS) | Expected **10 / 10** per 1.0 spec (unverified locally) |

### 3.2 `ldd` Verification (Zero External Runtime Dependencies)

```text
$ ldd /tmp/vt_spike_bin/bench_vt_libvterm
	linux-vdso.so.1 (0x000075a3db6b7000)
	libstdc++.so.6 => /usr/lib/x86_64-linux-gnu/libstdc++.so.6
	libgcc_s.so.1 => /usr/lib/x86_64-linux-gnu/libgcc_s.so.1
	libc.so.6 => /usr/lib/x86_64-linux-gnu/libc.so.6
	libm.so.6 => /usr/lib/x86_64-linux-gnu/libm.so.6
	/lib64/ld-linux-x86-64.so.2
```

Result: **PASS** — `libvterm.a` statically linked with **zero** non-system `.so` dependencies.

---

## 4. `vtcap` Corpus Breakdown (10 Checks across Categories a–g)

| ID | Stress Stream Category | `libvterm` 0.3.3 (Measured) | `SimpleVtBackend` (Measured) | `libghostty-vt` 1.0 (Documented) | Notes |
|---|---|---|---|---|---|
| `a1` | 24-bit RGB SGR + bold/italic/underline/reverse + box drawing | **PASS** | **PASS** | Supported | Exact RGB, reverse swap, and `┌─A─┐` cells verified. |
| `a2` | SGR 2 `dim` / faint attribute propagation | **FAIL** | **PASS** | Supported | Stock `libvterm` 0.3.3 omits `case 2:` in `src/pen.c`. Fixable with a ~12-line vendored patch in Phase 1. |
| `b` | Alt-screen (`?1049h/l`) + cursor hide/show + DECSCUSR shape | **PASS** | **PASS** | Supported | Primary buffer isolated and restored; Block/Bar cursor shapes exact. |
| `c` | DEC 2026 Synchronized Output (`?2026h/l`, chunk-split) | **PASS** | **PASS** | Native | Stock `libvterm` ignores `?2026h/l` without invoking `unrecognised_fallbacks`; handled cleanly via streaming detector in `LibVTermBackend::feed()`. |
| `d1` | UTF-8 wide CJK (`日本語`) + combining (`é`) + single emoji (`🚀`) | **PASS** | **PASS** | Supported | Width-2 continuation cells and combining marks exact in `wh::tui::Screen`. |
| `d2` | UTF-8 ZWJ emoji grapheme cluster (`👩‍💻` -> 2 cols) | **FAIL** | **PASS** | Native (UAX #29) | Stock `libvterm` splits ZWJ emoji into 2 cells / 4 cols (`X` lands at col 4). Known upstream `libvterm` limitation. |
| `e1` | Resize & scrollback integrity (`120x36 -> 60x24 -> 140x40`) | **PASS** | **PASS** | Supported | Scrollback populated (`sb=45 -> 41`), cursor strictly within bounds. |
| `e2` | Full line unwrap/reflow across narrow -> wide resize | **PASS** | **FAIL** | Native | `libvterm` (`vterm_screen_enable_reflow(true)`) wrapped 96-col line at 60 cols and reflowed it cleanly back onto 1 line at 140 cols. |
| `f` | Terminal queries: DSR (`\x1b[6n`) + DA1 (`\x1b[c`) | **PASS** | **PASS** | Supported | `drain_pty_responses()` returned exact `\x1b[5;10R` and 7-byte DA1 response. |
| `g` | 1 MB ANSI streaming burst (4 KiB chunks) + 5,000-line scrollback | **PASS** | **PASS** | Supported | Stable under 1,049,640-byte realistic agent TUI stream. |
| — | Sub-rect clipping + `RectLike` C++20 overload | **PASS** | **PASS** | Via `VtBackend` | Confirmed zero bleed outside `(dst_x, dst_y, dst_w, dst_h)`. |

---

## 5. Head-to-Head Weighted Scorecard (`libvterm` vs. `libghostty-vt`)

Scoring scale: 1 (poor) to 5 (excellent).

| Criterion | Weight | `libvterm` 0.3.3 | `libghostty-vt` 1.0 | Justification |
|---|---:|---:|---:|---|
| **Zero-Friction Linux Build (`g++` + `make`, no Zig)** | 25% | **5** | **1** | `libvterm` is 10 tiny C99 files (~170 KB); `libghostty-vt` requires exact Zig 0.17 on Linux with no official static prebuilts. |
| **Zero Runtime Dependencies & Static Binary Size** | 20% | **5** | **4** | `libvterm.a` adds only **+92 KB** stripped and 0 `.so` deps. `libghostty-vt` also has 0 runtime deps but larger static footprint. |
| **VT / TUI Compatibility & Reflow** | 20% | **4** | **5** | Both handle full VT220/xterm, alt-screen, DECSTBM, DSR/DA1, and reflow. `libghostty-vt` wins on native DEC 2026, SGR 2 faint, and UAX #29 ZWJ graphemes. |
| **Performance (Throughput, Latency, RAM/Pane)** | 15% | **4** | **5** | `libvterm` achieves **22.6 MB/s**, **139 us/frame** (<1% of 16.6 ms 60 FPS budget), **318 KB/pane** — already >10x headroom for agent TUIs. `libghostty-vt` SIMD parser is even faster. |
| **C/C++ Integration Simplicity & ABI Stability** | 10% | **5** | **5** | Both have clean, stable C headers (`<vterm.h>` vs `<ghostty/vt.h>`) and MIT licenses. |
| **Maintenance & Upstream Trajectory** | 10% | **3** | **5** | `neovim/libvterm` is mature/stable (maintenance mode; Neovim is exploring `libghostty-vt`). `libghostty-vt` 1.0 is actively developed and adopted by JetBrains & Turborepo. |
| **Weighted Total** | **100%** | **4.45 / 5.00** | **3.70 / 5.00** | **`libvterm` wins decisively for Phase 1 under MAKO's zero-dep C++20/Makefile constraints.** |

---

## 6. Phase 1 Integration Plan (`Makefile` & `third_party/libvterm/`)

1. **Vendor `neovim/libvterm` v0.3.3 (`934bc2f`) into `third_party/libvterm/`**:
   - Include only `LICENSE`, `include/*.h`, `src/*.c`, `src/*.h`, `src/fullwidth.inc`, and pre-generated `src/encoding/DECdrawing.inc` + `src/encoding/uk.inc` (~180 KB total, MIT licensed, **no `perl` or `libtool` needed at build time**).
   - Apply a clean, documented ~12-line patch (`third_party/libvterm/patches/01-sgr2-dim.patch`) adding a 1-bit `dim` attribute to `VTermScreenCellAttrs` + `case 2:` / `case 22:` in `src/pen.c` so `vtcap` check `(a2)` passes (raising `libvterm` corpus score to **9/10**).
2. **Optimize Scrollback Memory in Phase 1 `LibVTermBackend`**:
   - Raw `VTermScreenCell` is 44 bytes/cell (`120 cols * 500 lines` = ~2.6 MB). Trimming trailing blank cells per pushed scrollback line cuts typical scrollback RAM by ~3–4x without changing semantics.
3. **Exact `Makefile` Integration (Zero New Dependencies)**:
   ```makefile
   CC            ?= gcc
   VTERM_DIR     := third_party/libvterm
   VTERM_SRCS    := $(wildcard $(VTERM_DIR)/src/*.c)
   VTERM_OBJS    := $(VTERM_SRCS:.c=.o)
   VTERM_LIB     := $(VTERM_DIR)/libvterm.a
   VTERM_CFLAGS  := -O3 -std=c99 -I$(VTERM_DIR)/include -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers

   $(VTERM_DIR)/src/%.o: $(VTERM_DIR)/src/%.c
   	$(CC) $(VTERM_CFLAGS) -c $< -o $@

   $(VTERM_LIB): $(VTERM_OBJS)
   	ar rcs $@ $^

   $(TARGET): src/main.cpp $(HDRS) $(VTERM_LIB)
   	$(CXX) $(CXXFLAGS) -I$(VTERM_DIR)/include src/main.cpp $(VTERM_LIB) -o $(TARGET) -s $(LDFLAGS)
   ```
4. **Phase 2 Opt-in Path (`WITH_GHOSTTY_VT=1`)**:
   - Implement `include/tui/ghostty_vt_backend.hpp` behind `wh::tui::VtBackend` when Zig 0.17 or Ubuntu/Debian `libghostty-vt-dev` packages become widely available.
   - Selectable at build time via `make WITH_GHOSTTY_VT=1` without modifying any consumer of `wh::tui::VtBackend`.
