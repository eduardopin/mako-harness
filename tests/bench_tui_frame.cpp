// F1B 120 FPS TUI Engine Benchmark (240x70 full & incremental frames).
// Verifies 24-byte POD Cell layout + asserts incremental p95 <= 500 us (0.5 ms).

#include "tui/screen.hpp"
#include "tui/themes.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <numeric>
#include <string>
#include <type_traits>
#include <vector>

using namespace wh::tui;

static_assert(sizeof(Cell) == 24, "Cell must be strictly 24 bytes");
static_assert(std::is_trivially_copyable_v<Cell>, "Cell must be trivially copyable");
static_assert(std::has_unique_object_representations_v<Cell>,
              "Cell must have unique object representations (zero implicit padding)");

namespace {

struct BenchStats {
    double avg_us = 0.0;
    double p50_us = 0.0;
    double p95_us = 0.0;
    double p99_us = 0.0;
    double avg_bytes = 0.0;
};

BenchStats summarize(std::vector<double>& samples_us, uint64_t total_bytes) {
    std::sort(samples_us.begin(), samples_us.end());
    const size_t n = samples_us.size();
    double sum = std::accumulate(samples_us.begin(), samples_us.end(), 0.0);
    auto pct = [&](double p) -> double {
        size_t idx = static_cast<size_t>(p * static_cast<double>(n - 1));
        return samples_us[std::min(idx, n - 1)];
    };
    BenchStats st;
    st.avg_us = sum / static_cast<double>(n);
    st.p50_us = pct(0.50);
    st.p95_us = pct(0.95);
    st.p99_us = pct(0.99);
    st.avg_bytes = static_cast<double>(total_bytes) / static_cast<double>(n);
    return st;
}

void populate_base_240x70(Screen& scr, const Theme& t) {
    scr.clear(t.bg, t.fg);
    scr.draw_box(0, 0, 240, 70, "MAKO Harness v4 — 120 FPS TUI Engine", t.border, t.fg_bright, t.bg);
    const std::string sample_line =
        "0123456789 | Qwen3.5-35B-A3B [work] CTX 68% | Hit 96.4% | 52.4 tok/s | spv_q5k.hpp:412 | OK ";
    for (int y = 1; y < 69; ++y) {
        Rgb fg = (y % 5 == 0) ? t.cyan : ((y % 3 == 0) ? t.green : t.fg);
        Rgb bg = (y % 7 == 0) ? t.bg_panel : t.bg;
        bool bold = (y % 11 == 0);
        int x = 2;
        while (x < 238) {
            int rem = 238 - x;
            int drawn = scr.draw_text(x, y, rem, sample_line, fg, bg, bold);
            if (drawn <= 0) break;
            x += drawn;
        }
    }
}

} // namespace

