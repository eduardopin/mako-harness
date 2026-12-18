#pragma once
// Deterministic vtcap terminal stress corpus & accuracy/performance harness for MAKO v4 F1C spike.
// Covers 7 real-world agent TUI stress streams:
//  (a) 24-bit RGB SGR + bold/dim/italic/underline/reverse + box drawing
//  (b) Alt-screen enter/draw/exit (\x1b[?1049h ... \x1b[?1049l) + cursor hide/show + shape
//  (c) DEC 2026 Synchronized Output frames (\x1b[?2026h ... \x1b[?2026l)
//  (d) UTF-8 wide CJK + single emoji + ZWJ emoji cluster + combining marks
//  (e) Resize & scrollback reflow torture (120x36 -> 60x24 -> 140x40)
//  (f) Terminal query/response (DSR \x1b[6n, DA1 \x1b[c) -> drain_pty_responses()
//  (g) High-throughput streaming burst (~1 MB realistic ANSI agent TUI stream)

#include "tui/screen.hpp"
#include "tui/themes.hpp"
#include "tui/vt_backend.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace wh::vtspike {

struct CorpusCaseResult {
    std::string id;
    std::string name;
    bool        passed = false;
    std::string detail;
};

struct PerfMetrics {
    size_t stream_bytes       = 0;
    double feed_ms            = 0.0;
    double throughput_mb_s    = 0.0;
    double render_avg_us      = 0.0;
    double render_p99_us      = 0.0;
    double ram_per_pane_kb    = 0.0;
    double ram_with_sb_kb     = 0.0;
};

struct BackendReport {
    std::string                   backend_name;
    std::vector<CorpusCaseResult> cases;
    PerfMetrics                   perf;

    int passed_count() const {
        int n = 0;
        for (const auto& c : cases) if (c.passed) ++n;
        return n;
    }
};

// Deterministic ~1 MB realistic ANSI stream mixing 24-bit RGB diffs, box-drawn cards,
// spinner overwrites (\r\x1b[K), and UTF-8 glyphs.
inline std::string generate_1mb_ansi_stream(size_t target_bytes = 1024u * 1024u) {
    std::string out;
    out.reserve(target_bytes + 4096u);

    const std::string block_diff =
        "\x1b[38;2;78;201;176m\x1b[1m┌─ tool: edit_file [include/tui/vt_backend.hpp] ─────────────────────────┐\x1b[0m\r\n"
        "\x1b[38;2;212;212;212m│ \x1b[48;2;75;29;31m\x1b[38;2;241;76;76m-  void feed_legacy(const std::string& raw);\x1b[0m\x1b[38;2;212;212;212m                            │\r\n"
        "\x1b[38;2;212;212;212m│ \x1b[48;2;30;58;42m\x1b[38;2;78;201;176m+  virtual void feed(std::string_view bytes) = 0;\x1b[0m\x1b[38;2;212;212;212m                       │\r\n"
        "\x1b[38;2;133;133;133m\x1b[3m└─ 2 lines changed • 0 warnings • UTF-8 ✓ • 日本語 OK ────────────────────┘\x1b[0m\r\n";

    const std::string block_progress =
        "\r\x1b[K\x1b[38;2;79;193;255m⠋\x1b[0m Streaming tokens [42.8 tok/s] "
        "\x1b[38;2;220;220;170m████████████░░░░\x1b[0m 75% (ctx 18.4k/128k)"
        "\r\x1b[K\x1b[38;2;79;193;255m⠙\x1b[0m Streaming tokens [43.1 tok/s] "
        "\x1b[38;2;220;220;170m██████████████░░\x1b[0m 88% (ctx 19.1k/128k)\r\n";

    const std::string block_log =
        "\x1b[38;2;197;134;192m[agent:coder]\x1b[0m Running verification suite: "
        "\x1b[4mtest_b4_tui\x1b[0m -> \x1b[1;38;2;78;201;176mPASS\x1b[0m (1.42 ms)\r\n";

    size_t iter = 0;
    while (out.size() < target_bytes) {
        out += block_diff;
        out += block_progress;
        out += block_log;
        if ((iter % 16) == 0) {
            out += "\x1b[?2026h\x1b[1;1H\x1b[38;2;0;122;204mMAKO HARNESS v4 — SYNC FRAME\x1b[0m\x1b[36;1H\x1b[?2026l";
        }
        ++iter;
    }
    return out;
}

