// MAKO Harness v4 — F1C VtBackend Spike Corpus & Benchmark Runner
//
// Build (zero external downloads — reference backend only):
//   make -C spikes/vt_backend bench-simple
//
// Build (with static libvterm.a):
//   make -C spikes/vt_backend bench-libvterm size-delta

#include "simple_vt_backend.hpp"
#include "vtcap_corpus.hpp"

#ifdef MAKO_WITH_LIBVTERM
#include "libvterm_backend.hpp"
#endif

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace {

size_t current_heap_uordblks() {
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
    struct mallinfo2 mi = mallinfo2();
    return static_cast<size_t>(mi.uordblks);
#else
    return 0;
#endif
}

template <typename BackendT>
double measure_glibc_heap_per_pane_kb(int num_panes = 64) {
    // Measure actual glibc heap delta across `num_panes` 120x36 panes
    size_t before = current_heap_uordblks();
    std::vector<std::unique_ptr<BackendT>> panes;
    panes.reserve(static_cast<size_t>(num_panes));
    for (int i = 0; i < num_panes; ++i) {
        auto vt = std::make_unique<BackendT>(120, 36, 5000);
        for (int r = 0; r < 35; ++r) {
            vt->feed("\x1b[38;2;78;201;176m[mako]\x1b[0m Active pane row 0123456789abcdef\r\n");
        }
        panes.push_back(std::move(vt));
    }
    size_t after = current_heap_uordblks();
    if (after <= before) return 0.0;
    return static_cast<double>(after - before) / static_cast<double>(num_panes) / 1024.0;
}

bool verify_subrect_clipping_and_rect_overload(wh::tui::VtBackend& vt) {
    using namespace wh::tui;
    struct LocalRect { int x, y, w, h; };
    vt.feed("\x1b[1;1HCLIP_TEST_LINE_0123456789\r\n123456789日");
    Screen scr(80, 24);
    const Rgb bg = rgb_hex(0x1E1E1E);
    const Rgb fg = rgb_hex(0xD4D4D4);
    scr.clear(bg, fg);
    scr.put(0, 0, "#", fg, bg);  // sentinel outside subrect
    scr.put(14, 3, "!", fg, bg); // adjacent pane sentinel right after clip_x1=14

    LocalRect r{4, 2, 10, 4};
    vt.render_to(scr, r, fg, bg);

    bool sentinel_ok   = (scr.cell_utf8(0, 0) == "#");
    bool inside_ok     = (scr.cell_utf8(4, 2) == "C") && (scr.cell_utf8(13, 2) == "_");
    bool clipped_ok    = (scr.cell_utf8(14, 2) == " ");
    bool wide_clip_ok  = (scr.cell_utf8(13, 3) == " ") && !scr.at(13, 3).is_wide_lead() &&
                         (scr.cell_utf8(14, 3) == "!") && !scr.at(14, 3).is_continuation();
    return sentinel_ok && inside_ok && clipped_ok && wide_clip_ok;
}

void print_report(const wh::vtspike::BackendReport& rep, double glibc_kb, bool clip_ok) {
    std::printf("\n======================================================================\n");
    std::printf(" Backend: %s\n", rep.backend_name.c_str());
    std::printf("======================================================================\n");
    std::printf(" Corpus accuracy: %d / %zu  (sub-rect clip & RectLike overload: %s)\n",
                rep.passed_count(), rep.cases.size(), clip_ok ? "PASS" : "FAIL");
    for (const auto& c : rep.cases) {
        std::printf("  [%s] (%-2s) %-56s | %s\n",
                    c.passed ? "PASS" : "FAIL",
                    c.id.c_str(),
                    c.name.c_str(),
                    c.detail.c_str());
    }
    std::printf("----------------------------------------------------------------------\n");
    std::printf(" 1 MB ANSI burst (%zu bytes, 4 KiB chunks): %.2f ms  ->  %.2f MB/s\n",
                rep.perf.stream_bytes, rep.perf.feed_ms, rep.perf.throughput_mb_s);
    std::printf(" render_to() 120x36 latency (1000 iters):   avg %.2f us  |  p99 %.2f us\n",
                rep.perf.render_avg_us, rep.perf.render_p99_us);
    std::printf(" RAM per 120x36 pane (fresh active):        %.2f KB (exact)  |  %.2f KB (glibc mallinfo2 x64)\n",
                rep.perf.ram_per_pane_kb, glibc_kb);
    std::printf(" RAM per 120x36 pane (+500 scrollback):     %.2f KB (exact)\n",
                rep.perf.ram_with_sb_kb);
    std::printf("======================================================================\n");
}

} // namespace

int main() {
    using namespace wh::tui;
    using namespace wh::vtspike;

    const std::string stream_1mb = generate_1mb_ansi_stream(1024u * 1024u);
    int hard_failures = 0;

    // 1. Always evaluate SimpleVtBackend (zero-download reference baseline)
    {
        BackendReport rep;
        rep.backend_name = "simple-vt-ref";
        rep.cases = run_vtcap_corpus([](int c, int r) {
            return std::make_unique<SimpleVtBackend>(c, r);
        });
        rep.perf = run_vt_benchmarks<SimpleVtBackend>(stream_1mb, 1000);

        SimpleVtBackend clip_vt(40, 10);
        bool clip_ok = verify_subrect_clipping_and_rect_overload(clip_vt);
        double glibc_kb = measure_glibc_heap_per_pane_kb<SimpleVtBackend>(64);
        print_report(rep, glibc_kb, clip_ok);

        if (!clip_ok) ++hard_failures;
        // Core non-reflow tests must pass for SimpleVtBackend
        for (const auto& c : rep.cases) {
            if (c.id != "e2" && !c.passed) ++hard_failures;
        }
    }

#ifdef MAKO_WITH_LIBVTERM
    // 2. Evaluate LibVTermBackend (C99 static library)
    {
        BackendReport rep;
        rep.backend_name = "libvterm-0.3.3";
        rep.cases = run_vtcap_corpus([](int c, int r) {
            return std::make_unique<LibVTermBackend>(c, r);
        });
        rep.perf = run_vt_benchmarks<LibVTermBackend>(stream_1mb, 1000);

        LibVTermBackend clip_vt(40, 10);
        bool clip_ok = verify_subrect_clipping_and_rect_overload(clip_vt);
        double glibc_kb = measure_glibc_heap_per_pane_kb<LibVTermBackend>(64);
        print_report(rep, glibc_kb, clip_ok);

        if (!clip_ok) ++hard_failures;
        // Core tests (excluding known stock libvterm 0.3.3 gaps a2=SGR2 dim, d2=ZWJ cluster)
        for (const auto& c : rep.cases) {
            if (c.id != "a2" && c.id != "d2" && !c.passed) ++hard_failures;
        }
    }
#else
    std::printf("\n[info] Compiled without MAKO_WITH_LIBVTERM (reference baseline only).\n");
    std::printf("       Run `make -C spikes/vt_backend bench-libvterm` to benchmark libvterm.a.\n");
#endif

    if (hard_failures > 0) {
        std::fprintf(stderr, "\n[ERROR] %d core verification check(s) failed!\n", hard_failures);
        return 1;
    }
    std::printf("\n[OK] F1C VtBackend spike benchmark completed successfully.\n");
    return 0;
}