int main() {
    constexpr int kW = 240;
    constexpr int kH = 70;
    constexpr int kTotalCells = kW * kH; // 16,800
    constexpr int kFrames = 1000;
    constexpr int kWarmup = 50;

    const Theme t = get_theme("dark+");
    Screen scr(kW, kH);
    volatile size_t sink = 0;

    std::printf("Cell layout: sizeof(Cell)=%zu, alignof(Cell)=%zu, trivially_copyable=%d, unique_obj_rep=%d\n",
                sizeof(Cell), alignof(Cell),
                static_cast<int>(std::is_trivially_copyable_v<Cell>),
                static_cast<int>(std::has_unique_object_representations_v<Cell>));

    // 1. Benchmark 1,000 FULL 240x70 frames (invalidate + flush_diff)
    populate_base_240x70(scr, t);
    for (int i = 0; i < kWarmup; ++i) {
        scr.invalidate();
        std::string out = scr.flush_diff();
        sink += out.size();
    }

    std::vector<double> full_us;
    full_us.reserve(kFrames);
    uint64_t full_bytes = 0;
    for (int i = 0; i < kFrames; ++i) {
        scr.invalidate();
        auto t0 = std::chrono::steady_clock::now();
        std::string out = scr.flush_diff();
        auto t1 = std::chrono::steady_clock::now();
        full_bytes += out.size();
        sink += out.size();
        full_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    BenchStats full_st = summarize(full_us, full_bytes);

    // 2. Benchmark 1,000 INCREMENTAL 240x70 frames — 5% dirty cells (840 cells)
    // Simulates live streaming + telemetry updates across multiple rows
    populate_base_240x70(scr, t);
    sink += scr.flush_diff().size();

    constexpr int kDirty5Pct = (kTotalCells * 5) / 100; // 840 cells (~4 rows of 210 cols)
    for (int i = 0; i < kWarmup; ++i) {
        for (int k = 0; k < kDirty5Pct; ++k) {
            int row = 10 + (k / 210);
            int col = 10 + (k % 210);
            uint32_t cp = static_cast<uint32_t>('!' + ((i + k) % 90));
            scr.put_codepoint(col, row, cp, (k & 1) ? t.cyan : t.green, t.bg_panel, (k % 16 == 0) ? ATTR_BOLD : ATTR_NONE);
        }
        sink += scr.flush_diff().size();
    }

    std::vector<double> inc5_us;
    inc5_us.reserve(kFrames);
    uint64_t inc5_bytes = 0;
    for (int i = 0; i < kFrames; ++i) {
        auto t0 = std::chrono::steady_clock::now();
        for (int k = 0; k < kDirty5Pct; ++k) {
            int row = 10 + (k / 210);
            int col = 10 + (k % 210);
            uint32_t cp = static_cast<uint32_t>('!' + ((i + k) % 90));
            scr.put_codepoint(col, row, cp, (k % 32 < 16) ? t.cyan : t.green, t.bg_panel,
                              (k % 32 == 0) ? ATTR_BOLD : ATTR_NONE);
        }
        std::string out = scr.flush_diff();
        auto t1 = std::chrono::steady_clock::now();
        inc5_bytes += out.size();
        sink += out.size();
        inc5_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    BenchStats inc5_st = summarize(inc5_us, inc5_bytes);

    // 3. Benchmark 1,000 INCREMENTAL 240x70 frames — 1% dirty cells (168 cells)
    // Simulates cursor/status/spinner/token-counter updates
    populate_base_240x70(scr, t);
    sink += scr.flush_diff().size();

    constexpr int kDirty1Pct = (kTotalCells * 1) / 100; // 168 cells
    for (int i = 0; i < kWarmup; ++i) {
        for (int k = 0; k < kDirty1Pct; ++k) {
            int row = 60 + (k / 84);
            int col = 4 + (k % 84);
            uint32_t cp = static_cast<uint32_t>('a' + ((i + k) % 26));
            scr.put_codepoint(col, row, cp, t.yellow, t.bg);
        }
        sink += scr.flush_diff().size();
    }

    std::vector<double> inc1_us;
    inc1_us.reserve(kFrames);
    uint64_t inc1_bytes = 0;
    for (int i = 0; i < kFrames; ++i) {
        auto t0 = std::chrono::steady_clock::now();
        for (int k = 0; k < kDirty1Pct; ++k) {
            int row = 60 + (k / 84);
            int col = 4 + (k % 84);
            uint32_t cp = static_cast<uint32_t>('a' + ((i + k) % 26));
            scr.put_codepoint(col, row, cp, t.yellow, t.bg);
        }
        std::string out = scr.flush_diff();
        auto t1 = std::chrono::steady_clock::now();
        inc1_bytes += out.size();
        sink += out.size();
        inc1_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    BenchStats inc1_st = summarize(inc1_us, inc1_bytes);

    // 4. Benchmark 1,000 ZERO-DIFF 240x70 frames (full clear+redraw identical -> memcmp skip!)
    std::vector<double> nodiff_us;
    nodiff_us.reserve(kFrames);
    uint64_t nodiff_bytes = 0;
    populate_base_240x70(scr, t);
    sink += scr.flush_diff().size();
    for (int i = 0; i < kFrames; ++i) {
        populate_base_240x70(scr, t);
        auto t0 = std::chrono::steady_clock::now();
        std::string out = scr.flush_diff();
        auto t1 = std::chrono::steady_clock::now();
        nodiff_bytes += out.size();
        sink += out.size();
        nodiff_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    BenchStats nodiff_st = summarize(nodiff_us, nodiff_bytes);

    std::printf("\n--- 240x70 (%d cells) x %d frames ---\n", kTotalCells, kFrames);
    std::printf("Full redraw      : avg=%7.1f us  p50=%7.1f us  p95=%7.1f us  p99=%7.1f us  avg_bytes=%.0f\n",
                full_st.avg_us, full_st.p50_us, full_st.p95_us, full_st.p99_us, full_st.avg_bytes);
    std::printf("Incremental 5%%   : avg=%7.1f us  p50=%7.1f us  p95=%7.1f us  p99=%7.1f us  avg_bytes=%.0f\n",
                inc5_st.avg_us, inc5_st.p50_us, inc5_st.p95_us, inc5_st.p99_us, inc5_st.avg_bytes);
    std::printf("Incremental 1%%   : avg=%7.1f us  p50=%7.1f us  p95=%7.1f us  p99=%7.1f us  avg_bytes=%.0f\n",
                inc1_st.avg_us, inc1_st.p50_us, inc1_st.p95_us, inc1_st.p99_us, inc1_st.avg_bytes);
    std::printf("Zero-diff memcmp : avg=%7.1f us  p50=%7.1f us  p95=%7.1f us  p99=%7.1f us  avg_bytes=%.0f\n",
                nodiff_st.avg_us, nodiff_st.p50_us, nodiff_st.p95_us, nodiff_st.p99_us, nodiff_st.avg_bytes);
    (void)sink;

    bool ok = true;
    if (inc5_st.p95_us > 500.0) {
        std::fprintf(stderr, "[FAIL] Incremental 5%% p95 %.1f us > 500.0 us budget!\n", inc5_st.p95_us);
        ok = false;
    }
    if (inc1_st.p95_us > 500.0) {
        std::fprintf(stderr, "[FAIL] Incremental 1%% p95 %.1f us > 500.0 us budget!\n", inc1_st.p95_us);
        ok = false;
    }
    if (nodiff_bytes != 0) {
        std::fprintf(stderr, "[FAIL] Zero-diff emitted %llu bytes (expected 0)!\n",
                     static_cast<unsigned long long>(nodiff_bytes));
        ok = false;
    }

    if (ok) {
        std::printf("[PASS] bench_tui_frame: incremental 5%% p95=%.1f us, 1%% p95=%.1f us (budget <= 500 us)\n",
                    inc5_st.p95_us, inc1_st.p95_us);
        return 0;
    }
    return 1;
}