// Feed bytes in realistic 4 KiB PTY read chunks.
inline void feed_chunked(wh::tui::VtBackend& vt, std::string_view data, size_t chunk = 4096) {
    size_t off = 0;
    while (off < data.size()) {
        size_t n = std::min(chunk, data.size() - off);
        vt.feed(data.substr(off, n));
        off += n;
    }
}

using BackendFactory = std::function<std::unique_ptr<wh::tui::VtBackend>(int cols, int rows)>;

inline std::vector<CorpusCaseResult> run_vtcap_corpus(const BackendFactory& factory) {
    using namespace wh::tui;
    const Rgb def_fg = rgb_hex(0xD4D4D4);
    const Rgb def_bg = rgb_hex(0x1E1E1E);
    std::vector<CorpusCaseResult> results;

    // ------------------------------------------------------------------
    // (a1) 24-bit RGB SGR + bold/italic/underline/reverse + box drawing
    // ------------------------------------------------------------------
    {
        auto vt = factory(80, 24);
        vt->feed(
            "\x1b[38;2;78;201;176m\x1b[48;2;30;58;42m\x1b[1m┌─A─┐\x1b[0m\r\n"
            "\x1b[3m\x1b[4mI\x1b[0m"
            "\x1b[7m\x1b[38;2;10;20;30m\x1b[48;2;200;210;220mR\x1b[0m"
        );
        Screen scr(80, 24);
        scr.clear(def_bg, def_fg);
        vt->render_to(scr, 0, 0, 80, 24, def_fg, def_bg);

        const Cell& c_box  = scr.at(0, 0);
        const Cell& c_iu   = scr.at(0, 1);
        const Cell& c_rev  = scr.at(1, 1);

        bool ok_box = (scr.cell_utf8(0, 0) == "┌") && (scr.cell_utf8(2, 0) == "A") &&
                      (c_box.fg_rgb() == Rgb{78, 201, 176}) && (c_box.bg_rgb() == Rgb{30, 58, 42}) &&
                      c_box.is_bold();
        bool ok_iu  = (scr.cell_utf8(0, 1) == "I") && c_iu.is_italic() && c_iu.is_underline();
        bool ok_rev = (scr.cell_utf8(1, 1) == "R") &&
                      (c_rev.fg_rgb() == Rgb{200, 210, 220}) && (c_rev.bg_rgb() == Rgb{10, 20, 30});

        results.push_back({
            "a1", "24-bit RGB + bold/italic/underline/reverse + box drawing",
            ok_box && ok_iu && ok_rev,
            (ok_box && ok_iu && ok_rev) ? "all RGB/SGR/box cells exact"
                                        : ("box=" + std::to_string(ok_box) +
                                           " iu=" + std::to_string(ok_iu) +
                                           " rev=" + std::to_string(ok_rev))
        });
    }

    // ------------------------------------------------------------------
    // (a2) SGR 2 (dim / faint attribute) — tracked separately for honesty
    // ------------------------------------------------------------------
    {
        auto vt = factory(80, 24);
        vt->feed("\x1b[2mD\x1b[22mN");
        Screen scr(80, 24);
        scr.clear(def_bg, def_fg);
        vt->render_to(scr, 0, 0, 80, 24, def_fg, def_bg);

        bool ok_dim = (scr.cell_utf8(0, 0) == "D") && scr.at(0, 0).is_dim() &&
                      (scr.cell_utf8(1, 0) == "N") && !scr.at(1, 0).is_dim();
        results.push_back({
            "a2", "SGR 2 dim/faint attribute propagation",
            ok_dim,
            ok_dim ? "SGR 2 dim flag preserved and cleared by SGR 22"
                   : "SGR 2 dim ignored by backend (known libvterm 0.3.3 gap)"
        });
    }

    // ------------------------------------------------------------------
    // (b) Alt-screen enter/draw/exit (\x1b[?1049h...\x1b[?1049l) + cursor
    // ------------------------------------------------------------------
    {
        auto vt = factory(80, 24);
        vt->feed("PRIMARY_MARKER_1234\r\n");
        bool init_alt = vt->alt_screen_active();

        vt->feed("\x1b[?1049h\x1b[?25l\x1b[6 q\x1b[1;1HALT_SCREEN_OVERLAY");
        bool in_alt = vt->alt_screen_active();
        VtCursorState alt_cur = vt->cursor_state();

        Screen scr_alt(80, 24);
        scr_alt.clear(def_bg, def_fg);
        vt->render_to(scr_alt, 0, 0, 80, 24, def_fg, def_bg);
        std::string alt_txt = scr_alt.render_plain_text();
        bool alt_has_overlay = alt_txt.find("ALT_SCREEN_OVERLAY") != std::string::npos;
        bool alt_hides_prim  = alt_txt.find("PRIMARY_MARKER_1234") == std::string::npos;

        vt->feed("\x1b[2 q\x1b[?25h\x1b[?1049l");
        bool exit_alt = !vt->alt_screen_active();
        VtCursorState prim_cur = vt->cursor_state();

        Screen scr_prim(80, 24);
        scr_prim.clear(def_bg, def_fg);
        vt->render_to(scr_prim, 0, 0, 80, 24, def_fg, def_bg);
        std::string prim_txt = scr_prim.render_plain_text();
        bool prim_restored = prim_txt.find("PRIMARY_MARKER_1234") != std::string::npos;

        bool ok = !init_alt && in_alt && !alt_cur.visible &&
                  alt_cur.shape == VtCursorShape::Bar &&
                  alt_has_overlay && alt_hides_prim &&
                  exit_alt && prim_cur.visible &&
                  prim_cur.shape == VtCursorShape::Block &&
                  prim_restored;
        results.push_back({
            "b", "Alt-screen (?1049h/l) + cursor hide/show + DECSCUSR shape",
            ok,
            ok ? "alt buffer isolated, cursor visibility/shape tracked, primary restored"
               : ("in_alt=" + std::to_string(in_alt) +
                  " vis=" + std::to_string(alt_cur.visible) +
                  " shape=" + std::to_string(static_cast<int>(alt_cur.shape)) +
                  " restored=" + std::to_string(prim_restored))
        });
    }

    // ------------------------------------------------------------------
    // (c) DEC 2026 Synchronized Output frames (\x1b[?2026h ... \x1b[?2026l)
    // ------------------------------------------------------------------
    {
        auto vt = factory(80, 24);
        vt->feed("BASELINE");
        (void)vt->consume_dirty(); // clear initial dirty

        // Split the opening escape across chunk boundary to verify streaming parser
        vt->feed("\x1b[?20");
        vt->feed("26h\x1b[2;1HSYNC_LINE_1");
        bool active_mid = vt->sync_output_active();
        bool dirty_mid  = vt->consume_dirty(); // MUST be false while sync frame is open

        vt->feed("\r\nSYNC_LINE_2\x1b[?2026l");
        bool active_end = vt->sync_output_active();
        bool dirty_end  = vt->consume_dirty(); // MUST be true once frame closes
        bool dirty_clr  = vt->consume_dirty(); // MUST be false after consuming

        Screen scr(80, 24);
        scr.clear(def_bg, def_fg);
        vt->render_to(scr, 0, 0, 80, 24, def_fg, def_bg);
        std::string txt = scr.render_plain_text();
        bool has_both = txt.find("SYNC_LINE_1") != std::string::npos &&
                        txt.find("SYNC_LINE_2") != std::string::npos;

        bool ok = active_mid && !dirty_mid && !active_end && dirty_end && !dirty_clr && has_both;
        results.push_back({
            "c", "DEC 2026 Synchronized Output (?2026h/l atomic dirty gating)",
            ok,
            ok ? "dirty suppressed mid-frame (even split across chunks) and released on ?2026l"
               : ("mid_act=" + std::to_string(active_mid) +
                  " mid_dirty=" + std::to_string(dirty_mid) +
                  " end_dirty=" + std::to_string(dirty_end))
        });
    }

    // ------------------------------------------------------------------
    // (d1) UTF-8 wide CJK + combining marks + single wide emoji
    // ------------------------------------------------------------------
    {
        auto vt = factory(80, 24);
        // "日本語" (6 cols) + "e\xCC\x81" (1 col, combining acute) + "🚀" (2 cols) + "Z" (col 9)
        vt->feed("日本語e\xCC\x81🚀Z");
        Screen scr(80, 24);
        scr.clear(def_bg, def_fg);
        vt->render_to(scr, 0, 0, 80, 24, def_fg, def_bg);

        bool ok_cjk = (scr.cell_utf8(0, 0) == "日") && scr.at(1, 0).is_continuation() &&
                      (scr.cell_utf8(2, 0) == "本") && scr.at(3, 0).is_continuation() &&
                      (scr.cell_utf8(4, 0) == "語") && scr.at(5, 0).is_continuation();
        bool ok_comb = (scr.cell_utf8(6, 0) == "e\xCC\x81");
        bool ok_emo  = (scr.cell_utf8(7, 0) == "🚀") && scr.at(8, 0).is_continuation();
        bool ok_end  = (scr.cell_utf8(9, 0) == "Z");

        bool ok = ok_cjk && ok_comb && ok_emo && ok_end;
        results.push_back({
            "d1", "UTF-8 wide CJK + combining marks + single emoji width",
            ok,
            ok ? "CJK width-2 + continuation, e+U+0301 combined in 1 cell, 🚀 width-2, Z at col 9"
               : ("cjk=" + std::to_string(ok_cjk) +
                  " comb=" + std::to_string(ok_comb) +
                  " emo=" + std::to_string(ok_emo) +
                  " end=" + std::to_string(ok_end))
        });
    }

    // ------------------------------------------------------------------
    // (d2) UTF-8 ZWJ Emoji Grapheme Cluster ("👩‍💻" = U+1F469 U+200D U+1F4BB)
    // ------------------------------------------------------------------
    {
        auto vt = factory(80, 24);
        vt->feed("\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB" "X");
        Screen scr(80, 24);
        scr.clear(def_bg, def_fg);
        vt->render_to(scr, 0, 0, 80, 24, def_fg, def_bg);

        // True UAX #29 grapheme cluster places X at col 2; non-ZWJ splits into 2+2 -> X at col 4
        bool clustered = (scr.cell_utf8(2, 0) == "X") && scr.at(1, 0).is_continuation();
        bool split_4   = (scr.cell_utf8(4, 0) == "X");
        results.push_back({
            "d2", "UTF-8 ZWJ emoji grapheme cluster (👩‍💻 -> 2 cols)",
            clustered,
            clustered ? "ZWJ grapheme clustered into 1 width-2 cell (X at col 2)"
                      : (split_4 ? "ZWJ split into 2 cells / 4 cols (X at col 4; known libvterm 0.3.3 gap)"
                                 : "unexpected column alignment for ZWJ cluster")
        });
    }

    // ------------------------------------------------------------------
    // (e1) Resize torture & scrollback stability (120x36 -> 60x24 -> 140x40)
    // ------------------------------------------------------------------
    {
        auto vt = factory(120, 36);
        for (int i = 0; i < 80; ++i) {
            char line[128];
            std::snprintf(line, sizeof(line), "LINE_%03d_PAYLOAD_0123456789\r\n", i);
            vt->feed(line);
        }
        std::string long_line = "REFLOW_BEGIN_" + std::string(72, 'Q') + "_REFLOW_END";
        vt->feed(long_line);

        size_t sb_initial = vt->scrollback_lines();
        vt->resize(60, 24);
        VtCursorState c_narrow = vt->cursor_state();
        bool narrow_bounds = (c_narrow.x >= 0 && c_narrow.x < 60 && c_narrow.y >= 0 && c_narrow.y < 24);

        vt->resize(140, 40);
        VtCursorState c_wide = vt->cursor_state();
        bool wide_bounds = (c_wide.x >= 0 && c_wide.x < 140 && c_wide.y >= 0 && c_wide.y < 40);

        Screen scr(140, 40);
        scr.clear(def_bg, def_fg);
        vt->render_to(scr, 0, 0, 140, 40, def_fg, def_bg);
        std::string wide_txt = scr.render_plain_text();
        bool has_begin = wide_txt.find("REFLOW_BEGIN_") != std::string::npos;
        bool intact_reflow = wide_txt.find(long_line) != std::string::npos;

        bool ok_stab = (sb_initial >= 40) && narrow_bounds && wide_bounds && has_begin;
        results.push_back({
            "e1", "Resize & scrollback integrity (120x36 -> 60x24 -> 140x40)",
            ok_stab,
            "sb_initial=" + std::to_string(sb_initial) +
            " sb_after=" + std::to_string(vt->scrollback_lines()) +
            " bounds_ok=" + std::to_string(narrow_bounds && wide_bounds)
        });

        results.push_back({
            "e2", "Full line unwrap/reflow across narrow->wide resize",
            intact_reflow,
            intact_reflow ? "96-col line wrapped at 60 cols and reflowed cleanly back to 1 line at 140 cols"
                          : "line cropped/unjoined on resize (no full reflow)"
        });
    }

    // ------------------------------------------------------------------
    // (f) Terminal query/response (DSR \x1b[6n, DA1 \x1b[c)
    // ------------------------------------------------------------------
    {
        auto vt = factory(80, 24);
        vt->feed("\x1b[5;10H\x1b[6n");
        std::string dsr = vt->drain_pty_responses();
        std::string dsr_again = vt->drain_pty_responses();

        vt->feed("\x1b[c");
        std::string da1 = vt->drain_pty_responses();

        bool ok_dsr = (dsr == "\x1b[5;10R") && dsr_again.empty();
        bool ok_da1 = (da1.size() >= 4 && da1.rfind("\x1b[?", 0) == 0 && da1.back() == 'c');

        results.push_back({
            "f", "Terminal query/response (DSR \\x1b[6n + DA1 \\x1b[c)",
            ok_dsr && ok_da1,
            "DSR='" + (dsr == "\x1b[5;10R" ? std::string("ESC[5;10R") : std::string("MISMATCH")) +
            "' DA1_len=" + std::to_string(da1.size())
        });
    }

    // ------------------------------------------------------------------
    // (g) High-throughput 1 MB streaming burst correctness check
    // ------------------------------------------------------------------
    {
        auto vt = factory(120, 36);
        std::string stream = generate_1mb_ansi_stream(1024u * 1024u);
        feed_chunked(*vt, stream, 4096);
        bool dirty = vt->consume_dirty();
        Screen scr(120, 36);
        scr.clear(def_bg, def_fg);
        vt->render_to(scr, 0, 0, 120, 36, def_fg, def_bg);
        std::string txt = scr.render_plain_text();
        bool non_empty = txt.find("MAKO") != std::string::npos ||
                         txt.find("PASS") != std::string::npos ||
                         txt.find("Streaming") != std::string::npos;
        bool ok = dirty && non_empty && vt->scrollback_lines() > 100;
        results.push_back({
            "g", "1 MB ANSI streaming burst (4 KiB chunks) + scrollback",
            ok,
            "bytes=" + std::to_string(stream.size()) +
            " sb_lines=" + std::to_string(vt->scrollback_lines())
        });
    }

    return results;
}

template <typename BackendT>
PerfMetrics run_vt_benchmarks(const std::string& stream_1mb, int render_iters = 1000) {
    using namespace wh::tui;
    using Clock = std::chrono::steady_clock;

    PerfMetrics m{};
    m.stream_bytes = stream_1mb.size();

    // 1. Warmup + 1 MB ANSI throughput benchmark (average of 5 runs)
    constexpr int kFeedRuns = 5;
    double best_feed_ms = 1e9;
    double sum_feed_ms  = 0.0;
    std::unique_ptr<BackendT> bench_vt;

    for (int run = 0; run < kFeedRuns; ++run) {
        auto vt = std::make_unique<BackendT>(120, 36, 5000);
        auto t0 = Clock::now();
        feed_chunked(*vt, stream_1mb, 4096);
        auto t1 = Clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        sum_feed_ms += ms;
        if (ms < best_feed_ms) best_feed_ms = ms;
        if (run == kFeedRuns - 1) bench_vt = std::move(vt);
    }
    m.feed_ms = sum_feed_ms / kFeedRuns;
    m.throughput_mb_s = (static_cast<double>(stream_1mb.size()) / (1024.0 * 1024.0)) / (m.feed_ms / 1000.0);

    // 2. render_to() frame latency benchmark on populated 120x36 pane
    Screen scr(120, 36);
    const Rgb def_fg = rgb_hex(0xD4D4D4);
    const Rgb def_bg = rgb_hex(0x1E1E1E);

    // Warmup
    for (int i = 0; i < 50; ++i) {
        bench_vt->render_to(scr, 0, 0, 120, 36, def_fg, def_bg);
    }

    std::vector<double> latencies_us;
    latencies_us.reserve(static_cast<size_t>(render_iters));
    double total_us = 0.0;
    for (int i = 0; i < render_iters; ++i) {
        auto t0 = Clock::now();
        bench_vt->render_to(scr, 0, 0, 120, 36, def_fg, def_bg);
        auto t1 = Clock::now();
        double us = std::chrono::duration<double, std::micro>(t1 - t0).count();
        latencies_us.push_back(us);
        total_us += us;
    }
    std::sort(latencies_us.begin(), latencies_us.end());
    m.render_avg_us = total_us / static_cast<double>(render_iters);
    size_t p99_idx = std::min(latencies_us.size() - 1,
                              static_cast<size_t>(latencies_us.size() * 99 / 100));
    m.render_p99_us = latencies_us[p99_idx];

    // 3. RAM per 120x36 pane:
    //    (a) Fresh populated 120x36 pane (no scrollback yet)
    //    (b) 120x36 pane with 500 lines of scrollback (typical active agent session)
    {
        auto fresh = std::make_unique<BackendT>(120, 36, 5000);
        for (int r = 0; r < 35; ++r) {
            fresh->feed("\x1b[38;2;78;201;176m[mako]\x1b[0m Line payload with ANSI styling 0123456789abcdef\r\n");
        }
        m.ram_per_pane_kb = static_cast<double>(fresh->total_estimated_bytes()) / 1024.0;

        auto with_sb = std::make_unique<BackendT>(120, 36, 5000);
        for (int r = 0; r < 536; ++r) {
            with_sb->feed("\x1b[38;2;78;201;176m[mako]\x1b[0m Scrollback history line 0123456789abcdef\r\n");
        }
        m.ram_with_sb_kb = static_cast<double>(with_sb->total_estimated_bytes()) / 1024.0;
    }

    return m;
}

} // namespace wh::vtspike
