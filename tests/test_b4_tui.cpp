// Comprehensive automated test suite for Workstream B4 / W4 (warp-tui v2).
// Compiles cleanly with -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -std=c++20.

#include "tui/app.hpp"
#include "tui/screen.hpp"
#include "tui/themes.hpp"
#include "tui/vt_backend.hpp"
#include "tui/widgets.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace wh;

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond, msg)                                                                   \
    do {                                                                                   \
        if (cond) {                                                                        \
            ++g_passed;                                                                    \
        } else {                                                                           \
            ++g_failed;                                                                    \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));         \
        }                                                                                  \
    } while (0)

size_t count_lines(const std::string& s) {
    if (s.empty()) return 0;
    size_t n = 1;
    for (char c : s) {
        if (c == '\n') ++n;
    }
    return n;
}

bool contains_any_spark_block(const std::string& s) {
    static const char* const kBlocks[8] = {"▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
    for (const char* b : kBlocks) {
        if (s.find(b) != std::string::npos) return true;
    }
    return false;
}

bool rects_overlap(const Rect& a, const Rect& b) {
    if (a.empty() || b.empty()) return false;
    return a.x < b.x + b.w && b.x < a.x + a.w &&
           a.y < b.y + b.h && b.y < a.y + a.h;
}

bool rect_inside(const Rect& r, int W, int H) {
    if (r.empty()) return true;
    return r.x >= 0 && r.y >= 0 && (r.x + r.w) <= W && (r.y + r.h) <= H;
}

void test_themes() {
    Theme dp = get_theme("dark+");
    CHECK(dp.name == "dark+", "dark+ theme name");
    CHECK(dp.bg == rgb_hex(0x1E1E1E), "dark+ authentic editor #1E1E1E");
    CHECK(dp.bg_sidebar == rgb_hex(0x252526), "dark+ authentic sidebar #252526");
    CHECK(dp.bg_statusbar == rgb_hex(0x007ACC), "dark+ authentic statusbar #007ACC");
    CHECK(dp.bg_header == rgb_hex(0x3C3C3C), "dark+ authentic header #3C3C3C");

    Theme mono = get_theme("Monokai");
    CHECK(mono.name == "monokai", "monokai case-insensitive lookup");
    CHECK(mono.bg != dp.bg, "monokai distinct bg");

    Theme sol = get_theme("solarized");
    CHECK(sol.name == "solarized", "solarized lookup");
    CHECK(sol.bg == rgb_hex(0x002B36), "solarized base03 bg");

    Theme hc = get_theme("high-contrast");
    CHECK(hc.name == "high-contrast", "high-contrast lookup");
    CHECK(hc.bg == rgb_hex(0x000000) && hc.fg == rgb_hex(0xFFFFFF), "high-contrast pure black/white");

    Theme fb = get_theme("nonexistent-theme");
    CHECK(fb.name == "dark+", "unknown theme falls back to dark+");

    CHECK(next_theme_name("dark+") == "monokai", "cycle dark+ -> monokai");
    CHECK(next_theme_name("high-contrast") == "dark+", "cycle wraps to dark+");
}

void test_screen_double_buffer_and_utf8() {
    Screen scr(40, 10);
    Theme t = get_theme("dark+");
    scr.clear(t.bg, t.fg);
    scr.draw_box(0, 0, 40, 10, "BOX", t.border, t.fg_bright, t.bg);
    scr.draw_text(2, 2, 36, "Hello warp-tui ▁▂▃▄▅▆▇█ café", t.green, t.bg, true);

    std::string first = scr.flush_diff();
    CHECK(!first.empty(), "first flush_diff emits full frame");
    CHECK(first.find("\x1b[38;2;") != std::string::npos, "first flush contains 24-bit fg ANSI");
    CHECK(first.find("\x1b[48;2;") != std::string::npos, "first flush contains 24-bit bg ANSI");

    // Identical second render must emit strictly 0 bytes (zero flicker!)
    std::string second = scr.flush_diff();
    CHECK(second.empty(), "identical second flush_diff emits strictly 0 bytes");

    // Mutate a single cell and verify minimal targeted ANSI delta
    scr.put(15, 5, "X", t.red, t.bg, true);
    std::string delta = scr.flush_diff();
    CHECK(!delta.empty(), "1-cell change emits delta");
    CHECK(delta.find("\x1b[6;16H") != std::string::npos, "1-cell delta targets exact 1-based row;col");
    CHECK(delta.find("X") != std::string::npos, "1-cell delta contains new glyph");
    CHECK(delta.size() < 80 && delta.size() * 10 < first.size(), "1-cell delta is minimal compared to full frame");

    // Immediately after delta swap, next flush is again 0 bytes
    CHECK(scr.flush_diff().empty(), "post-delta identical flush emits 0 bytes");

    // UTF-8 display width & clean clipping
    CHECK(utf8_display_width("hello") == 5, "ASCII width");
    CHECK(utf8_display_width("┌─┐▁█") == 5, "box drawing & sparkline width = 1 each");
    CHECK(utf8_display_width("中文") == 4, "CJK wide chars width = 2 each");
    std::string clipped = utf8_truncate("┌─┐café", 5);
    CHECK(utf8_display_width(clipped) == 5, "utf8_truncate clips cleanly without splitting multibyte");
}

void test_terminal_input_decoder() {
    auto decode = [](const std::string& bytes) {
        size_t consumed = 0;
        InputEvent ev = Terminal::parse_input_bytes(bytes.data(), bytes.size(), consumed);
        CHECK(consumed == bytes.size(), "decoder consumed full sequence");
        return ev;
    };

    CHECK(decode("a").key == Key::Char && decode("a").text == "a", "ASCII char");
    CHECK(decode("ç").key == Key::Char && decode("ç").text == "ç", "UTF-8 2-byte char");
    CHECK(decode("\r").key == Key::Enter, "Enter");
    CHECK(decode("\x7f").key == Key::Backspace, "Backspace");
    CHECK(decode("\t").key == Key::Tab, "Tab");
    CHECK(decode("\x1b").key == Key::Escape, "Escape");
    CHECK(decode("\x1b[A").key == Key::Up, "Up arrow");
    CHECK(decode("\x1b[B").key == Key::Down, "Down arrow");
    CHECK(decode("\x1b[C").key == Key::Right, "Right arrow");
    CHECK(decode("\x1b[D").key == Key::Left, "Left arrow");
    CHECK(decode("\x1b[5~").key == Key::PageUp, "PageUp");
    CHECK(decode("\x1b[6~").key == Key::PageDown, "PageDown");
    CHECK(decode("\x1b[H").key == Key::Home, "Home");
    CHECK(decode("\x1b[F").key == Key::End, "End");
    CHECK(decode("\x1bOP").key == Key::F1, "F1 SS3");

    // Visual Studio shortcuts
    CHECK(decode("\x02").key == Key::CtrlB, "Ctrl+B");
    CHECK(decode("\x0a").key == Key::CtrlJ, "Ctrl+J");
    CHECK(decode("\x10").key == Key::CtrlP, "Ctrl+P");
    CHECK(decode("\x0b").key == Key::CtrlK, "Ctrl+K");
    CHECK(decode("\x0e").key == Key::CtrlN, "Ctrl+N");
    CHECK(decode("\x17").key == Key::CtrlW, "Ctrl+W");
    CHECK(decode("\x14").key == Key::CtrlT, "Ctrl+T");
    CHECK(decode("\x11").key == Key::CtrlQ, "Ctrl+Q");
    CHECK(decode("\x03").key == Key::CtrlC, "Ctrl+C");
    CHECK(decode("\x1b[80;6u").key == Key::CtrlShiftP, "Ctrl+Shift+P (CSI-u)");
    CHECK(decode("\x1b[27;6;80~").key == Key::CtrlShiftP, "Ctrl+Shift+P (xterm modifyOtherKeys)");
    CHECK(decode("\x1b[67;6u").key == Key::CtrlShiftC, "Ctrl+Shift+C (CSI-u)");

    // SGR 1006 Mouse events
    InputEvent click = decode("\x1b[<0;25;12M");
    CHECK(click.key == Key::MouseClick && click.mouse_x == 24 && click.mouse_y == 11, "SGR 1006 MouseClick (x,y)");
    InputEvent rel = decode("\x1b[<0;25;12m");
    CHECK(rel.key == Key::MouseRelease && rel.mouse_x == 24 && rel.mouse_y == 11, "SGR 1006 MouseRelease");
    InputEvent drag = decode("\x1b[<32;30;12M");
    CHECK(drag.key == Key::MouseDrag && drag.mouse_x == 29 && drag.mouse_y == 11, "SGR 1006 MouseDrag");
    InputEvent wup = decode("\x1b[<64;40;10M");
    CHECK(wup.key == Key::MouseWheelUp && wup.mouse_x == 39 && wup.mouse_y == 9, "SGR 1006 MouseWheelUp");
    InputEvent wdn = decode("\x1b[<65;40;10M");
    CHECK(wdn.key == Key::MouseWheelDown && wdn.mouse_x == 39 && wdn.mouse_y == 9, "SGR 1006 MouseWheelDown");
}

void test_demo_composer_header() {
    TuiApp app;
    app.populate_demo_state();
    for (auto [width, height] : {std::pair{80, 24}, {120, 36}, {160, 48}, {240, 70}}) {
        const std::string frame = app.render_plain_snapshot(width, height);
        CHECK(frame.find("/home/") == std::string::npos, "demo frame contains no user home path");
        const size_t title = frame.find("MESSAGE");
        CHECK(title != std::string::npos, "demo composer title is visible");
        if (title == std::string::npos) continue;
        const std::string header = frame.substr(title, frame.find('\n', title) - title);
        CHECK(header.find("──[MODE: MANUAL") != std::string::npos,
              "two border cells separate the composer title and mode badge on the same row");
        CHECK(header.find("]─┐") != std::string::npos, "mode badge and right corner are intact");
    }
}

void test_full_workbench_render_120x36() {
    TuiApp app;
    app.populate_demo_state();

    // Verify default CockpitDock is LeftBottom (compact 7 rows by default, expandable to 12+)!
    CHECK(app.state().layout.cockpit_dock == CockpitDock::LeftBottom,
          "default cockpit dock is LeftBottom");
    CHECK(app.state().layout.cockpit_height == 7,
          "default cockpit height is calm compact 7 rows (CTX/EFF/TOT + Verdict)");
    app.state().layout.cockpit_height = 12; // expand to verify all 12 telemetry rows too

    std::string ansi = app.render_single_frame(120, 36);
    CHECK(!ansi.empty(), "render_single_frame(120, 36) returns non-empty ANSI");
    CHECK(app.render_single_frame(120, 36).empty(), "repeated identical render_single_frame returns 0 bytes");

    std::string plain = app.screen().render_plain_text();
    CHECK(count_lines(plain) == 36, "plain snapshot has exact 36 rows");

    std::istringstream iss(plain);
    std::string line;
    int max_cols = 0;
    while (std::getline(iss, line)) {
        max_cols = std::max(max_cols, utf8_display_width(line));
    }
    CHECK(max_cols == 120, "all rows cleanly fill exact 120 columns without overflow");

    // Header
    CHECK(plain.find("mako") != std::string::npos, "header contains mako");
    CHECK(plain.find("feat/q5k") != std::string::npos, "header contains branch");
    CHECK(plain.find("Qwen3.5-35B") != std::string::npos || plain.find("qwen") != std::string::npos ||
          plain.find(app.state().model_label) != std::string::npos, "header contains active model label");

    // Panel 1: Left Sidebar — PROJECTS tree + quick-pane bar + tabbed FILES | STEPS | CKPT | MCP
    CHECK(plain.find("PROJECTS") != std::string::npos, "PROJECTS title present");
    CHECK(plain.find("[+ New]") != std::string::npos, "PROJECTS [+ New] header button present");
    CHECK(plain.find("▾ warpgrid (2)") != std::string::npos, "expanded warpgrid space with ▾ arrow");
    CHECK(plain.find("▾ warp-harness (2)") != std::string::npos, "expanded warp-harness space with ▾ arrow");
    CHECK(plain.find("▸ letsappmeet (1)") != std::string::npos, "collapsed letsappmeet space with ▸ arrow");
    CHECK(plain.find("[WAIT]") != std::string::npos, "collapsed space shows [WAIT] badge");
    CHECK(plain.find("Q5_K Vulkan") != std::string::npos, "active pane p1 Q5_K Vulkan present");
    CHECK(plain.find("[work]") != std::string::npos, "pane [work] badge present");
    CHECK(plain.find("[done]") != std::string::npos, "pane [done] badge present");
    CHECK(plain.find("FILES") != std::string::npos && plain.find("STEPS") != std::string::npos &&
          plain.find("CKPT") != std::string::npos && plain.find("MCP") != std::string::npos,
          "compact sidebar sub-tabs FILES | STEPS | CKPT | MCP present");
    CHECK(plain.find("spv_q5k.hpp") != std::string::npos, "Explorer file entry present in Files sub-tab");

    // Bottom-Left Default Live Cockpit assertions
    CHECK(plain.find("COCKPIT") != std::string::npos, "Bottom-left Cockpit header present");
    CHECK(plain.find("CTX") != std::string::npos, "Bottom-left Cockpit CTX bar present");
    CHECK(plain.find("EFF") != std::string::npos, "Bottom-left Cockpit EFF bar present");
    CHECK(plain.find("Verdict:") != std::string::npos, "Bottom-left Cockpit Verdict present");
    CHECK(plain.find("Verdict: COMPACT ") != std::string::npos, "Bottom-left Cockpit COMPACT verdict present");
    CHECK(plain.find("Payback: 4.2t") != std::string::npos, "Bottom-left Cockpit Payback 4.2t present");
    CHECK(plain.find("Hit 96%") != std::string::npos, "Bottom-left Cockpit Hit % present");
    CHECK(plain.find("Reread 12%") != std::string::npos, "Bottom-left Cockpit Reread % present");
    CHECK(plain.find("30m 48K") != std::string::npos, "Bottom-left Cockpit 30m spend present");
    CHECK(contains_any_spark_block(plain), "Bottom-left Cockpit Unicode sparkline rendered");
    CHECK(plain.find("RAM 14/32G") != std::string::npos, "Bottom-left Cockpit RAM health present");
    CHECK(plain.find("PSI 0.0% OK") != std::string::npos, "Bottom-left Cockpit PSI health present");
    CHECK(plain.find("Collie ●") != std::string::npos, "Bottom-left Cockpit Collie active badge present");

    // Cycle sidebar sub-tabs to verify STEPS, CKPT & MCP render cleanly
    app.cycle_sidebar_subtab();
    std::string steps_plain = app.render_plain_snapshot(120, 36);
    CHECK(steps_plain.find("Kernel Q5_K SPIR-V") != std::string::npos, "Steps sub-tab renders live plan steps");
    app.cycle_sidebar_subtab();
    std::string ckpt_plain = app.render_plain_snapshot(120, 36);
    CHECK(ckpt_plain.find("#14") != std::string::npos, "Checkpoints sub-tab renders checkpoint #14");
    app.cycle_sidebar_subtab();
    std::string mcp_plain = app.render_plain_snapshot(120, 36);
    CHECK(mcp_plain.find("MCP context7") != std::string::npos, "MCP sub-tab renders MCP integrations");
    app.cycle_sidebar_subtab(); // back to Files

    // Panel 2: Center Chat + Hunk Diff Viewer
    CHECK(plain.find("DIFF · ") != std::string::npos || plain.find("CHAT") != std::string::npos, "Chat/Diff title present");
    CHECK(plain.find("emit_q5k_shader") != std::string::npos, "Diff hunk code present");
    CHECK(plain.find("[a] Accept") != std::string::npos, "Diff action [a] Accept present");
    CHECK(plain.find("[r] Reject") != std::string::npos, "Diff action [r] Reject present");
    CHECK(plain.find("[A] Accept All") != std::string::npos, "Diff action [A] Accept All present");
    CHECK(plain.find("[z] Restore") != std::string::npos, "Diff action [z] Restore present");
    CHECK(plain.find("[Esc] Close") != std::string::npos, "Diff action [Esc] Close present");

    // Panel 4: Clean MESSAGE Composer & VS Code Status Bar (internal logs kept out of typing box; available via /logs)
    CHECK(plain.find("MESSAGE") != std::string::npos || plain.find("SHELL COMMAND") != std::string::npos, "Input/Logs drawer title present");
    CHECK(plain.find("[PASS] test_q5k_parity") == std::string::npos, "Composer typing box stays free of internal log clutter");
    CHECK(wh::tui::utf8_codepoint_width(0x26A1u) == 2, "Wide BMP emoji U+26A1 reports 2 display cols (prevents VTE bottom-row scroll)");
    CHECK(plain.find("M:3 A:1") != std::string::npos, "Status bar git badge counts present");
    CHECK(plain.find("MCP: 2 ok") != std::string::npos, "Status bar MCP count present");
    CHECK(plain.find("F1:Commands") != std::string::npos, "Status bar F1:Commands hint present");

    // Switch to Right Dock and verify classic full-height Right Cockpit breakdown
    app.set_cockpit_dock(CockpitDock::Right);
    std::string right_plain = app.render_plain_snapshot(120, 36);
    CHECK(right_plain.find("COCKPIT (LIVE)") != std::string::npos, "Right Cockpit title present");
    CHECK(right_plain.find("YELLOW") != std::string::npos, "Right Cockpit YELLOW zone present");
    CHECK(right_plain.find("96.4%") != std::string::npos, "Right Cockpit Cache Hit % present");
    CHECK(right_plain.find("48.2K") != std::string::npos, "Right Cockpit Input tokens present");
    CHECK(right_plain.find("1.7K") != std::string::npos, "Right Cockpit Reread tokens present");
    CHECK(right_plain.find("46.5K") != std::string::npos, "Right Cockpit Cached tokens present");
    CHECK(right_plain.find("WarpGrid /status") != std::string::npos, "Right Cockpit WarpGrid /status present");
    CHECK(right_plain.find("Slot #0") != std::string::npos, "Right Cockpit Slot #0 present");
    CHECK(right_plain.find("52.4 tok/s") != std::string::npos, "Right Cockpit Decode tok/s present");
    CHECK(right_plain.find("SSD Cache:") != std::string::npos, "Right Cockpit SSD Cache present");
    CHECK(right_plain.find("3 pruned") != std::string::npos, "Right Cockpit Artifacts pruned present");
    CHECK(right_plain.find("0 (OK)") != std::string::npos, "Right Cockpit Mutations 0 (OK) present");
}

void test_cockpit_zones_and_cache_break_alert() {
    TuiApp app;
    app.populate_demo_state();
    const Theme& t = app.state().theme;

    struct ZoneCase {
        Zone zone;
        const char* label;
        Rgb expected_fg;
        float eff_pct;
    };
    const ZoneCase cases[] = {
        {Zone::Green,  "GREEN",  t.green,  35.0f},
        {Zone::Yellow, "YELLOW", t.yellow, 68.0f},
        {Zone::Orange, "ORANGE", t.orange, 82.0f},
        {Zone::Red,    "RED",    t.red,    95.0f}
    };

    // 1. Check Zone RGB coloring in default LeftBottom dock
    for (const auto& zc : cases) {
        app.state().cockpit.zone = zc.zone;
        app.state().cockpit.effective_ctx_pct = zc.eff_pct;
        app.state().cockpit.prefix_mutations = 0;
        app.render_single_frame(120, 36);
        std::string plain = app.screen().render_plain_text();
        CHECK(plain.find(zc.label) != std::string::npos, "LeftBottom Cockpit renders zone label");

        WorkbenchLayout L = compute_layout(120, 36, app.state());
        int bar_x = L.left_cockpit.x + 4; // first bar cell, after "CTX "
        int bar_y = L.left_cockpit.y + 1; // row below divider
        CHECK(app.screen().at(bar_x, bar_y).bg_rgb() == zc.expected_fg,
              "LeftBottom Cockpit CTX bar uses exact Zone RGB color");
    }

    // CACHE BREAK alert in LeftBottom dock
    app.state().cockpit.prefix_mutations = 2;
    app.state().cockpit.last_mutation_block = 12;
    app.render_single_frame(120, 36);
    std::string lb_alert = app.screen().render_plain_text();
    CHECK(lb_alert.find("CACHE BREAK @ blk 12") != std::string::npos,
          "LeftBottom Cockpit renders CACHE BREAK @ blk 12 alert");

    // 2. Check Zone RGB coloring & CACHE BREAK alert in Right dock
    app.set_cockpit_dock(CockpitDock::Right);
    app.state().cockpit.prefix_mutations = 0;
    for (const auto& zc : cases) {
        app.state().cockpit.zone = zc.zone;
        app.state().cockpit.effective_ctx_pct = zc.eff_pct;
        app.render_single_frame(120, 36);
        WorkbenchLayout L = compute_layout(120, 36, app.state());
        int bar_x = L.right.x + 1 + 4;
        int bar_y = L.right.y + 1;
        CHECK(app.screen().at(bar_x, bar_y).bg_rgb() == zc.expected_fg,
              "Right Cockpit CTX bar uses exact Zone RGB color");
    }

    app.state().cockpit.prefix_mutations = 2;
    app.state().cockpit.last_mutation_block = 12;
    app.render_single_frame(120, 36);
    std::string alert_plain = app.screen().render_plain_text();
    CHECK(alert_plain.find("CACHE BREAK @ blk 12") != std::string::npos,
          "Right Cockpit renders CACHE BREAK @ blk 12 alert");

    WorkbenchLayout L = compute_layout(120, 36, app.state());
    bool found_red_alert = false;
    for (int y = L.right.y + 1; y < L.right.y + L.right.h - 1; ++y) {
        const Cell& c = app.screen().at(L.right.x + 1, y);
        if (app.screen().cell_utf8(L.right.x + 1, y) == "C" &&
            c.fg_rgb() == t.red && c.bg_rgb() == t.bg_diff_del && c.is_bold()) {
            found_red_alert = true;
            break;
        }
    }
    CHECK(found_red_alert, "CACHE BREAK alert rendered in bold red on alert background");
}

void test_spaces_drilldown_and_pane_selection() {
    TuiApp app;
    app.populate_demo_state();

    std::string toggled_space;
    std::string selected_pane;
    std::string new_pane_space;
    std::string closed_pane;
    std::string saved_theme;
    LayoutConfig saved_layout;
    bool layout_saved = false;

    app.on_toggle_space = [&](const std::string& sid) { toggled_space = sid; };
    app.on_select_pane  = [&](const std::string& pid) { selected_pane = pid; };
    app.on_new_pane     = [&](const std::string& sid) { new_pane_space = sid; };
    app.on_close_pane   = [&](const std::string& pid) { closed_pane = pid; };
    app.on_save_layout  = [&](const std::string& th, const LayoutConfig& lc) {
        saved_theme = th;
        saved_layout = lc;
        layout_saved = true;
    };

    app.render_single_frame(120, 36);
    WorkbenchLayout L = compute_layout(120, 36, app.state());
    CHECK(!L.left_spaces.empty(), "left_spaces rect allocated");

    // 1. Click row 0 ("▾ warpgrid (2)") -> collapses warpgrid to "▸ warpgrid (2)"
    app.handle_event(InputEvent{Key::MouseClick, "", L.left_spaces.x + 2, L.left_spaces.y, 0, 0, 0});
    CHECK(!app.state().spaces[0].expanded, "clicking warpgrid space row collapses it");
    CHECK(toggled_space == "warpgrid", "on_toggle_space fired for warpgrid");
    std::string collapsed_snap = app.render_plain_snapshot(120, 36);
    CHECK(collapsed_snap.find("▸ warpgrid (2)") != std::string::npos,
          "collapsed warpgrid renders with ▸ arrow");
    CHECK(collapsed_snap.find("Q5_K Vulkan") == std::string::npos,
          "collapsed warpgrid hides child panes");

    // 2. Press Enter on row 0 (sidebar focused) -> expands warpgrid back to "▾ warpgrid (2)"
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(app.state().spaces[0].expanded, "Enter re-expands warpgrid space");
    std::string expanded_snap = app.render_plain_snapshot(120, 36);
    CHECK(expanded_snap.find("▾ warpgrid (2)") != std::string::npos,
          "re-expanded warpgrid renders with ▾ arrow");
    CHECK(expanded_snap.find("Q5_K Vulkan") != std::string::npos,
          "re-expanded warpgrid reveals child panes");

    // 3. Click collapsed letsappmeet (row 6 in expanded tree: 0=wg, 1=wg-p1, 2=wg-p2, 3=wh, 4=wh-p1, 5=wh-p2, 6=lam)
    app.handle_event(InputEvent{Key::MouseClick, "", L.left_spaces.x + 2, L.left_spaces.y + 6, 0, 0, 0});
    CHECK(app.state().spaces[2].expanded, "clicking letsappmeet expands it");
    CHECK(toggled_space == "letsappmeet", "on_toggle_space fired for letsappmeet");

    // 4. Click pane row 2 (wg-p2 MLA DeepSeek) -> selects active pane & fires on_select_pane
    app.handle_event(InputEvent{Key::MouseClick, "", L.left_spaces.x + 4, L.left_spaces.y + 2, 0, 0, 0});
    CHECK(app.state().active_pane_id == "wg-p2", "clicking pane row sets active_pane_id");
    CHECK(selected_pane == "wg-p2", "on_select_pane callback fired with wg-p2");

    // 5. Keyboard navigation Down + Enter selects pane via keyboard
    app.state().focused_pane = 0;
    app.state().selected_space_row = 3; // wh space
    app.handle_event(InputEvent{Key::Down, "", 0, 0, 0, 0, 0}); // row 4 = wh-p1
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(app.state().active_pane_id == "wh-p1", "keyboard Enter on pane selects wh-p1");
    CHECK(selected_pane == "wh-p1", "on_select_pane fired for wh-p1");

    // 6. Tab escapes sidebar cleanly across visible panes; Alt+1..4 switches sidebar sub-tabs
    CHECK(app.state().sidebar_subtab == 0, "sidebar starts on Files sub-tab");
    app.handle_event(InputEvent{Key::Alt2, "2", 0, 0, 0, 0, 0, MOD_ALT});
    CHECK(app.state().sidebar_subtab == 1, "Alt+2 switches sidebar to Steps");
    app.handle_event(InputEvent{Key::Alt3, "3", 0, 0, 0, 0, 0, MOD_ALT});
    CHECK(app.state().sidebar_subtab == 2, "Alt+3 switches sidebar to Checkpoints");
    app.handle_event(InputEvent{Key::Alt4, "4", 0, 0, 0, 0, 0, MOD_ALT});
    CHECK(app.state().sidebar_subtab == 3, "Alt+4 switches sidebar to MCP");
    app.handle_event(InputEvent{Key::Alt1, "1", 0, 0, 0, 0, 0, MOD_ALT});
    CHECK(app.state().sidebar_subtab == 0, "Alt+1 switches sidebar back to Files");
    app.handle_event(InputEvent{Key::Tab, "", 0, 0, 0, 0, 0, 0});
    CHECK(app.state().focused_pane != 0, "Tab cleanly escapes sidebar to next visible pane");
    app.state().focused_pane = 0;

    // 7. Ctrl+N / Ctrl+W / [ ] resize / Save Layout
    app.handle_event(InputEvent{Key::CtrlN, "", 0, 0, 0, 0, 0});
    CHECK(new_pane_space == "warp-harness", "Ctrl+N invokes on_new_pane for selected space");
    app.handle_event(InputEvent{Key::CtrlW, "", 0, 0, 0, 0, 0});
    CHECK(closed_pane == "wh-p1", "Ctrl+W invokes on_close_pane for active pane");

    int w_before = app.state().layout.left_width;
    app.handle_event(InputEvent{Key::Char, "]", 0, 0, 0, 0, 0});
    CHECK(app.state().layout.left_width == w_before + 2 && app.state().left_width == w_before + 2,
          "']' widens sidebar and keeps mirror synced");
    app.handle_event(InputEvent{Key::Char, "[", 0, 0, 0, 0, 0});
    CHECK(app.state().layout.left_width == w_before, "'[' narrows sidebar back");

    app.execute_palette_command("save_layout");
    CHECK(layout_saved && saved_theme == "dark+" && saved_layout.cockpit_dock == CockpitDock::LeftBottom,
          "save_layout palette command invokes on_save_layout with theme & layout");
}

void test_all_cockpit_dock_modes_and_no_overlap() {
    TuiApp app;
    app.populate_demo_state();

    const CockpitDock expected_cycle[5] = {
        CockpitDock::LeftBottom,
        CockpitDock::Right,
        CockpitDock::Bottom,
        CockpitDock::Hidden,
        CockpitDock::LeftBottom
    };

    for (int step = 0; step < 5; ++step) {
        CHECK(app.state().layout.cockpit_dock == expected_cycle[step],
              "Ctrl+G cycles CockpitDock in exact order LeftBottom->Right->Bottom->Hidden->LeftBottom");

        std::string plain = app.render_plain_snapshot(120, 36);
        CHECK(count_lines(plain) == 36, "dock mode snapshot has exact 36 rows");

        WorkbenchLayout L = compute_layout(120, 36, app.state());
        const Rect panels[] = {
            L.header, L.statusbar, L.left, L.left_toggle_rect,
            L.center_top, L.center_bottom, L.right, L.right_agentcenter, L.right_toggle_rect
        };
        for (int i = 0; i < 9; ++i) {
            CHECK(rect_inside(panels[i], 120, 36), "panel stays strictly inside 120x36 bounds");
            for (int j = i + 1; j < 9; ++j) {
                CHECK(!rects_overlap(panels[i], panels[j]), "no primary layout panels overlap");
            }
        }
        // Check left sidebar internal sub-rects do not overlap
        CHECK(!rects_overlap(L.left_spaces, L.left_subtab_hdr), "left_spaces and subtab hdr do not overlap");
        CHECK(!rects_overlap(L.left_subtab_body, L.left_cockpit), "subtab body and left_cockpit do not overlap");

        if (expected_cycle[step] == CockpitDock::LeftBottom) {
            CHECK(!L.left_cockpit.empty() && L.right.empty() && L.bottom_cockpit.empty(),
                  "LeftBottom allocates only left_cockpit");
            CHECK(plain.find("COCKPIT (LIVE)") != std::string::npos, "LeftBottom renders COCKPIT");
        } else if (expected_cycle[step] == CockpitDock::Right) {
            CHECK(L.left_cockpit.empty() && !L.right.empty() && L.bottom_cockpit.empty(),
                  "Right allocates only right dock");
            CHECK(plain.find("COCKPIT (LIVE)") != std::string::npos, "Right renders COCKPIT");
        } else if (expected_cycle[step] == CockpitDock::Bottom) {
            CHECK(L.left_cockpit.empty() && L.right.empty() && !L.bottom_cockpit.empty(),
                  "Bottom allocates only bottom_cockpit strip");
            CHECK(plain.find("COCKPIT") != std::string::npos && plain.find("Payback: 4.2t") != std::string::npos,
                  "Bottom strip renders COCKPIT + Payback");
        } else {
            CHECK(L.left_cockpit.empty() && L.right.empty() && L.bottom_cockpit.empty(),
                  "Hidden allocates no cockpit region");
            CHECK(L.center_top.w == 120 - L.left.w - L.right_toggle_rect.w,
                  "Hidden gives maximum center width beside right rail");
        }

        // Advance via Ctrl+G (0x07)
        app.handle_event(InputEvent{Key::Char, "\x07", 0, 0, 0, 0, 0});
    }
}

void test_split_vertical_panes() {
    TuiApp app;
    app.populate_demo_state();

    CHECK(app.state().layout.pane_split == PaneSplitMode::Single, "starts in Single pane mode");
    // Toggle via Ctrl+\ (0x1c)
    app.handle_event(InputEvent{Key::Char, "\x1c", 0, 0, 0, 0, 0});
    CHECK(app.state().layout.pane_split == PaneSplitMode::SplitVertical, "Ctrl+\\ toggles SplitVertical");

    std::string plain = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L = compute_layout(120, 36, app.state());
    CHECK(!L.center_primary.empty() && !L.center_secondary.empty(),
          "SplitVertical allocates both primary and secondary panes");
    CHECK(!rects_overlap(L.center_primary, L.center_secondary),
          "primary and secondary split panes do not overlap");
    CHECK(L.center_primary.w + L.center_secondary.w == L.center_top.w,
          "primary + secondary widths fill exact center_top width");
    CHECK(plain.find("DIFF · ") != std::string::npos || plain.find("CHAT") != std::string::npos,
          "primary pane renders in SplitVertical");
    CHECK(plain.find("SPLIT: warp-harness") != std::string::npos,
          "secondary pane title renders in SplitVertical");
    CHECK(plain.find("LeftBottom layout active") != std::string::npos,
          "secondary pane message renders side-by-side cleanly");

    // Toggle back to Single via Command Palette
    app.execute_palette_command("toggle_split_pane");
    CHECK(app.state().layout.pane_split == PaneSplitMode::Single, "palette toggles back to Single");
}

void test_cockpit_loop_verdict_alert() {
    TuiApp app;
    app.populate_demo_state();
    app.state().cockpit.verdict = CockpitVerdict::Loop;
    app.state().cockpit.loop_repeated_max = 3;
    app.state().cockpit.zone = Zone::Red;

    const Theme& t = app.state().theme;

    // 1. LeftBottom dock
    app.set_cockpit_dock(CockpitDock::LeftBottom);
    std::string lb = app.render_plain_snapshot(120, 36);
    CHECK(lb.find("LOOP! (3x)") != std::string::npos, "LeftBottom Cockpit renders LOOP! (3x) alert");
    WorkbenchLayout L_lb = compute_layout(120, 36, app.state());
    bool lb_red_alert = false;
    for (int y = L_lb.left_cockpit.y; y < L_lb.left_cockpit.y + L_lb.left_cockpit.h; ++y) {
        for (int x = L_lb.left_cockpit.x; x < L_lb.left_cockpit.x + L_lb.left_cockpit.w; ++x) {
            const Cell& c = app.screen().at(x, y);
            if (app.screen().cell_utf8(x, y) == "L" &&
                c.fg_rgb() == t.red && c.bg_rgb() == t.bg_diff_del && c.is_bold()) {
                lb_red_alert = true;
                break;
            }
        }
    }
    CHECK(lb_red_alert, "LeftBottom LOOP! alert rendered in bold red on alert background");

    // 2. Right dock
    app.set_cockpit_dock(CockpitDock::Right);
    std::string rt = app.render_plain_snapshot(120, 36);
    CHECK(rt.find("LOOP! (3x)") != std::string::npos, "Right Cockpit renders LOOP! (3x) alert");

    // 3. Bottom dock
    app.set_cockpit_dock(CockpitDock::Bottom);
    std::string bt = app.render_plain_snapshot(120, 36);
    CHECK(bt.find("LOOP! (3x)") != std::string::npos, "Bottom Cockpit renders LOOP! (3x) alert");
}

void test_fuzzy_quick_open_palette_and_hunks() {
    // 1. Deterministic fuzzy_score ranking
    int s_exact  = fuzzy_score("widgets.hpp", "widgets.hpp");
    int s_file   = fuzzy_score("q5k", "src/vulkan/spv_q5k.hpp");
    int s_loose  = fuzzy_score("q5k", "src/quantum/v5/kernel_driver.hpp");
    int s_miss   = fuzzy_score("zzz", "src/vulkan/spv_q5k.hpp");
    CHECK(s_exact > s_file, "exact match outranks partial path match");
    CHECK(s_file > s_loose, "tight consecutive filename match outranks loose subsequence");
    CHECK(s_loose > 0, "valid subsequence returns positive score");
    CHECK(s_miss == -1, "non-matching subsequence returns -1");

    // 2. Quick Open (Ctrl+P) interactive flow
    TuiApp app;
    app.populate_demo_state();
    app.handle_event(InputEvent{Key::CtrlP, "", 0, 0, 0, 0, 0});
    CHECK(app.state().quick_open_visible, "Ctrl+P opens Quick Open modal");
    app.handle_event(InputEvent{Key::Char, "q", 0, 0, 0, 0, 0});
    app.handle_event(InputEvent{Key::Char, "5", 0, 0, 0, 0, 0});
    app.handle_event(InputEvent{Key::Char, "k", 0, 0, 0, 0, 0});
    auto qmatches = filter_quick_open(app.state());
    CHECK(!qmatches.empty() && app.state().files[static_cast<size_t>(qmatches[0])].path == "src/vulkan/spv_q5k.hpp",
          "Quick Open ranks spv_q5k.hpp first for query 'q5k'");
    std::string modal_plain = app.render_plain_snapshot(120, 36);
    CHECK(modal_plain.find("QUICK OPEN (Ctrl+P)") != std::string::npos, "Quick Open modal renders on screen");
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().quick_open_visible, "Enter closes Quick Open");
    CHECK(app.state().files[static_cast<size_t>(app.state().selected_file_idx)].path == "src/vulkan/spv_q5k.hpp",
          "Quick Open Enter selects matched file");

    // 3. Command Palette (F1) filtering & execution (including new layout commands)
    app.handle_event(InputEvent{Key::F1, "", 0, 0, 0, 0, 0});
    CHECK(app.state().palette_visible, "F1 opens Command Palette");
    for (char ch : std::string("monokai")) {
        app.handle_event(InputEvent{Key::Char, std::string(1, ch), 0, 0, 0, 0, 0});
    }
    auto pcmds = filter_palette_commands(app.state().palette_query);
    CHECK(!pcmds.empty() && pcmds[0].id == "theme_monokai", "Palette filters 'monokai' to theme_monokai");
    std::string pal_plain = app.render_plain_snapshot(120, 36);
    CHECK(pal_plain.find("COMMAND PALETTE") != std::string::npos, "Command Palette modal renders");
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().palette_visible, "Enter closes Command Palette");
    CHECK(app.state().theme.name == "monokai", "Command Palette switches theme to monokai");

    auto dock_cmds = filter_palette_commands("Dock Cockpit: Right");
    CHECK(!dock_cmds.empty() && dock_cmds[0].id == "dock_cockpit_right",
          "Palette includes Dock Cockpit: Right command");

    // 4. Hunk Accept / Reject / Accept All / Restore callbacks & state transitions
    int accepted_calls = 0;
    int rejected_calls = 0;
    uint32_t restored_id = 0;
    app.on_accept_hunk = [&](const std::string&, int) { ++accepted_calls; };
    app.on_reject_hunk = [&](const std::string&, int) { ++rejected_calls; };
    app.on_restore_checkpoint = [&](uint32_t cid) { restored_id = cid; };

    app.state().focused_pane = 1;
    app.handle_event(InputEvent{Key::Char, "a", 0, 0, 0, 0, 0});
    CHECK(app.state().pending_diffs[0].hunks[0].decision == HunkDecision::Accepted, "hunk 0 accepted via 'a'");
    CHECK(app.state().active_hunk_idx == 1, "active hunk advances to next pending hunk");
    CHECK(accepted_calls == 1, "on_accept_hunk callback fired");

    app.handle_event(InputEvent{Key::Char, "r", 0, 0, 0, 0, 0});
    CHECK(app.state().pending_diffs[0].hunks[1].decision == HunkDecision::Rejected, "hunk 1 rejected via 'r'");
    CHECK(rejected_calls == 1, "on_reject_hunk callback fired");

    app.execute_palette_command("show_demo_diff");
    app.handle_event(InputEvent{Key::Char, "A", 0, 0, 0, 0, 0});
    CHECK(accepted_calls == 3 && app.state().pending_diffs.empty(),
          "Accept All ('A') accepts every pending hunk and closes the diff");

    // Accept All closes the resolved diff, so reopen one to reach the Restore action
    app.execute_palette_command("show_demo_diff");
    app.handle_event(InputEvent{Key::Char, "z", 0, 0, 0, 0, 0});
    CHECK(restored_id == 14, "Restore ('z') invokes on_restore_checkpoint with latest ckpt #14");

    // 5. Mouse divider drag & panel toggles
    app.render_single_frame(120, 36);
    WorkbenchLayout L = compute_layout(120, 36, app.state());
    int old_lw = app.state().left_width;
    app.handle_event(InputEvent{Key::MouseClick, "", L.left_divider_x, 10, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseDrag,  "", old_lw + 5, 10, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseRelease, "", old_lw + 5, 10, 0, 0, 0});
    CHECK(app.state().left_width > old_lw && app.state().layout.left_width == app.state().left_width,
          "dragging left divider widens Explorer/Spaces sidebar and syncs LayoutConfig");
}

void test_collapsible_directory_tree() {
    TuiApp app;
    app.populate_demo_state();
    app.render_single_frame(120, 36);
    WorkbenchLayout L = compute_layout(120, 36, app.state());

    CHECK(!L.left_subtab_body.empty(), "left_subtab_body allocated for FILES tree");
    auto vis0 = visible_file_indices(app.state());
    CHECK(vis0.size() == app.state().files.size(), "all files visible when no dir is collapsed");

    std::string exp_plain = app.render_plain_snapshot(120, 36);
    CHECK(exp_plain.find("▾ src/") != std::string::npos, "expanded src/ renders ▾ arrow");
    CHECK(exp_plain.find("▾ vulkan/") != std::string::npos, "expanded vulkan/ renders ▾ arrow");
    CHECK(exp_plain.find("spv_q5k.hpp") != std::string::npos, "nested file visible before collapse");

    // 1. Click row 0 ("▾ src/") -> collapses src/ and hides its 5 descendants
    app.handle_event(InputEvent{Key::MouseClick, "", L.left_subtab_body.x + 1, L.left_subtab_body.y, 0, 0, 0});
    CHECK(app.state().collapsed_dirs.count("src/") == 1, "clicking src/ adds it to collapsed_dirs");
    auto vis1 = visible_file_indices(app.state());
    CHECK(vis1.size() == app.state().files.size() - 5, "collapsing src/ hides all 5 descendants");

    std::string col_plain = app.render_plain_snapshot(120, 36);
    CHECK(col_plain.find("▸ src/ (5)") != std::string::npos, "collapsed src/ renders ▸ src/ (5)");
    CHECK(col_plain.find("spv_q5k.hpp") == std::string::npos, "hidden descendant not rendered");
    CHECK(col_plain.find("Makefile") != std::string::npos, "sibling outside src/ remains visible");

    // 2. Click row 0 ("▸ src/ (5)") again -> re-expands src/
    app.handle_event(InputEvent{Key::MouseClick, "", L.left_subtab_body.x + 1, L.left_subtab_body.y, 0, 0, 0});
    CHECK(app.state().collapsed_dirs.empty(), "second click re-expands src/");
    std::string reexp_plain = app.render_plain_snapshot(120, 36);
    CHECK(reexp_plain.find("▾ src/") != std::string::npos, "re-expanded src/ renders ▾ arrow");
    CHECK(reexp_plain.find("spv_q5k.hpp") != std::string::npos, "re-expanded src/ reveals nested files");

    // 3. Click nested dir row 3 ("▾ vulkan/") -> collapses only src/vulkan/ (2 children)
    app.handle_event(InputEvent{Key::MouseClick, "", L.left_subtab_body.x + 2, L.left_subtab_body.y + 3, 0, 0, 0});
    CHECK(app.state().collapsed_dirs.count("src/vulkan/") == 1, "clicking vulkan/ collapses src/vulkan/");
    std::string sub_plain = app.render_plain_snapshot(120, 36);
    CHECK(sub_plain.find("▸ vulkan/ (2)") != std::string::npos, "collapsed vulkan/ renders ▸ vulkan/ (2)");
    CHECK(sub_plain.find("generic_model.hpp") != std::string::npos, "parent dir sibling stays visible");
    CHECK(sub_plain.find("spv_q5k.hpp") == std::string::npos, "vulkan/ child hidden");

    // 4. Keyboard Right (expand), Left (collapse), Space (toggle), Enter (toggle)
    app.handle_event(InputEvent{Key::Right, "", 0, 0, 0, 0, 0});
    CHECK(app.state().collapsed_dirs.empty(), "Right arrow expands collapsed dir");
    app.handle_event(InputEvent{Key::Left, "", 0, 0, 0, 0, 0});
    CHECK(app.state().collapsed_dirs.count("src/vulkan/") == 1, "Left arrow collapses expanded dir");
    app.handle_event(InputEvent{Key::Char, " ", 0, 0, 0, 0, 0});
    CHECK(app.state().collapsed_dirs.empty(), "Space toggles dir open");
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(app.state().collapsed_dirs.count("src/vulkan/") == 1, "Enter toggles dir closed");
}

void test_collapsible_left_sidebar_rail() {
    TuiApp app;
    app.populate_demo_state();
    std::string open_plain = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L0 = compute_layout(120, 36, app.state());

    CHECK(!L0.left_collapse_btn.empty(), "left sidebar exposes clickable [◂] collapse button");
    CHECK(open_plain.find("[◂]") != std::string::npos, "left sidebar header renders [◂]");
    CHECK(L0.left_toggle_rect.empty(), "left rail hidden while sidebar is open");

    // Click [◂] -> collapses entire left sidebar into 2-col ▸ rail
    app.handle_event(InputEvent{Key::MouseClick, "", L0.left_collapse_btn.x + 1, L0.left_collapse_btn.y, 0, 0, 0});
    CHECK(!app.state().layout.show_left_sidebar && !app.state().show_left_sidebar,
          "clicking [◂] collapses left sidebar");

    std::string col_plain = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L1 = compute_layout(120, 36, app.state());
    CHECK(L1.left.empty(), "collapsed left sidebar allocates no full left panel");
    CHECK(L1.left_toggle_rect.x == 0 && L1.left_toggle_rect.w == 2 && L1.left_toggle_rect.h == 34,
          "collapsed left sidebar draws 2-col vertical rail on far left edge");
    CHECK(!rects_overlap(L1.left_toggle_rect, L1.center_top), "left rail does not overlap center_top");
    CHECK(L1.center_top.x == 2, "center_top expands to start right after 2-col left rail");
    int cy = L1.left_toggle_rect.y + L1.left_toggle_rect.h / 2;
    CHECK(app.screen().cell_utf8(0, cy) == "▸", "left rail renders centered ▸ button");

    // Click ▸ rail -> reopens full sidebar
    app.handle_event(InputEvent{Key::MouseClick, "", L1.left_toggle_rect.x, cy, 0, 0, 0});
    CHECK(app.state().layout.show_left_sidebar && app.state().show_left_sidebar,
          "clicking ▸ rail immediately reopens full left sidebar");
    WorkbenchLayout L2 = compute_layout(120, 36, app.state());
    CHECK(!L2.left.empty() && L2.left_toggle_rect.empty(), "reopened sidebar restores full left rect");
}

void test_drag_all_dividers() {
    TuiApp app;
    app.populate_demo_state();
    app.render_single_frame(120, 36);
    WorkbenchLayout L = compute_layout(120, 36, app.state());

    // 1. Left divider drag
    int old_lw = app.state().layout.left_width;
    app.handle_event(InputEvent{Key::MouseClick, "", L.left_divider_x, 12, 0, 0, 0});
    CHECK(app.state().dragging_left_divider, "left divider drag started");
    app.handle_event(InputEvent{Key::MouseDrag, "", old_lw + 6, 12, 0, 0, 0});
    app.render_single_frame(120, 36);
    CHECK(app.screen().cell_utf8(compute_layout(120, 36, app.state()).left_divider_x, 12) == "┃",
          "active left divider highlights with ┃ while dragging");
    app.handle_event(InputEvent{Key::MouseRelease, "", old_lw + 6, 12, 0, 0, 0});
    CHECK(!app.state().dragging_left_divider && app.state().layout.left_width == old_lw + 7,
          "dragging left divider resizes left_width and releases cleanly");

    // 2. Bottom divider drag
    L = compute_layout(120, 36, app.state());
    int old_bh = app.state().layout.bottom_height;
    app.handle_event(InputEvent{Key::MouseClick, "", L.center_bottom.x + 5, L.bottom_divider_y, 0, 0, 0});
    CHECK(app.state().dragging_bottom_divider, "bottom divider drag started");
    app.handle_event(InputEvent{Key::MouseDrag, "", L.center_bottom.x + 5, L.bottom_divider_y - 4, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseRelease, "", L.center_bottom.x + 5, L.bottom_divider_y - 4, 0, 0, 0});
    CHECK(app.state().layout.bottom_height == old_bh + 4 && app.state().bottom_height == old_bh + 4,
          "dragging bottom divider resizes bottom_height");

    // 3. Left Spaces vs Files internal divider drag
    L = compute_layout(120, 36, app.state());
    CHECK(L.left_spaces_divider_y >= 0, "left_spaces_divider_y computed");
    int old_sh = app.state().layout.spaces_height;
    app.handle_event(InputEvent{Key::MouseClick, "", L.left.x + 2, L.left_spaces_divider_y, 0, 0, 0});
    CHECK(app.state().dragging_spaces_divider, "spaces divider drag started");
    app.handle_event(InputEvent{Key::MouseDrag, "", L.left.x + 2, L.left_spaces_divider_y + 3, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseRelease, "", L.left.x + 2, L.left_spaces_divider_y + 3, 0, 0, 0});
    CHECK(app.state().layout.spaces_height == old_sh + 3, "dragging left_spaces_divider_y updates spaces_height");

    // 4. Left Bottom-Left Cockpit internal divider drag
    L = compute_layout(120, 36, app.state());
    CHECK(L.left_cockpit_divider_y >= 0, "left_cockpit_divider_y computed");
    int old_ch = app.state().layout.cockpit_height;
    app.handle_event(InputEvent{Key::MouseClick, "", L.left.x + 3, L.left_cockpit_divider_y, 0, 0, 0});
    CHECK(app.state().dragging_cockpit_divider, "cockpit divider drag started");
    app.handle_event(InputEvent{Key::MouseDrag, "", L.left.x + 3, L.left_cockpit_divider_y - 3, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseRelease, "", L.left.x + 3, L.left_cockpit_divider_y - 3, 0, 0, 0});
    CHECK(app.state().layout.cockpit_height == old_ch + 3, "dragging left_cockpit_divider_y updates cockpit_height");

    // 5. Right AgentCenter / Right Cockpit divider drag
    app.set_agentcenter_open(true);
    app.render_single_frame(120, 36);
    L = compute_layout(120, 36, app.state());
    CHECK(L.right_divider_x >= 0, "right_divider_x computed when AgentCenter open");
    int old_rw = app.state().layout.right_width;
    app.handle_event(InputEvent{Key::MouseClick, "", L.right_divider_x, 12, 0, 0, 0});
    CHECK(app.state().dragging_right_divider, "right divider drag started");
    app.handle_event(InputEvent{Key::MouseDrag, "", L.right_divider_x - 5, 12, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseRelease, "", L.right_divider_x - 5, 12, 0, 0, 0});
    CHECK(app.state().layout.right_width == old_rw + 5 && app.state().right_width == old_rw + 5,
          "dragging right divider widens AgentCenter/right panel");
    app.set_agentcenter_open(false);

    // 6. SplitVertical divider drag
    app.toggle_split_pane();
    app.render_single_frame(120, 36);
    L = compute_layout(120, 36, app.state());
    int old_pw = L.center_primary.w;
    app.handle_event(InputEvent{Key::MouseClick, "", L.split_divider_x, L.center_top.y + 4, 0, 0, 0});
    CHECK(app.state().dragging_split_divider, "split divider drag started");
    app.handle_event(InputEvent{Key::MouseDrag, "", L.split_divider_x + 8, L.center_top.y + 4, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseRelease, "", L.split_divider_x + 8, L.center_top.y + 4, 0, 0, 0});
    WorkbenchLayout L2 = compute_layout(120, 36, app.state());
    CHECK(L2.center_primary.w > old_pw, "dragging split_divider_x widens primary split pane");
}

void test_agentcenter_mini_ondemand_drawer() {
    TuiApp app;
    app.populate_demo_state();

    std::vector<bool> toggle_events;
    app.on_toggle_agentcenter = [&](bool open) { toggle_events.push_back(open); };

    // Closed by default (0% CPU!)
    CHECK(!app.state().layout.agentcenter_open, "AgentCenter Mini closed by default");
    std::string closed_plain = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L0 = compute_layout(120, 36, app.state());
    CHECK(L0.right_agentcenter.empty(), "right_agentcenter empty when closed");
    CHECK(L0.right_toggle_rect.x == 118 && L0.right_toggle_rect.w == 2, "far-right 2-col rail always drawn");
    int cy = L0.right_toggle_rect.y + L0.right_toggle_rect.h / 2;
    CHECK(app.screen().cell_utf8(119, cy) == "◂", "right rail shows ◂ when AgentCenter closed");
    CHECK(closed_plain.find("AGENTCENTER MINI") == std::string::npos, "AgentCenter Mini not rendered when closed");

    // Click right ◂ rail -> opens AgentCenter Mini & fires on_toggle_agentcenter(true)
    app.handle_event(InputEvent{Key::MouseClick, "", 119, cy, 0, 0, 0});
    CHECK(app.state().layout.agentcenter_open, "clicking right ◂ rail opens AgentCenter Mini");
    CHECK(toggle_events.size() == 1 && toggle_events.back() == true, "on_toggle_agentcenter(true) fired");

    std::string open_plain = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L1 = compute_layout(120, 36, app.state());
    CHECK(!L1.right_agentcenter.empty(), "right_agentcenter allocated when open");
    CHECK(!rects_overlap(L1.center_top, L1.right_agentcenter), "AgentCenter does not overlap center_top");
    CHECK(!rects_overlap(L1.right_agentcenter, L1.right_toggle_rect), "AgentCenter does not overlap right rail");
    CHECK(app.screen().cell_utf8(119, cy) == "▸", "right rail switches to ▸ when AgentCenter open");

    CHECK(open_plain.find("AGENTCENTER MINI") != std::string::npos, "AgentCenter header rendered");
    CHECK(open_plain.find("[▸]") != std::string::npos, "AgentCenter close button [▸] rendered");
    CHECK(open_plain.find("RAM 14.2/32GB") != std::string::npos, "AgentCenter RAM health rendered");
    CHECK(open_plain.find("Load 1.42") != std::string::npos, "AgentCenter Load 1m rendered");
    CHECK(open_plain.find("PSI mem 0.0%") != std::string::npos, "AgentCenter PSI rendered");
    CHECK(open_plain.find("Verdict: COMPACT") != std::string::npos, "AgentCenter Verdict rendered");
    CHECK(open_plain.find("warpgrid/p1 at 71%") != std::string::npos, "AgentCenter top insight rendered");
    CHECK(open_plain.find("1. warpgrid/p1") != std::string::npos, "AgentCenter 30m burn ranking rendered");
    CHECK(open_plain.find("[h] Handoff") != std::string::npos, "AgentCenter [h] Handoff hint rendered");
    CHECK(open_plain.find("[r] Refresh") != std::string::npos, "AgentCenter [r] Refresh hint rendered");
    CHECK(open_plain.find("Close (0% CPU)") != std::string::npos, "AgentCenter 0% CPU close hint rendered");

    // Empty insights displays "All healthy"
    app.state().insights.clear();
    std::string healthy_plain = app.render_plain_snapshot(120, 36);
    CHECK(healthy_plain.find("All healthy") != std::string::npos,
          "AgentCenter shows All healthy when no insights");

    // Click [▸] header close button -> closes AgentCenter Mini & fires on_toggle_agentcenter(false)
    app.handle_event(InputEvent{Key::MouseClick, "", L1.agentcenter_close_btn.x + 1, L1.agentcenter_close_btn.y, 0, 0, 0});
    CHECK(!app.state().layout.agentcenter_open, "clicking [▸] closes AgentCenter Mini");
    CHECK(toggle_events.size() == 2 && toggle_events.back() == false, "on_toggle_agentcenter(false) fired");

    // F5 & Command Palette toggle_agentcenter
    app.handle_event(InputEvent{Key::F5, "", 0, 0, 0, 0, 0});
    CHECK(app.state().layout.agentcenter_open, "F5 opens AgentCenter Mini");
    app.execute_palette_command("toggle_agentcenter");
    CHECK(!app.state().layout.agentcenter_open, "palette toggle_agentcenter closes AgentCenter Mini");
}

void test_setup_modal_help_modal_and_mcp_tab() {
    TuiApp app;
    app.populate_demo_state();

    std::string def_prof, pane_prof, space_prof, toggled_ig;
    int rediscover_calls = 0;
    app.on_set_default_profile   = [&](const std::string& id) { def_prof = id; };
    app.on_assign_pane_profile   = [&](const std::string& id) { pane_prof = id; };
    app.on_assign_space_profile  = [&](const std::string& id) { space_prof = id; };
    app.on_rediscover_connections = [&]() { ++rediscover_calls; };
    app.on_toggle_integration    = [&](const std::string& id) { toggled_ig = id; };

    std::string hdr_plain = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L = compute_layout(120, 36, app.state());
    CHECK(!L.header_setup_rect.empty() && !L.header_help_rect.empty() && !L.header_profile_rect.empty(),
          "header exposes clickable Setup, Help & Profile rects");
    CHECK(hdr_plain.find("[⚙ Setup]") != std::string::npos, "header renders [⚙ Setup] badge");
    CHECK(hdr_plain.find("[?]") != std::string::npos, "header renders [?] help badge");
    CHECK(hdr_plain.find("[Profile: Claude Work]") != std::string::npos, "header renders active profile badge");

    // 1. Click [⚙ Setup] -> opens Setup & Connections modal
    app.handle_event(InputEvent{Key::MouseClick, "", L.header_setup_rect.x + 2, L.header_setup_rect.y, 0, 0, 0});
    CHECK(app.state().setup_modal_visible, "clicking [⚙ Setup] opens Setup modal");
    std::string setup_plain = app.render_plain_snapshot(120, 36);
    CHECK(setup_plain.find("SETUP & CONEXOES (F4)") != std::string::npos, "Setup modal title renders");
    CHECK(setup_plain.find("[Default]") != std::string::npos, "Setup modal marks Default profile");
    CHECK(setup_plain.find("OpenRouter") != std::string::npos, "Setup modal lists OpenRouter profile");
    CHECK(setup_plain.find("WarpGrid Local") != std::string::npos, "Setup modal lists WarpGrid Local profile");
    CHECK(setup_plain.find("Definir Default") != std::string::npos, "Setup modal footer renders instructions");

    // Navigate Down -> select claude-pessoal -> Enter sets Default and closes modal cleanly
    app.handle_event(InputEvent{Key::Down, "", 0, 0, 0, 0, 0});
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(def_prof == "claude-pessoal" && app.state().default_profile_id == "claude-pessoal",
          "Enter in Setup modal fires on_set_default_profile and updates default_profile_id");
    CHECK(!app.state().setup_modal_visible, "Enter in Setup modal closes modal cleanly");

    // Reopen with F4 -> Down -> codex-pessoal -> [p] pane, [s] space, [d] rediscover, [Esc] close
    app.handle_event(InputEvent{Key::F4, "", 0, 0, 0, 0, 0});
    app.handle_event(InputEvent{Key::Down, "", 0, 0, 0, 0, 0});
    app.handle_event(InputEvent{Key::Char, "p", 0, 0, 0, 0, 0});
    CHECK(pane_prof == "codex-pessoal", "[p] fires on_assign_pane_profile");
    app.handle_event(InputEvent{Key::Char, "s", 0, 0, 0, 0, 0});
    CHECK(space_prof == "codex-pessoal", "[s] fires on_assign_space_profile");
    app.handle_event(InputEvent{Key::Char, "d", 0, 0, 0, 0, 0});
    CHECK(rediscover_calls == 1, "[d] fires on_rediscover_connections");
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().setup_modal_visible, "Esc closes Setup modal");

    // F4 shortcut toggles Setup modal
    app.handle_event(InputEvent{Key::F4, "", 0, 0, 0, 0, 0});
    CHECK(app.state().setup_modal_visible, "F4 opens Setup modal");
    app.handle_event(InputEvent{Key::F4, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().setup_modal_visible, "F4 closes Setup modal");

    // 2. Quick Help modal via '?' and via clicking [?]
    app.handle_event(InputEvent{Key::Char, "?", 0, 0, 0, 0, 0});
    CHECK(app.state().help_modal_visible, "'?' opens Quick Help modal when input empty");
    std::string help_plain = app.render_plain_snapshot(120, 36);
    CHECK(help_plain.find("AJUDA RAPIDA (?)") != std::string::npos, "Help modal renders title");
    CHECK(help_plain.find("0% CPU") != std::string::npos, "Help modal documents AgentCenter 0% CPU");
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().help_modal_visible, "Esc closes Help modal");

    app.handle_event(InputEvent{Key::MouseClick, "", L.header_help_rect.x + 1, L.header_help_rect.y, 0, 0, 0});
    CHECK(app.state().help_modal_visible, "clicking [?] opens Help modal");
    app.handle_event(InputEvent{Key::Char, "?", 0, 0, 0, 0, 0});
    CHECK(!app.state().help_modal_visible, "'?' closes Help modal");

    // 3. 4th Sidebar Sub-Tab: MCP click & toggle integration
    L = compute_layout(120, 36, app.state());
    CHECK(!L.left_subtab_rects[3].empty(), "MCP sub-tab hit rect allocated");
    app.handle_event(InputEvent{Key::MouseClick, "", L.left_subtab_rects[3].x + 1, L.left_subtab_rects[3].y, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseRelease, "", L.left_subtab_rects[3].x + 1, L.left_subtab_rects[3].y, 0, 0, 0});
    CHECK(app.state().sidebar_subtab == 3, "clicking MCP tab switches sidebar_subtab to 3");

    std::string mcp_plain = app.render_plain_snapshot(120, 36);
    CHECK(mcp_plain.find("Collie Remote") != std::string::npos, "MCP tab renders Collie Remote");
    CHECK(mcp_plain.find("MCP context7") != std::string::npos, "MCP tab renders MCP context7");

    // Click row 0 (Collie Remote) in MCP list -> disables & fires on_toggle_integration("collie")
    app.handle_event(InputEvent{Key::MouseClick, "", L.left_subtab_body.x + 2, L.left_subtab_body.y, 0, 0, 0});
    CHECK(toggled_ig == "collie" && !app.state().integrations[0].enabled,
          "clicking MCP integration toggles enabled state and fires on_toggle_integration");
    std::string mcp_off = app.render_plain_snapshot(120, 36);
    CHECK(mcp_off.find("✗ Collie Remote") != std::string::npos, "disabled integration renders ✗ dot");
}

void test_resize_stress_and_latency() {
    TuiApp app;
    app.populate_demo_state();

    const std::pair<int, int> sizes[] = {
        {80, 24}, {160, 48}, {60, 18}, {40, 12}, {120, 36}, {80, 24}, {160, 48}, {60, 18}
    };

    double max_ms = 0.0;
    double total_ms = 0.0;
    int frames = 0;

    for (auto [w, h] : sizes) {
        auto t0 = std::chrono::steady_clock::now();
        std::string f1 = app.render_single_frame(w, h);
        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        max_ms = std::max(max_ms, ms);
        total_ms += ms;
        ++frames;

        CHECK(!f1.empty(), "resized frame produces ANSI output");
        std::string f2 = app.render_single_frame(w, h);
        CHECK(f2.empty(), "second identical frame after resize emits 0 bytes (0 flicker)");
        CHECK(static_cast<int>(count_lines(app.screen().render_plain_text())) == h,
              "rendered snapshot matches resized height");
    }

    double avg_ms = total_ms / static_cast<double>(frames);
    CHECK(avg_ms < 1.0, "average render latency strictly < 1 ms");
    CHECK(max_ms < 5.0, "max resize render latency < 5 ms");
    std::printf("[PERF] Resize stress (%d frames across 80x24..160x48..60x18): avg=%.3f ms, max=%.3f ms\n",
                frames, avg_ms, max_ms);
}

void test_mobile_termux_responsive_layout_and_overlays() {
    TuiApp app;
    app.populate_demo_state();

    // 1. Responsive viewport detection (mobile < 72 cols or < 20 rows; desktop >= 72x20)
    CHECK(is_mobile_viewport(40, 20), "40x20 is mobile viewport");
    CHECK(is_mobile_viewport(48, 24), "48x24 is mobile viewport");
    CHECK(is_mobile_viewport(60, 24), "60x24 is mobile viewport");
    CHECK(is_mobile_viewport(71, 24), "71x24 is mobile viewport");
    CHECK(is_mobile_viewport(80, 19), "80x19 (<20 rows) is mobile viewport");
    CHECK(!is_mobile_viewport(72, 20), "72x20 is desktop viewport");
    CHECK(!is_mobile_viewport(80, 24), "80x24 is desktop viewport");
    CHECK(!is_mobile_viewport(120, 36), "120x36 is desktop viewport");

    WorkbenchLayout L_desk = compute_layout(120, 36, app.state());
    CHECK(!L_desk.mobile_mode, "L.mobile_mode == false at 120x36");

    // 2. Mobile 48x24 default layout: left sidebar auto-collapsed to 2-col ▸ rail, chat >= 40 cols
    std::string m48 = app.render_plain_snapshot(48, 24);
    CHECK(count_lines(m48) == 24, "48x24 snapshot has exact 24 rows");
    WorkbenchLayout L48 = compute_layout(48, 24, app.state());
    CHECK(L48.mobile_mode, "L.mobile_mode == true at 48x24");
    CHECK(!L48.mobile_sidebar_overlay && !L48.mobile_agentcenter_overlay, "no overlays open by default at 48x24");
    CHECK(L48.left.empty(), "left sidebar auto-collapsed at 48x24");
    CHECK(L48.left_toggle_rect.x == 0 && L48.left_toggle_rect.w == 2 && L48.left_toggle_rect.h == 22,
          "left 2-col ▸ rail allocated at 48x24");
    CHECK(L48.right_toggle_rect.x == 46 && L48.right_toggle_rect.w == 2 && L48.right_toggle_rect.h == 22,
          "right 2-col ◂ rail allocated at 48x24");
    CHECK(L48.center_top.w >= 40, "center chat gets >= 40 cols of width at 48x24");
    CHECK(L48.center_bottom.h >= 4 && L48.center_bottom.h <= 6,
          "bottom drawer stays compact (4-6 rows) at 48x24");
    CHECK(!rects_overlap(L48.left_toggle_rect, L48.center_top), "left rail and center do not overlap at 48x24");
    CHECK(!rects_overlap(L48.center_top, L48.right_toggle_rect), "center and right rail do not overlap at 48x24");

    // Compact mobile header & statusbar at 48x24
    CHECK(!L48.header_setup_rect.empty() && !L48.header_help_rect.empty(),
          "mobile 48x24 header keeps clickable [⚙] and [?]");
    CHECK(!rects_overlap(L48.header_setup_rect, L48.header_help_rect),
          "mobile header [⚙] and [?] never overlap");
    if (!L48.header_profile_rect.empty()) {
        CHECK(!rects_overlap(L48.header_profile_rect, L48.header_setup_rect),
              "mobile header [Profile] and [⚙] never overlap");
    }
    CHECK(m48.find("mako") != std::string::npos, "mobile 48x24 header renders mako");
    CHECK(m48.find("CTX62%") != std::string::npos, "mobile 48x24 header renders compact CTX62%");
    CHECK(m48.find("[⚙]") != std::string::npos, "mobile 48x24 header renders compact [⚙]");
    CHECK(m48.find("[?]") != std::string::npos, "mobile 48x24 header renders compact [?]");
    CHECK(m48.find("CTX 62%") != std::string::npos && m48.find("52t/s") != std::string::npos &&
          m48.find("▸AC") != std::string::npos,
          "mobile 48x24 statusbar renders CTX 62% | verdict | 52t/s | ▸AC");

    // Compact Mobile Diff Action Bar at 48x24 (r.w < 54)
    CHECK(m48.find("[a]Ok [r]No [A]All [z]Undo") != std::string::npos,
          "narrow diff viewer renders compact '[a]Ok [r]No [A]All [z]Undo' at 48x24");

    // 3. Mobile 40x20 ultra-narrow viewport & compact 1-row prompt bar when h < 24
    app.state().cockpit.verdict = CockpitVerdict::Ok;
    std::string m40 = app.render_plain_snapshot(40, 20);
    CHECK(count_lines(m40) == 20, "40x20 snapshot has exact 20 rows");
    WorkbenchLayout L40 = compute_layout(40, 20, app.state());
    CHECK(L40.mobile_mode, "L.mobile_mode == true at 40x20");
    CHECK(L40.center_top.w == 36, "40x20 gives 36/40 cols (90%) to center chat");
    CHECK(!L40.bottom_is_full_drawer && L40.center_bottom.h == 1,
          "40x20 (h < 24) uses compact 1-row prompt bar to maximize chat height");
    CHECK(!L40.header_setup_rect.empty() && !L40.header_help_rect.empty(),
          "40x20 header keeps clickable [⚙] and [?]");
    CHECK(rect_inside(L40.header_setup_rect, 40, 20) && rect_inside(L40.header_help_rect, 40, 20),
          "40x20 header buttons stay strictly inside 40 cols");
    CHECK(m40.find("CTX 62% │ OK │ 52t/s │ ▸AC") != std::string::npos,
          "40x20 statusbar renders exact 'CTX 62% │ OK │ 52t/s │ ▸AC' cleanly");
    CHECK(m40.find("[a]Ok [r]No") != std::string::npos,
          "40x20 diff viewer renders compact [a]Ok [r]No action bar");
    app.state().cockpit.verdict = CockpitVerdict::Compactar;

    // 4. Mobile 60x24 viewport
    std::string m60 = app.render_plain_snapshot(60, 24);
    WorkbenchLayout L60 = compute_layout(60, 24, app.state());
    CHECK(L60.mobile_mode && L60.center_top.w == 56, "60x24 is mobile with 56-col chat area");
    CHECK(count_lines(m60) == 24, "60x24 snapshot has exact 24 rows");

    // 5. Clickable [⚙] and [?] header buttons at 48x24 & responsive modals at 48x24 and 40x20
    app.render_single_frame(48, 24);
    L48 = compute_layout(48, 24, app.state());
    app.handle_event(InputEvent{Key::MouseClick, "", L48.header_setup_rect.x + 1, L48.header_setup_rect.y, 0, 0, 0});
    CHECK(app.state().setup_modal_visible, "clicking [⚙] at 48x24 opens Setup modal");
    std::string setup48 = app.render_plain_snapshot(48, 24);
    CHECK(setup48.find("SETUP & CONEXOES") != std::string::npos, "Setup modal renders cleanly at 48x24");
    Rect smr40 = compute_setup_modal_rect(40, 20);
    CHECK(rect_inside(smr40, 40, 20) && smr40.w >= 30 && smr40.h >= 10,
          "Setup modal clamps cleanly inside 40x20");
    std::string setup40 = app.render_plain_snapshot(40, 20);
    CHECK(count_lines(setup40) == 20 && setup40.find("┌") != std::string::npos && setup40.find("┘") != std::string::npos,
          "Setup modal renders crisp bordered box at 40x20");
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().setup_modal_visible, "Esc closes Setup modal on mobile");

    app.render_single_frame(48, 24);
    L48 = compute_layout(48, 24, app.state());
    app.handle_event(InputEvent{Key::MouseClick, "", L48.header_help_rect.x + 1, L48.header_help_rect.y, 0, 0, 0});
    CHECK(app.state().help_modal_visible, "clicking [?] at 48x24 opens Help modal");
    std::string help48 = app.render_plain_snapshot(48, 24);
    CHECK(help48.find("AJUDA RAPIDA") != std::string::npos, "Help modal renders cleanly at 48x24");
    Rect hmr40 = compute_help_modal_rect(40, 20);
    CHECK(rect_inside(hmr40, 40, 20) && hmr40.w >= 30 && hmr40.h >= 10,
          "Help modal clamps cleanly inside 40x20");
    std::string help40 = app.render_plain_snapshot(40, 20);
    CHECK(count_lines(help40) == 20 && help40.find("┌") != std::string::npos && help40.find("┘") != std::string::npos,
          "Help modal renders crisp bordered box at 40x20");
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().help_modal_visible, "Esc closes Help modal on mobile");

    // 6. Left ▸ rail -> opens mobile sidebar overlay (PROJECTS + FILES|STEPS|CKPT|MCP), interacts, closes via [◂], outside & Esc
    app.render_single_frame(48, 24);
    L48 = compute_layout(48, 24, app.state());
    int left_cy = L48.left_toggle_rect.y + L48.left_toggle_rect.h / 2;
    CHECK(app.screen().cell_utf8(0, left_cy) == "▸", "mobile 48x24 left rail shows ▸");
    app.handle_event(InputEvent{Key::MouseClick, "", 0, left_cy, 0, 0, 0});
    CHECK(app.state().mobile_sidebar_open, "clicking left ▸ opens mobile sidebar overlay");

    std::string ov_plain = app.render_plain_snapshot(48, 24);
    WorkbenchLayout L_ov = compute_layout(48, 24, app.state());
    CHECK(L_ov.mobile_sidebar_overlay && !L_ov.left.empty(), "mobile_sidebar_overlay active with floating left rect");
    CHECK(L_ov.left.w >= 24 && L_ov.left.w <= 34 && L_ov.left.h == 22,
          "mobile sidebar overlay width in [24,34] and full body_h");
    CHECK(L_ov.center_top.w >= 40, "center chat retains full width underneath floating sidebar overlay");
    CHECK(ov_plain.find("PROJECTS") != std::string::npos, "mobile sidebar overlay renders PROJECTS");
    CHECK(ov_plain.find("FILES") != std::string::npos && ov_plain.find("MCP") != std::string::npos,
          "mobile sidebar overlay renders sub-tabs FILES..MCP");

    // Interact inside open mobile sidebar overlay: collapse space, switch sub-tab, collapse dir
    CHECK(app.state().spaces[0].expanded, "warpgrid starts expanded");
    app.handle_event(InputEvent{Key::MouseClick, "", L_ov.left_spaces.x + 2, L_ov.left_spaces.y, 0, 0, 0});
    CHECK(!app.state().spaces[0].expanded, "clicking space inside mobile sidebar overlay collapses warpgrid");
    app.handle_event(InputEvent{Key::MouseClick, "", L_ov.left_spaces.x + 2, L_ov.left_spaces.y, 0, 0, 0});
    CHECK(app.state().spaces[0].expanded, "clicking space again re-expands warpgrid");

    app.handle_event(InputEvent{Key::MouseClick, "", L_ov.left_subtab_rects[3].x + 1, L_ov.left_subtab_rects[3].y, 0, 0, 0});
    CHECK(app.state().sidebar_subtab == 3, "clicking MCP sub-tab inside mobile overlay switches to MCP");
    app.handle_event(InputEvent{Key::MouseClick, "", L_ov.left_subtab_rects[0].x + 1, L_ov.left_subtab_rects[0].y, 0, 0, 0});
    CHECK(app.state().sidebar_subtab == 0, "clicking FILES sub-tab inside mobile overlay switches back to FILES");
    app.handle_event(InputEvent{Key::MouseClick, "", L_ov.left_subtab_body.x + 1, L_ov.left_subtab_body.y, 0, 0, 0});
    CHECK(app.state().collapsed_dirs.count("src/") == 1, "clicking dir inside mobile overlay collapses src/");
    app.handle_event(InputEvent{Key::MouseClick, "", L_ov.left_subtab_body.x + 1, L_ov.left_subtab_body.y, 0, 0, 0});
    CHECK(app.state().collapsed_dirs.empty(), "clicking dir again re-expands src/");

    // Close via [◂] button
    app.handle_event(InputEvent{Key::MouseClick, "", L_ov.left_collapse_btn.x + 1, L_ov.left_collapse_btn.y, 0, 0, 0});
    CHECK(!app.state().mobile_sidebar_open, "clicking [◂] closes mobile sidebar overlay");

    // Reopen via Ctrl+B, close via Esc
    app.handle_event(InputEvent{Key::CtrlB, "", 0, 0, 0, 0, 0});
    CHECK(app.state().mobile_sidebar_open, "Ctrl+B toggles mobile sidebar overlay open");
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().mobile_sidebar_open, "Esc closes mobile sidebar overlay");

    // Reopen via Ctrl+B, close via clicking outside overlay
    app.handle_event(InputEvent{Key::CtrlB, "", 0, 0, 0, 0, 0});
    CHECK(app.state().mobile_sidebar_open, "Ctrl+B reopens mobile sidebar overlay");
    L_ov = compute_layout(48, 24, app.state());
    app.handle_event(InputEvent{Key::MouseClick, "", L_ov.left.x + L_ov.left.w + 2, 10, 0, 0, 0});
    CHECK(!app.state().mobile_sidebar_open, "clicking outside closes mobile sidebar overlay");

    // 7. Right ◂ rail -> opens mobile AgentCenter Mini floating overlay, fires callbacks, closes cleanly
    std::vector<bool> ac_events;
    app.on_toggle_agentcenter = [&](bool open) { ac_events.push_back(open); };

    app.render_single_frame(48, 24);
    L48 = compute_layout(48, 24, app.state());
    int right_cy = L48.right_toggle_rect.y + L48.right_toggle_rect.h / 2;
    CHECK(app.screen().cell_utf8(47, right_cy) == "◂", "mobile 48x24 right rail shows ◂");
    app.handle_event(InputEvent{Key::MouseClick, "", 47, right_cy, 0, 0, 0});
    CHECK(app.state().layout.agentcenter_open, "clicking right ◂ opens mobile AgentCenter Mini overlay");
    CHECK(ac_events.size() == 1 && ac_events.back() == true, "on_toggle_agentcenter(true) fired on mobile");

    std::string ac_plain = app.render_plain_snapshot(48, 24);
    WorkbenchLayout L_ac = compute_layout(48, 24, app.state());
    CHECK(L_ac.mobile_agentcenter_overlay && !L_ac.right_agentcenter.empty(),
          "mobile_agentcenter_overlay active");
    CHECK(L_ac.right_agentcenter.w >= 24 && L_ac.right_agentcenter.w <= 36 && L_ac.right_agentcenter.h == 22,
          "mobile AgentCenter overlay width in [24,36] and full body_h");
    CHECK(L_ac.center_top.w >= 40, "center chat not crushed while mobile AgentCenter overlay is open");
    CHECK(ac_plain.find("AGENTCENTER MINI") != std::string::npos, "mobile AgentCenter Mini renders header");
    CHECK(app.screen().cell_utf8(47, right_cy) == "▸", "right rail flips to ▸ when mobile AgentCenter open");

    // Close via clicking right ▸ rail -> fires on_toggle_agentcenter(false)
    app.handle_event(InputEvent{Key::MouseClick, "", 47, right_cy, 0, 0, 0});
    CHECK(!app.state().layout.agentcenter_open, "clicking right ▸ rail closes mobile AgentCenter Mini");
    CHECK(ac_events.size() == 2 && ac_events.back() == false, "on_toggle_agentcenter(false) fired on mobile");

    // Mutual exclusion: opening left sidebar overlay while AgentCenter is open closes AgentCenter
    app.handle_event(InputEvent{Key::MouseClick, "", 47, right_cy, 0, 0, 0});
    CHECK(app.state().layout.agentcenter_open, "AgentCenter reopened");
    app.handle_event(InputEvent{Key::CtrlB, "", 0, 0, 0, 0, 0});
    CHECK(app.state().mobile_sidebar_open && !app.state().layout.agentcenter_open,
          "opening mobile sidebar closes AgentCenter Mini so overlays never fight");
    CHECK(ac_events.size() == 4 && ac_events.back() == false,
          "closing AgentCenter via sidebar toggle fires on_toggle_agentcenter(false)");
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().mobile_sidebar_open, "Esc cleans up sidebar overlay");

    // 8. Mobile + Desktop resize stress (40x20 -> 48x24 -> 60x24 -> 120x36 -> 48x24) < 1 ms avg
    const std::pair<int, int> m_sizes[] = {
        {40, 20}, {48, 24}, {60, 24}, {120, 36}, {48, 24}, {40, 20}, {60, 24}, {120, 36}
    };
    double m_total_ms = 0.0;
    double m_max_ms   = 0.0;
    int    m_frames   = 0;
    for (auto [w, h] : m_sizes) {
        auto t0 = std::chrono::steady_clock::now();
        std::string f1 = app.render_single_frame(w, h);
        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        m_total_ms += ms;
        m_max_ms = std::max(m_max_ms, ms);
        ++m_frames;
        CHECK(!f1.empty(), "mobile/desktop resize stress emits ANSI frame");
        CHECK(app.render_single_frame(w, h).empty(), "identical second mobile/desktop frame emits 0 bytes");
        CHECK(static_cast<int>(count_lines(app.screen().render_plain_text())) == h,
              "mobile/desktop snapshot matches exact height");
    }
    double m_avg_ms = m_total_ms / static_cast<double>(m_frames);
    CHECK(m_avg_ms < 1.0, "mobile+desktop resize stress average render latency < 1 ms");
    std::printf("[PERF] Mobile+Desktop resize stress (%d frames 40x20..48x24..60x24..120x36): avg=%.3f ms, max=%.3f ms\n",
                m_frames, m_avg_ms, m_max_ms);
}

void test_projetos_quick_panes_and_pane_icons() {
    TuiApp app;
    app.populate_demo_state();

    // Add distinct pane kinds (terminal, claude, gemini) to verify crisp icons/tags
    app.state().spaces[0].panes.push_back(
        {"wg-p3", "warpgrid", "sh", "build", "terminal", "", "main", PaneState::Idle, 0, 0, 0.0f});
    app.state().spaces[1].panes[0].agent_kind = "claude";
    app.state().spaces[1].panes[1].agent_kind = "gemini";

    std::vector<std::pair<std::string, std::string>> created_panes;
    app.on_new_pane_with_kind = [&](const std::string& sid, const std::string& kind) {
        created_panes.emplace_back(sid, kind);
    };
    std::vector<std::string> new_native_panes;
    app.on_new_pane = [&](const std::string& sid) {
        new_native_panes.push_back(sid);
    };

    std::string plain = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L = compute_layout(120, 36, app.state());

    CHECK(plain.find("PROJECTS") != std::string::npos, "PROJECTS sidebar title rendered");
    CHECK(plain.find("[+ New]") != std::string::npos, "PROJECTS [+ New] header button rendered");
    CHECK(!L.left_new_project_btn.empty() && !L.left_collapse_btn.empty(),
          "left sidebar exposes both [+ New] and [◂] clickable rects");
    CHECK(!rects_overlap(L.left_new_project_btn, L.left_collapse_btn),
          "[+ New] and [◂] header buttons do not overlap");

    // Quick-Pane bar exposes native MAKO controls (+Term, +Agent/+Pane, +Model) and NO dead CLI buttons
    CHECK(!L.quick_pane_bar.empty(), "quick_pane_bar rect allocated below project tree");
    CHECK(!rects_overlap(L.left_spaces, L.quick_pane_bar), "quick_pane_bar does not overlap left_spaces");
    CHECK(!rects_overlap(L.quick_pane_bar, L.left_subtab_hdr), "quick_pane_bar does not overlap subtab header");
    CHECK(!L.quick_pane_btns[0].empty() && rect_inside(L.quick_pane_btns[0], 120, 36),
          "quick_pane_btns[0] (+Term) allocated inside viewport");
    CHECK(!L.quick_pane_btns[1].empty() && rect_inside(L.quick_pane_btns[1], 120, 36),
          "quick_pane_btns[1] (+Agent) allocated inside viewport");
    CHECK(L.quick_pane_btns[2].empty() && L.quick_pane_btns[3].empty(),
          "dead quick_pane_btns[2..3] slots removed");
    CHECK(!L.left_btn_model.empty() && rect_inside(L.left_btn_model, 120, 36),
          "left_btn_model (+Model) allocated inside viewport");
    CHECK(!rects_overlap(L.quick_pane_btns[0], L.quick_pane_btns[1]) &&
          !rects_overlap(L.quick_pane_btns[0], L.left_btn_model) &&
          !rects_overlap(L.quick_pane_btns[1], L.left_btn_model),
          "native quick-pane buttons do not overlap each other");
    CHECK(plain.find("+Claude") == std::string::npos &&
          plain.find("+Codex") == std::string::npos &&
          plain.find("+Gemini") == std::string::npos,
          "default sidebar does not render dead +Claude/+Codex/+Gemini buttons");

    // Clicking native quick-pane buttons invokes terminal preset, native new_pane, and model picker
    app.handle_event(InputEvent{Key::MouseClick, "", L.quick_pane_btns[0].x + 1, L.quick_pane_btns[0].y, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseClick, "", L.quick_pane_btns[1].x + 1, L.quick_pane_btns[1].y, 0, 0, 0});
    CHECK(created_panes.size() == 1 && created_panes[0].first == "warpgrid" && created_panes[0].second == "terminal",
          "+Term quick-pane button fires terminal preset for active space");
    CHECK(new_native_panes.size() == 1 && new_native_panes[0] == "warpgrid",
          "+Agent quick-pane button fires native on_new_pane for active space");
    app.handle_event(InputEvent{Key::MouseClick, "", L.left_btn_model.x + 1, L.left_btn_model.y, 0, 0, 0});
    CHECK(app.state().model_picker_visible, "+Model quick-pane button opens Model Picker");
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});

    // Pane icons & colored kind tags in project tree
    CHECK(plain.find("$ sh build") != std::string::npos, "terminal pane renders $ icon");
    CHECK(plain.find("WG p1 Q5_K Vulkan") != std::string::npos, "warpgrid pane renders WG tag");
    CHECK(plain.find("CL p1 TUI v2 Dock") != std::string::npos, "claude pane renders CL tag");

    // Widened sidebar (38 cols -> iw=36) renders full native buttons (+Term +Agent +Model) and NO dead CLI buttons
    app.state().layout.left_width = 38;
    app.state().left_width        = 38;
    std::string wide_plain = app.render_plain_snapshot(120, 36);
    WorkbenchLayout Lw = compute_layout(120, 36, app.state());
    CHECK(wide_plain.find("+Term +Agent +Model ") != std::string::npos, "wide sidebar renders all three actions");
    CHECK(wide_plain.find("+Claude") == std::string::npos, "wide sidebar does NOT render dead +Claude");
    CHECK(wide_plain.find("+Codex") == std::string::npos, "wide sidebar does NOT render dead +Codex");
    CHECK(wide_plain.find("+Gemini") == std::string::npos, "wide sidebar does NOT render dead +Gemini");
    CHECK(!Lw.left_btn_model.empty() && rect_inside(Lw.left_btn_model, 120, 36),
          "left_btn_model allocated inside viewport");
    CHECK(!rects_overlap(Lw.quick_pane_btns[0], Lw.left_btn_model) &&
          !rects_overlap(Lw.quick_pane_btns[1], Lw.left_btn_model),
          "left_btn_model does not overlap quick_pane_btns");
    // Medium sidebar (22 cols -> iw=20) renders +Mod; narrow (18 cols -> iw=16) renders +M
    app.state().layout.left_width = 22;
    app.state().left_width        = 22;
    std::string med_plain = app.render_plain_snapshot(120, 36);
    CHECK(med_plain.find("+Mod") != std::string::npos, "medium sidebar renders +Mod");
    app.state().layout.left_width = 18;
    app.state().left_width        = 18;
    std::string nar_plain = app.render_plain_snapshot(120, 36);
    CHECK(nar_plain.find("+M") != std::string::npos, "narrow sidebar renders +M");
}

void test_welcome_quickstart_card() {
    TuiApp app;
    app.populate_demo_state();
    app.state().messages.clear();
    app.state().pending_diffs.clear();

    std::vector<std::string> presets_fired;
    app.on_new_pane_with_kind = [&](const std::string&, const std::string& kind) {
        presets_fired.push_back(kind);
    };
    int new_pane_clicks = 0;
    app.on_new_pane = [&](const std::string&) { ++new_pane_clicks; };

    std::string plain = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L = compute_layout(120, 36, app.state());

    CHECK(!L.welcome_card_rect.empty(), "empty pane allocates centered welcome_card_rect");
    CHECK(plain.find("mako · Project: warpgrid") != std::string::npos, "Welcome card header renders project name");
    CHECK(plain.find("[+ Terminal]") != std::string::npos, "Welcome card renders [+ Terminal]");
    CHECK(plain.find("[+ New Pane]") != std::string::npos, "Welcome card renders [+ New Pane]");
    CHECK(plain.find("[+ Model]") != std::string::npos, "Welcome card renders [+ Model]");
    CHECK(plain.find("[+ Claude]") == std::string::npos, "Welcome card does NOT render dead [+ Claude]");
    CHECK(plain.find("[+ Codex]") == std::string::npos, "Welcome card does NOT render dead [+ Codex]");
    CHECK(plain.find("[+ Gemini]") == std::string::npos, "Welcome card does NOT render dead [+ Gemini]");
    CHECK(plain.find("[+ Open Project]") != std::string::npos, "Welcome card renders [+ Open Project]");
    CHECK(plain.find("[⚙ Accounts]") != std::string::npos, "Welcome card renders [⚙ Accounts]");
    CHECK(plain.find("[📋 AgenFK]") != std::string::npos, "Welcome card renders [📋 AgenFK]");
    CHECK(plain.find("Ctrl+V") != std::string::npos, "Welcome card renders drag/paste hint");
    CHECK(plain.find("Ctrl+E: New") != std::string::npos, "Welcome card renders shortcuts hint");

    const int active_welcome_slots[6] = {0, 1, 2, 4, 5, 6};
    CHECK(L.welcome_btn_rects[3].empty(), "dead welcome_btn_rects[3] slot is empty");
    for (int a = 0; a < 6; ++a) {
        int i = active_welcome_slots[a];
        CHECK(!L.welcome_btn_rects[i].empty(), "active welcome_btn_rects[i] allocated");
        for (int b = a + 1; b < 6; ++b) {
            int j = active_welcome_slots[b];
            CHECK(!rects_overlap(L.welcome_btn_rects[i], L.welcome_btn_rects[j]),
                  "welcome_btn_rects do not overlap");
        }
    }

    // Click Row 1 buttons: [+ Terminal], [+ New Pane], [+ Model]
    app.handle_event(InputEvent{Key::MouseClick, "", L.welcome_btn_rects[0].x + 1, L.welcome_btn_rects[0].y, 0, 0, 0});
    CHECK(presets_fired.size() == 1 && presets_fired[0] == "terminal",
          "Welcome [+ Terminal] invokes terminal preset");

    app.handle_event(InputEvent{Key::MouseClick, "", L.welcome_btn_rects[1].x + 1, L.welcome_btn_rects[1].y, 0, 0, 0});
    CHECK(new_pane_clicks == 1, "Welcome [+ New Pane] invokes on_new_pane");

    app.handle_event(InputEvent{Key::MouseClick, "", L.welcome_btn_rects[2].x + 1, L.welcome_btn_rects[2].y, 0, 0, 0});
    CHECK(app.state().model_picker_visible, "Welcome [+ Model] opens Model Picker modal");
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});

    // Click Row 2 buttons: [+ Open Project], [⚙ Accounts], [📋 AgenFK]
    app.handle_event(InputEvent{Key::MouseClick, "", L.welcome_btn_rects[4].x + 1, L.welcome_btn_rects[4].y, 0, 0, 0});
    CHECK(app.state().project_modal_visible, "Welcome [+ Open Project] opens Project modal");
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});

    app.handle_event(InputEvent{Key::MouseClick, "", L.welcome_btn_rects[5].x + 1, L.welcome_btn_rects[5].y, 0, 0, 0});
    CHECK(app.state().setup_modal_visible, "Welcome [⚙ Accounts] opens Setup modal");
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});

    app.handle_event(InputEvent{Key::MouseClick, "", L.welcome_btn_rects[6].x + 1, L.welcome_btn_rects[6].y, 0, 0, 0});
    CHECK(app.state().agenfk_modal_visible, "Welcome [📋 AgenFK] opens AgenFK modal");
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});

    // Adding a message restores normal chat stream (Welcome card disappears)
    Message m;
    m.role = Role::User;
    m.content = "Ola cg-har";
    app.state().messages.push_back(m);
    std::string chat_plain = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L_chat = compute_layout(120, 36, app.state());
    CHECK(L_chat.welcome_card_rect.empty(), "Welcome card hidden once pane has a message");
    CHECK(chat_plain.find("Ola cg-har") != std::string::npos, "Normal chat stream renders user message");
}

void test_open_project_modal() {
    TuiApp app;
    app.populate_demo_state();

    std::string opened_path;
    bool opened_git_init = false;
    std::string opened_fk_id;
    int open_calls = 0;
    app.on_open_or_create_project = [&](const std::string& p, bool gi, const std::string& fk) {
        opened_path = p;
        opened_git_init = gi;
        opened_fk_id = fk;
        ++open_calls;
    };

    app.render_single_frame(120, 36);
    WorkbenchLayout L = compute_layout(120, 36, app.state());

    // 1. Click [+ New] button in PROJECTS header -> opens ABRIR / NOVO PROJETO modal
    app.handle_event(InputEvent{Key::MouseClick, "", L.left_new_project_btn.x + 2, L.left_new_project_btn.y, 0, 0, 0});
    CHECK(app.state().project_modal_visible, "clicking [+ New] opens ABRIR / NOVO PROJETO modal");

    std::string m_plain = app.render_plain_snapshot(120, 36);
    CHECK(m_plain.find("NOVO PROJETO / TERMINAL") != std::string::npos, "Project modal title renders");
    CHECK(m_plain.find("[FK]") != std::string::npos, "Project modal renders [FK] badge");
    CHECK(m_plain.find("[dir]") != std::string::npos, "Project modal renders [dir] badge");
    CHECK(m_plain.find("agenfkplus") != std::string::npos, "Project modal lists agenfkplus candidate");
    CHECK(m_plain.find("[Enter] Abrir/Criar") != std::string::npos, "Project modal renders Enter footer");
    CHECK(m_plain.find("[t] Terminal (~)") != std::string::npos, "Project modal renders Terminal footer");
    CHECK(m_plain.find("[g] +git init") != std::string::npos, "Project modal renders git init footer");

    // 2. Down + Enter selects warpgrid and invokes on_open_or_create_project
    app.handle_event(InputEvent{Key::Down, "", 0, 0, 0, 0, 0});
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().project_modal_visible, "Enter closes Project modal");
    CHECK(open_calls == 1 && opened_path == "/workspace/warpgrid" && !opened_git_init && opened_fk_id.empty(),
          "Down + Enter submits selected candidate path without git_init");

    // 3. Ctrl+E opens modal; pressing 'g' with empty input submits candidate 0 (agenfkplus) with git_init=true
    app.handle_event(InputEvent{Key::CtrlE, "", 0, 0, 0, 0, 0});
    CHECK(app.state().project_modal_visible, "Ctrl+E opens Project modal");
    app.handle_event(InputEvent{Key::Char, "g", 0, 0, 0, 0, 0});
    CHECK(!app.state().project_modal_visible, "'g' submits and closes Project modal");
    CHECK(open_calls == 2 && opened_path == "/workspace/agenfkplus" &&
          opened_git_init && opened_fk_id == "proj-agenfkplus",
          "'g' on candidate fires on_open_or_create_project with git_init=true and agenfk_id");

    // 4. Typing a custom new path containing 'g' (~/projects/meu-game) filters and submits new path on Enter
    app.handle_event(InputEvent{Key::CtrlE, "", 0, 0, 0, 0, 0});
    for (char ch : std::string("~/projects/meu-game")) {
        app.handle_event(InputEvent{Key::Char, std::string(1, ch), 0, 0, 0, 0, 0});
    }
    CHECK(app.state().project_modal_visible && app.state().project_path_input == "~/projects/meu-game",
          "typing custom path containing 'g' does not prematurely close Project modal");
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(open_calls == 3 && opened_path == "~/projects/meu-game" && !opened_git_init && opened_fk_id.empty(),
          "Enter submits newly typed custom project path");

    // 5. Responsive clamp on narrow 40x20 mobile
    Rect pmr40 = compute_project_modal_rect(40, 20);
    CHECK(rect_inside(pmr40, 40, 20) && pmr40.w >= 30 && pmr40.h >= 9,
          "Project modal clamps cleanly inside 40x20 mobile viewport");
}

void test_agenfk_board_modal_and_palette() {
    TuiApp app;
    app.populate_demo_state();

    int refresh_calls = 0;
    std::string worked_card;
    std::string opened_ui_card;
    std::string palette_pane_kind;
    app.on_refresh_agenfk   = [&]() { ++refresh_calls; };
    app.on_work_agenfk_card = [&](const std::string& id) { worked_card = id; };
    app.on_open_agenfk_ui   = [&](const std::string& id) { opened_ui_card = id; };
    app.on_new_pane_with_kind = [&](const std::string&, const std::string& k) { palette_pane_kind = k; };

    std::string hdr_plain = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L = compute_layout(120, 36, app.state());
    CHECK(!L.header_agenfk_rect.empty(), "desktop header exposes clickable [📋 FK] rect");
    CHECK(!rects_overlap(L.header_agenfk_rect, L.header_profile_rect) &&
          !rects_overlap(L.header_agenfk_rect, L.header_setup_rect),
          "header [📋 FK] does not overlap Profile or Setup badges");
    CHECK(hdr_plain.find("[📋 FK]") != std::string::npos, "header renders [📋 FK] badge");

    // 1. Click [📋 FK] header badge -> opens AGENFK BOARD modal
    app.handle_event(InputEvent{Key::MouseClick, "", L.header_agenfk_rect.x + 2, L.header_agenfk_rect.y, 0, 0, 0});
    CHECK(app.state().agenfk_modal_visible, "clicking [📋 FK] opens AGENFK BOARD modal");

    std::string fk_plain = app.render_plain_snapshot(120, 36);
    CHECK(fk_plain.find("AGENFK BOARD") != std::string::npos, "AgenFK modal title renders");
    CHECK(fk_plain.find("[TASK]") != std::string::npos && fk_plain.find("#a1b2c3") != std::string::npos,
          "AgenFK modal renders TASK card #a1b2c3");
    CHECK(fk_plain.find("[IN_PROGRESS]") != std::string::npos, "AgenFK modal renders IN_PROGRESS status");
    CHECK(fk_plain.find("[Enter] Trabalhar no card") != std::string::npos, "AgenFK modal renders Enter hint");
    CHECK(fk_plain.find("[u] Abrir Dashboard UI") != std::string::npos, "AgenFK modal renders Dashboard UI hint");
    CHECK(fk_plain.find("[r] Atualizar") != std::string::npos, "AgenFK modal renders Refresh hint");

    // 2. [r] refreshes, [u] opens Dashboard UI, Down + [Enter] works on selected card
    app.handle_event(InputEvent{Key::Char, "r", 0, 0, 0, 0, 0});
    CHECK(refresh_calls == 1, "[r] in AgenFK modal fires on_refresh_agenfk");

    app.handle_event(InputEvent{Key::Char, "u", 0, 0, 0, 0, 0});
    CHECK(opened_ui_card == "a1b2c3d4-0001", "[u] in AgenFK modal fires on_open_agenfk_ui for selected card");

    app.handle_event(InputEvent{Key::Down, "", 0, 0, 0, 0, 0});
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().agenfk_modal_visible, "Enter closes AgenFK modal");
    CHECK(worked_card == "d4e5f6a7-0002", "Down + Enter fires on_work_agenfk_card for second card");

    // 3. Ctrl+F toggles AgenFK modal
    app.handle_event(InputEvent{Key::CtrlF, "", 0, 0, 0, 0, 0});
    CHECK(app.state().agenfk_modal_visible, "Ctrl+F opens AgenFK modal");
    app.handle_event(InputEvent{Key::CtrlF, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().agenfk_modal_visible, "Ctrl+F closes AgenFK modal");

    // 4. Command Palette commands for open_project, open_agenfk, and quick-pane presets
    CHECK(app.execute_palette_command("open_project") && app.state().project_modal_visible,
          "palette open_project opens Project modal");
    CHECK(app.execute_palette_command("open_agenfk") && app.state().agenfk_modal_visible && !app.state().project_modal_visible,
          "palette open_agenfk switches to AgenFK modal");
    app.close_all_modals();
    app.execute_palette_command("new_pane_terminal");
    CHECK(palette_pane_kind == "terminal", "palette new_pane_terminal fires terminal preset");
    CHECK(filter_palette_commands("Nova Pane: Claude").empty() &&
          filter_palette_commands("Nova Pane: Codex").empty() &&
          filter_palette_commands("Nova Pane: Gemini").empty(),
          "dead Claude/Codex/Gemini palette commands removed");

    // 5. Responsive clamp on narrow 40x20 mobile
    Rect fkmr40 = compute_agenfk_modal_rect(40, 20);
    CHECK(rect_inside(fkmr40, 40, 20) && fkmr40.w >= 30 && fkmr40.h >= 9,
          "AgenFK modal clamps cleanly inside 40x20 mobile viewport");
}

void test_novo_terminal_modal_option() {
    TuiApp app;
    app.populate_demo_state();
    app.state().project_candidates = {
        {"Novo Terminal (navegar por cd)", "/workspace", "terminal", ""},
        {"warpgrid", "/workspace/warpgrid", "dir", ""}
    };

    std::string term_dir_cb;
    int term_calls = 0;
    std::string proj_path_cb;
    app.on_open_new_terminal = [&](const std::string& d) {
        ++term_calls;
        term_dir_cb = d;
    };
    app.on_open_or_create_project = [&](const std::string& p, bool, const std::string&) {
        proj_path_cb = p;
    };

    // 1. Open modal -> renders [$] Novo Terminal & [t] Terminal (~)
    app.open_project_modal();
    std::string snap = app.render_plain_snapshot(120, 36);
    CHECK(snap.find("NOVO PROJETO / TERMINAL") != std::string::npos, "Project modal title includes TERMINAL");
    CHECK(snap.find("[$]") != std::string::npos, "Project modal shows [$] badge for terminal candidate");
    CHECK(snap.find("[t] Terminal") != std::string::npos, "Project modal footer shows [t] Terminal (~)");

    // 2. Enter on row 0 (source == "terminal") fires on_open_new_terminal, not on_open_or_create_project
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().project_modal_visible, "Enter on terminal candidate closes modal");
    CHECK(term_calls == 1 && term_dir_cb == "/workspace", "Enter on terminal candidate fires on_open_new_terminal");
    CHECK(proj_path_cb.empty(), "Enter on terminal candidate does not fire on_open_or_create_project");

    // 3. Hotkey [t] when input is empty opens a new terminal
    app.open_project_modal();
    app.state().project_modal_sel = 1; // even if a project row is highlighted
    app.handle_event(InputEvent{Key::Char, "t", 0, 0, 0, 0, 0});
    CHECK(!app.state().project_modal_visible, "[t] closes project modal");
    CHECK(term_calls == 2 && term_dir_cb.empty(), "[t] fires on_open_new_terminal with default (~)");

    // 4. Ctrl+T with typed start path opens terminal in that path
    app.open_project_modal();
    app.state().project_path_input = "/tmp";
    app.handle_event(InputEvent{Key::Char, std::string(1, '\x14'), 0, 0, 0, 0, 0});
    CHECK(!app.state().project_modal_visible, "Ctrl+T closes project modal");
    CHECK(term_calls == 3 && term_dir_cb == "/tmp", "Ctrl+T passes typed path to on_open_new_terminal");
}

void test_model_picker_modal() {
    TuiApp app;
    app.populate_demo_state();

    std::string opened_profile;
    std::string opened_model;
    int open_calls = 0;
    int refresh_calls = 0;
    app.on_open_model_pane = [&](const std::string& pid, const std::string& mid) {
        opened_profile = pid;
        opened_model   = mid;
        ++open_calls;
    };
    app.on_refresh_remote_models = [&]() { ++refresh_calls; };

    app.render_single_frame(120, 36);
    WorkbenchLayout L = compute_layout(120, 36, app.state());
    CHECK(!L.left_btn_model.empty(), "PROJECTS bar exposes clickable +Model button");

    // 1. Click +Model button -> opens Model Picker Modal
    app.handle_event(InputEvent{Key::MouseClick, "", L.left_btn_model.x + 1, L.left_btn_model.y, 0, 0, 0});
    CHECK(app.state().model_picker_visible, "clicking +Model opens Model Picker modal");

    std::string snap = app.render_plain_snapshot(120, 36);
    CHECK(snap.find("ESCOLHER MODELO (F6 / Alt+M)") != std::string::npos,
          "Model Picker modal renders updated box title");
    CHECK(snap.find("Buscar ou digitar model_id:") != std::string::npos,
          "Model Picker renders top search bar");
    CHECK(snap.find("[CLI]") != std::string::npos && snap.find("[TXT]") != std::string::npos &&
          snap.find("[VIS]") != std::string::npos && snap.find("[IMG]") != std::string::npos &&
          snap.find("[VID]") != std::string::npos,
          "Model Picker renders CLI/TXT/VIS/IMG/VID badges");
    CHECK(snap.find("claude-opus-4-6") != std::string::npos, "Model Picker lists Claude model");
    CHECK(snap.find("deepseek/deepseek-v3.2") != std::string::npos, "Model Picker lists OpenRouter DeepSeek");
    CHECK(snap.find("nvidia/llama-3.3-70b-fp4") != std::string::npos, "Model Picker lists DGX Spark model");
    CHECK(snap.find("128K") != std::string::npos && snap.find("1M") != std::string::npos,
          "Model Picker formats context lengths (128K, 1M)");
    CHECK(snap.find("[Enter] Usar Modelo  [Ctrl+R] Atualizar /v1/models") != std::string::npos,
          "Model Picker renders exact footer");

    // Verify semantic badge colors in Screen buffer ([IMG] purple/magenta, [VID] red, [VIS] cyan, [CLI] green)
    const Theme& t = app.state().theme;
    Rect mr = compute_model_picker_modal_rect(120, 36);
    bool found_img_purple = false, found_vid_red = false, found_vis_cyan = false, found_cli_green = false;
    for (int y = mr.y + 3; y < mr.y + mr.h - 2; ++y) {
        for (int x = mr.x + 1; x < mr.x + mr.w - 4; ++x) {
            if (app.screen().cell_utf8(x, y) == "[" && app.screen().cell_utf8(x + 1, y) == "I" &&
                app.screen().cell_utf8(x + 2, y) == "M" && app.screen().at(x, y).fg_rgb() == t.purple) {
                found_img_purple = true;
            }
            if (app.screen().cell_utf8(x, y) == "[" && app.screen().cell_utf8(x + 1, y) == "V" &&
                app.screen().cell_utf8(x + 2, y) == "I" && app.screen().cell_utf8(x + 3, y) == "D" &&
                app.screen().at(x, y).fg_rgb() == t.red) {
                found_vid_red = true;
            }
            if (app.screen().cell_utf8(x, y) == "[" && app.screen().cell_utf8(x + 1, y) == "V" &&
                app.screen().cell_utf8(x + 2, y) == "I" && app.screen().cell_utf8(x + 3, y) == "S" &&
                app.screen().at(x, y).fg_rgb() == t.cyan) {
                found_vis_cyan = true;
            }
            if (app.screen().cell_utf8(x, y) == "[" && app.screen().cell_utf8(x + 1, y) == "C" &&
                app.screen().cell_utf8(x + 2, y) == "L" && app.screen().at(x, y).fg_rgb() == t.green) {
                found_cli_green = true;
            }
        }
    }
    CHECK(found_img_purple && found_vid_red && found_vis_cyan && found_cli_green,
          "Model Picker badges render with exact semantic colors");

    // 2. Ctrl+R fires on_refresh_remote_models; plain 'r' filters search (e.g. "r1", "router")!
    app.handle_event(InputEvent{Key::CtrlR, "", 0, 0, 0, 0, 0});
    CHECK(refresh_calls == 1, "Ctrl+R refreshes /v1/models");
    app.handle_event(InputEvent{Key::Char, "r", 0, 0, 0, 0, 0});
    CHECK(refresh_calls == 1 && app.state().model_picker_query == "r",
          "plain 'r' types into search query instead of hijacking for refresh");
    app.handle_event(InputEvent{Key::Backspace, "", 0, 0, 0, 0, 0});

    // 3. Fuzzy filter "spark" -> selects DGX Spark model on Enter
    for (char ch : std::string("spark")) {
        app.handle_event(InputEvent{Key::Char, std::string(1, ch), 0, 0, 0, 0, 0});
    }
    CHECK(refresh_calls == 1, "typing 'r' inside search query does not trigger refresh");
    auto fm = filter_model_picker_items(app.state());
    CHECK(fm.size() == 1 && app.state().model_picker_items[static_cast<size_t>(fm[0])].profile_id == "dgx-spark",
          "fuzzy filter 'spark' matches DGX Spark model");
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().model_picker_visible, "Enter closes Model Picker");
    CHECK(open_calls == 1 && opened_profile == "dgx-spark" && opened_model == "nvidia/llama-3.3-70b-fp4",
          "Enter fires on_open_model_pane with matched profile_id and model_id");

    // 4. Custom model_id with 0 exact matches renders custom fallback row and opens on Enter
    app.execute_palette_command("open_model_picker");
    CHECK(app.state().model_picker_visible, "palette open_model_picker opens Model Picker");
    std::string custom_id = "x-ai/grok-4-fast-custom";
    for (char ch : custom_id) {
        app.handle_event(InputEvent{Key::Char, std::string(1, ch), 0, 0, 0, 0, 0});
    }
    std::string custom_snap = app.render_plain_snapshot(120, 36);
    CHECK(custom_snap.find("▸ Usar modelo customizado: " + custom_id) != std::string::npos,
          "Model Picker shows custom model fallback row when 0 exact matches");
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().model_picker_visible, "Enter on custom model closes Model Picker");
    CHECK(open_calls == 2 && opened_profile.empty() && opened_model == custom_id,
          "Enter on custom model fires on_open_model_pane with custom model_id");

    // 5. Esc & outside click close modal; responsive clamp on 40x20 mobile
    app.open_model_picker_modal();
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().model_picker_visible, "Esc closes Model Picker");
    Rect mpr40 = compute_model_picker_modal_rect(40, 20);
    CHECK(rect_inside(mpr40, 40, 20) && mpr40.w >= 30 && mpr40.h >= 10,
          "Model Picker clamps cleanly inside 40x20 mobile viewport");
}

void test_setup_modal_inline_api_key_and_dgx_spark_url() {
    TuiApp app;
    app.populate_demo_state();

    std::string saved_key_profile, saved_key_value, added_server_url;
    int key_calls = 0, srv_calls = 0;
    app.on_save_profile_api_key = [&](const std::string& pid, const std::string& key) {
        saved_key_profile = pid;
        saved_key_value   = key;
        ++key_calls;
    };
    app.on_add_remote_server = [&](const std::string& url) {
        added_server_url = url;
        ++srv_calls;
    };

    // 1. Open F4 Setup -> check updated wide footer & compact mobile footer
    app.open_setup_modal();
    std::string wide_snap = app.render_plain_snapshot(120, 36);
    CHECK(wide_snap.find("[Enter]Default [p]Pane [s]Space  [k]API Key  [a]+DGX Spark/URL  [m]Modelos  [d]Detectar") != std::string::npos,
          "F4 Setup wide footer renders inline actions [k]API Key [a]+DGX Spark/URL [m]Modelos");
    std::string compact_snap = app.render_plain_snapshot(48, 24);
    CHECK(compact_snap.find("[Enter]Def [p]Pane [k]Key [a]+URL [m]Mod") != std::string::npos,
          "F4 Setup compact footer renders at 48x24");

    // 2. Select openrouter (index 4), press [k] -> masked API key inline input
    app.state().setup_modal_sel = 4; // openrouter
    app.handle_event(InputEvent{Key::Char, "k", 0, 0, 0, 0, 0});
    CHECK(app.state().setup_input_mode == 1 && app.state().setup_input_target_profile == "openrouter",
          "[k] enters API Key inline input mode for selected profile");

    std::string secret = "sk-or-v1-secret42";
    for (char ch : secret) {
        app.handle_event(InputEvent{Key::Char, std::string(1, ch), 0, 0, 0, 0, 0});
    }
    std::string key_snap = app.render_plain_snapshot(120, 36);
    CHECK(key_snap.find("API Key (openrouter):") != std::string::npos,
          "inline API key bar shows target profile");
    CHECK(key_snap.find(std::string(secret.size(), '*')) != std::string::npos,
          "inline API key bar masks characters with asterisks");
    CHECK(key_snap.find(secret) == std::string::npos,
          "inline API key bar never leaks plaintext secret on screen");
    CHECK(key_snap.find("[Enter] Salvar (0600)") != std::string::npos,
          "inline API key bar renders [Enter] Salvar (0600) hint");

    // Esc cancels inline input without closing Setup modal or firing callback
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});
    CHECK(app.state().setup_modal_visible && app.state().setup_input_mode == 0 && key_calls == 0,
          "Esc cancels inline API key input and stays in Setup modal");

    // Enter saves pasted API key via callback and clears mode
    app.handle_event(InputEvent{Key::Char, "k", 0, 0, 0, 0, 0});
    app.handle_event(InputEvent{Key::Paste, "sk-or-v1-saved99\n", 0, 0, 0, 0, 0});
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(app.state().setup_input_mode == 0 && app.state().setup_input_buffer.empty(),
          "Enter clears inline input state after saving API key");
    CHECK(key_calls == 1 && saved_key_profile == "openrouter" && saved_key_value == "sk-or-v1-saved99",
          "Enter fires on_save_profile_api_key with profile_id and stripped key");

    // 3. Press [a] -> DGX Spark / Remote Server URL inline input
    app.handle_event(InputEvent{Key::Char, "a", 0, 0, 0, 0, 0});
    CHECK(app.state().setup_input_mode == 2, "[a] enters add server URL inline input mode");
    app.handle_event(InputEvent{Key::Paste, "http://dgx-spark:8000", 0, 0, 0, 0, 0});
    std::string url_snap = app.render_plain_snapshot(120, 36);
    CHECK(url_snap.find("URL Servidor / DGX Spark") != std::string::npos &&
          url_snap.find("http://dgx-spark:8000") != std::string::npos,
          "inline URL bar displays DGX Spark prompt and typed URL");
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(app.state().setup_input_mode == 0 && srv_calls == 1 && added_server_url == "http://dgx-spark:8000",
          "Enter fires on_add_remote_server with DGX Spark URL and clears input mode");

    // 4. Press [m] in Setup -> closes Setup and opens Model Picker
    app.handle_event(InputEvent{Key::Char, "m", 0, 0, 0, 0, 0});
    CHECK(!app.state().setup_modal_visible && app.state().model_picker_visible,
          "[m] in Setup closes Setup and opens Model Picker");

    // 5. Palette add_dgx_spark_server opens Setup directly in mode 2; close_all_modals resets everything
    app.execute_palette_command("add_dgx_spark_server");
    CHECK(app.state().setup_modal_visible && app.state().setup_input_mode == 2,
          "palette add_dgx_spark_server opens Setup in URL input mode");
    app.close_all_modals();
    CHECK(!app.state().setup_modal_visible && app.state().setup_input_mode == 0 &&
          !app.state().model_picker_visible && !app.state().memory_modal_visible,
          "close_all_modals closes all modals and resets setup_input_mode");
}

void test_sovereign_memory_modal() {
    TuiApp app;
    app.populate_demo_state();

    int refresh_calls = 0, consolidate_calls = 0;
    std::string pinned_id, forgotten_id;
    bool pinned_val = true;
    app.on_refresh_memory     = [&]() { ++refresh_calls; };
    app.on_consolidate_memory = [&]() { ++consolidate_calls; };
    app.on_toggle_memory_pin  = [&](const std::string& id, bool np) {
        pinned_id  = id;
        pinned_val = np;
    };
    app.on_forget_memory      = [&](const std::string& id) { forgotten_id = id; };

    // 1. Top-bar [Mem] badge clickable and non-overlapping with [📋 FK]
    std::string hdr_plain = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L = compute_layout(120, 36, app.state());
    CHECK(!L.top_memory_badge.empty(), "desktop header exposes clickable [Mem] badge");
    CHECK(!rects_overlap(L.top_memory_badge, L.header_agenfk_rect),
          "[Mem] badge does not overlap [📋 FK] badge");
    CHECK(hdr_plain.find("[Mem]") != std::string::npos, "header renders [Mem] badge");

    // Click [Mem] -> opens Sovereign Memory modal
    app.handle_event(InputEvent{Key::MouseClick, "", L.top_memory_badge.x + 1, L.top_memory_badge.y, 0, 0, 0});
    CHECK(app.state().memory_modal_visible, "clicking [Mem] opens Sovereign Memory modal");

    std::string snap = app.render_plain_snapshot(120, 36);
    CHECK(snap.find("MEMORIA SOBERANA — Global & Projeto (compartilhada entre modelos)") != std::string::npos,
          "Memory modal renders exact title");
    CHECK(snap.find("Global: 1 | Projeto: 1") != std::string::npos,
          "Memory modal renders Global/Projeto stats header");
    CHECK(snap.find("[📌]") != std::string::npos, "Memory modal renders pin badge for pinned memory");
    CHECK(snap.find("[GLOBAL]") != std::string::npos && snap.find("[PROJ]") != std::string::npos,
          "Memory modal renders GLOBAL and PROJ scope badges");
    CHECK(snap.find("[preference]") != std::string::npos && snap.find("[decision]") != std::string::npos,
          "Memory modal renders category tags");
    CHECK(snap.find("claude-opus-4-6") != std::string::npos,
          "Memory modal renders source_model tag");
    CHECK(snap.find("Preferir C++20 puro sem dependencias externas") != std::string::npos,
          "Memory modal renders full content preview line for selected memory");

    // 2. [p] toggle pin, [c] consolidate, [r] refresh when query is empty
    app.handle_event(InputEvent{Key::Char, "p", 0, 0, 0, 0, 0});
    CHECK(!app.state().memory_items[0].pinned && pinned_id == "mem-001" && !pinned_val,
          "[p] toggles pin off and fires on_toggle_memory_pin");
    app.handle_event(InputEvent{Key::Char, "c", 0, 0, 0, 0, 0});
    CHECK(consolidate_calls == 1, "[c] fires on_consolidate_memory");
    app.handle_event(InputEvent{Key::Char, "r", 0, 0, 0, 0, 0});
    CHECK(refresh_calls == 1, "[r] fires on_refresh_memory");

    // 3. Fuzzy search with query containing p/c/x/r does NOT trigger hotkeys
    for (char ch : std::string("spir-v")) {
        app.handle_event(InputEvent{Key::Char, std::string(1, ch), 0, 0, 0, 0, 0});
    }
    CHECK(app.state().memory_modal_query == "spir-v", "typing 'spir-v' edits search query");
    CHECK(refresh_calls == 1 && consolidate_calls == 1 && forgotten_id.empty(),
          "typing 'p'/'r' inside search query does not fire memory hotkeys");
    auto mm = filter_memory_items(app.state());
    CHECK(mm.size() == 1 && app.state().memory_items[static_cast<size_t>(mm[0])].id == "mem-002",
          "fuzzy search filters memory items cleanly");

    // Clear query with Backspace
    for (int i = 0; i < 6; ++i) {
        app.handle_event(InputEvent{Key::Backspace, "", 0, 0, 0, 0, 0});
    }
    CHECK(app.state().memory_modal_query.empty(), "Backspace clears memory search query");

    // 4. Down + [x] forgets second memory (mem-002) and updates project count
    app.handle_event(InputEvent{Key::Down, "", 0, 0, 0, 0, 0});
    app.handle_event(InputEvent{Key::Char, "x", 0, 0, 0, 0, 0});
    CHECK(forgotten_id == "mem-002" && app.state().memory_items.size() == 1 &&
          app.state().memory_project_count == 0,
          "[x] forgets selected memory, updates count, and fires on_forget_memory");

    // 5. Ctrl+Y toggles Memory modal, palette open_memory_modal opens it, mobile clamp OK
    app.handle_event(InputEvent{Key::Char, std::string(1, '\x19'), 0, 0, 0, 0, 0});
    CHECK(!app.state().memory_modal_visible, "Ctrl+Y closes Sovereign Memory modal");
    app.handle_event(InputEvent{Key::Char, std::string(1, '\x19'), 0, 0, 0, 0, 0});
    CHECK(app.state().memory_modal_visible, "Ctrl+Y reopens Sovereign Memory modal");
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().memory_modal_visible, "Esc closes Sovereign Memory modal");

    app.execute_palette_command("open_memory_modal");
    CHECK(app.state().memory_modal_visible, "palette open_memory_modal opens Memory modal");
    Rect memr40 = compute_memory_modal_rect(40, 20);
    CHECK(rect_inside(memr40, 40, 20) && memr40.w >= 30 && memr40.h >= 10,
          "Memory modal clamps cleanly inside 40x20 mobile viewport");
}

void test_f1b_cell24_grapheme_osc8_and_protocols() {
    // 1. 24-byte POD Cell layout & traits
    static_assert(sizeof(Cell) == 24);
    static_assert(std::is_trivially_copyable_v<Cell>);
    static_assert(std::has_unique_object_representations_v<Cell>);
    CHECK(sizeof(Cell) == 24, "F1B: Cell is strictly 24 bytes");

    Theme t = get_theme("dark+");
    Screen scr(40, 8);
    scr.clear(t.bg, t.fg);

    // 2. GraphemePool: ZWJ emoji, combining diacritic, variation selector
    const std::string family = "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7\xE2\x80\x8D\xF0\x9F\x91\xA6"; // 👨‍👩‍👧‍👦
    const std::string e_acute = "e\xCC\x81"; // e + U+0301
    const std::string warn_vs = "\xE2\x9A\xA0\xEF\xB8\x8F"; // ⚠️

    scr.put(0, 0, family, t.fg, t.bg);
    CHECK(scr.at(0, 0).is_grapheme() && scr.at(0, 0).is_wide_lead(), "F1B: ZWJ emoji stored in GraphemePool with wide_lead");
    CHECK(scr.at(1, 0).is_continuation(), "F1B: ZWJ emoji sets continuation cell at x+1");
    CHECK(scr.at(0, 0).extra == fnv1a_32(family), "F1B: ZWJ emoji extra holds FNV-1a 32-bit hash");
    CHECK(scr.cell_utf8(0, 0) == family, "F1B: cell_utf8 reconstructs ZWJ emoji");

    scr.draw_text(4, 0, 20, "Caf" + e_acute + " " + warn_vs + " " + family, t.green, t.bg);
    CHECK(scr.cell_utf8(7, 0) == e_acute, "F1B: draw_text preserves combining diacritic cluster");
    CHECK(scr.at(7, 0).is_grapheme(), "F1B: combining cluster uses GraphemePool");
    CHECK(scr.cell_utf8(9, 0) == warn_vs, "F1B: draw_text preserves VS16 cluster");
    CHECK(scr.grapheme_pool().size() == 3, "F1B: GraphemePool deduplicates repeated family ZWJ emoji");

    // 3. OSC 8 HyperlinkTable + emission + URI change detection
    const std::string uri1 = "https://mako.dev/docs";
    const std::string uri2 = "https://mako.dev/changelog";
    int drawn = scr.draw_hyperlink(0, 2, 20, "Docs", uri1, t.cyan, t.bg);
    CHECK(drawn == 4, "F1B: draw_hyperlink draws 4 columns");
    CHECK(scr.at(0, 2).has_hyperlink() && scr.at(0, 2).is_underline(), "F1B: hyperlink cell has ATTR_HYPERLINK & underline");
    CHECK(scr.cell_hyperlink(0, 2) == uri1, "F1B: cell_hyperlink returns exact URI");

    // 4. put_codepoint fast path + undercurl + reverse + strike
    scr.put_codepoint(0, 3, 'Z', t.yellow, t.bg,
                      static_cast<uint16_t>(ATTR_BOLD | ATTR_REVERSE | ATTR_STRIKE | ATTR_UNDERCURL),
                      Cell::pack_ul(UL_CURLY, t.red));
    CHECK(scr.at(0, 3).glyph == 'Z' && scr.at(0, 3).is_bold() && scr.at(0, 3).is_reverse() &&
          scr.at(0, 3).is_strike() && scr.at(0, 3).is_undercurl() && scr.at(0, 3).ul_style() == UL_CURLY,
          "F1B: put_codepoint sets all POD attrs & curly underline");

    // 5. DEC 2026 Synchronized Output wrapper + OSC 8 + IME cursor
    scr.set_ime_cursor(10, 4, true);
    std::string frame1 = scr.flush_diff();
    CHECK(frame1.rfind("\x1b[?2026h", 0) == 0, "F1B: non-empty flush starts with DEC 2026 begin");
    CHECK(frame1.size() >= 8 && frame1.compare(frame1.size() - 8, 8, "\x1b[?2026l") == 0,
          "F1B: non-empty flush ends with DEC 2026 end");
    CHECK(frame1.find("\x1b]8;;" + uri1 + "\x1b\\") != std::string::npos, "F1B: flush emits OSC 8 open URI");
    CHECK(frame1.find("\x1b]8;;\x1b\\") != std::string::npos, "F1B: flush emits OSC 8 close");
    CHECK(frame1.find(family) != std::string::npos, "F1B: flush emits ZWJ grapheme cluster");
    CHECK(frame1.find("\x1b[5;11H\x1b[?25h") != std::string::npos, "F1B: flush emits IME cursor positioning");
    CHECK(frame1.find("4:3") != std::string::npos && frame1.find("\x1b[58;2;") != std::string::npos,
          "F1B: flush emits curly underline & underline RGB color");

    // Empty second diff is strictly 0 bytes (NO DEC 2026 wrapper!)
    CHECK(scr.flush_diff().empty(), "F1B: identical second flush returns strictly 0 bytes");

    // Updating only the hyperlink URI on same text must trigger diff
    scr.draw_hyperlink(0, 2, 20, "Docs", uri2, t.cyan, t.bg);
    std::string uri_diff = scr.flush_diff();
    CHECK(uri_diff.find("\x1b]8;;" + uri2 + "\x1b\\") != std::string::npos,
          "F1B: URI change on identical text triggers OSC 8 diff");

    // Disabling sync_output omits DEC 2026 markers
    scr.set_sync_output(false);
    scr.set_ime_cursor(0, 0, false);
    scr.put_codepoint(2, 3, 'Q', t.green, t.bg);
    std::string nosync = scr.flush_diff();
    CHECK(nosync.find("\x1b[?2026h") == std::string::npos && nosync.find("\x1b[?2026l") == std::string::npos,
          "F1B: set_sync_output(false) disables DEC 2026 wrapper");
    CHECK(nosync.find("\x1b[?25l") != std::string::npos, "F1B: hiding IME cursor emits DECTCEM hide");

    // 6. Modern Terminal Protocols: Kitty CSI-u, Alt+1..9, SGR 1003 hover, DEC 2048, OSC 52, --no-alt-screen
    auto decode = [](const std::string& bytes) {
        size_t consumed = 0;
        InputEvent ev = Terminal::parse_input_bytes(bytes.data(), bytes.size(), consumed);
        CHECK(consumed == bytes.size(), "F1B decoder consumed full sequence");
        return ev;
    };

    InputEvent se = decode("\x1b[13;2u");
    CHECK(se.key == Key::ShiftEnter && se.modifiers == MOD_SHIFT, "F1B: Kitty Shift+Enter (13;2u)");
    InputEvent ce = decode("\x1b[13;5u");
    CHECK(ce.key == Key::CtrlEnter && ce.modifiers == MOD_CTRL, "F1B: Kitty Ctrl+Enter (13;5u)");
    InputEvent st = decode("\x1b[9;2u");
    CHECK(st.key == Key::BackTab && st.modifiers == MOD_SHIFT, "F1B: Kitty Shift+Tab (9;2u)");
    InputEvent csp = decode("\x1b[112;6u");
    CHECK(csp.key == Key::CtrlShiftP && csp.modifiers == (MOD_CTRL | MOD_SHIFT), "F1B: Kitty Ctrl+Shift+P");
    InputEvent csc = decode("\x1b[99;6u");
    CHECK(csc.key == Key::CtrlShiftC && csc.modifiers == (MOD_CTRL | MOD_SHIFT), "F1B: Kitty Ctrl+Shift+C");
    InputEvent rel_ev = decode("\x1b[13;2:3u");
    CHECK(rel_ev.key == Key::None, "F1B: Kitty key release event (:3) ignored cleanly");

    // Alt+1..9 (both Kitty CSI-u 49;3u..57;3u and legacy \x1b1..\x1b9)
    for (int d = 1; d <= 9; ++d) {
        Key expected = static_cast<Key>(static_cast<uint8_t>(Key::Alt1) + (d - 1));
        InputEvent k_alt = decode("\x1b[" + std::to_string(48 + d) + ";3u");
        CHECK(k_alt.key == expected && k_alt.modifiers == MOD_ALT && k_alt.text == std::to_string(d),
              "F1B: Kitty CSI-u Alt+digit");
        InputEvent l_alt = decode(std::string("\x1b") + std::to_string(d));
        CHECK(l_alt.key == expected && l_alt.modifiers == MOD_ALT && l_alt.text == std::to_string(d),
              "F1B: Legacy ESC+digit Alt+digit");
    }

    // Super modifier bit (9 -> 8 = MOD_SUPER)
    InputEvent sup = decode("\x1b[107;9u");
    CHECK(sup.key == Key::Char && sup.text == "k" && sup.modifiers == MOD_SUPER, "F1B: Kitty Super modifier bitmask");

    // SGR 1006 Mouse Hover (1003h: cb=35 -> motion + button 3)
    InputEvent hover = decode("\x1b[<35;42;18M");
    CHECK(hover.key == Key::MouseMove && hover.mouse_x == 41 && hover.mouse_y == 17,
          "F1B: SGR 1006 cb=35 parses as Key::MouseMove");

    // DEC 2048 In-Band Resize (\x1b[48;<rows>;<cols>;<ypix>;<xpix>t)
    InputEvent rsz = decode("\x1b[48;70;240;1400;2400t");
    CHECK(rsz.key == Key::Resize && rsz.width == 240 && rsz.height == 70,
          "F1B: DEC 2048 in-band resize parses rows/cols into Key::Resize");

    // HIGH-4 regression: DEC 2048 INT_MAX / overflowing / over-cap sizes rejected safely
    {
        InputEvent rsz_intmax = decode("\x1b[48;2147483647;2147483647;0;0t");
        CHECK(rsz_intmax.key == Key::None,
              "HIGH-4: DEC 2048 INT_MAX x INT_MAX rejected safely (no invalid Key::Resize)");

        InputEvent rsz_ovf = decode("\x1b[48;999999999999999999;999999999999999999;0;0t");
        CHECK(rsz_ovf.key == Key::None,
              "HIGH-4: DEC 2048 integer-overflowing sequence rejected safely");

        InputEvent rsz_cells = decode("\x1b[48;2048;4096;0;0t");
        CHECK(rsz_cells.key == Key::None,
              "HIGH-4: DEC 2048 exceeding kMaxScreenCells rejected safely");

        InputEvent rsz_zero = decode("\x1b[48;0;80;0;0t");
        CHECK(rsz_zero.key == Key::None,
              "HIGH-4: DEC 2048 zero rows rejected safely");

        Screen huge_scr;
        huge_scr.resize(1000000, 1000000);
        CHECK(huge_scr.width() > 0 && huge_scr.width() <= kMaxScreenCols &&
                  huge_scr.height() > 0 && huge_scr.height() <= kMaxScreenRows &&
                  static_cast<size_t>(huge_scr.width()) * static_cast<size_t>(huge_scr.height()) <= kMaxScreenCells,
              "HIGH-4: Screen::resize(1000000, 1000000) clamps safely within operational bounds");

        huge_scr.resize(4096, 2048);
        CHECK(static_cast<size_t>(huge_scr.width()) * static_cast<size_t>(huge_scr.height()) <= kMaxScreenCells,
              "HIGH-4: Screen::resize(4096, 2048) respects kMaxScreenCells cap");

        huge_scr.resize(0, -5);
        CHECK(huge_scr.width() == 1 && huge_scr.height() == 1,
              "HIGH-4: Screen::resize(0, -5) clamps safely to 1x1");
    }

    // Medium-5 regression: wide-character orphan partner cell cleanly resets link_id, extra, ul & attrs
    {
        Screen wscr(20, 4);
        wscr.clear(t.bg, t.fg);
        wscr.put_hyperlink(4, 0, "日", "https://mako.dev/wide", t.cyan, t.bg, true, false, true, true);
        CHECK(wscr.at(4, 0).is_wide_lead() && wscr.at(5, 0).is_continuation() &&
                  wscr.at(5, 0).has_hyperlink() && wscr.at(5, 0).link_id != 0,
              "Medium-5: setup wide hyperlink occupies (4,0) lead + (5,0) cont");

        // Overwrite lead -> continuation at (5,0) must be completely cleaned
        wscr.put(4, 0, "A", t.fg, t.bg);
        const Cell& orphan_r = wscr.at(5, 0);
        CHECK(wscr.cell_utf8(5, 0) == " " && orphan_r.attrs == ATTR_NONE &&
                  orphan_r.link_id == 0u && orphan_r.extra == 0u && orphan_r.ul == 0u,
              "Medium-5: overwriting wide lead resets orphaned right continuation attrs/link_id/extra");

        // Overwrite continuation -> lead at (10,0) must be completely cleaned
        wscr.put_hyperlink(10, 0, "本", "https://mako.dev/wide2", t.cyan, t.bg, true, false, false, true);
        wscr.put(11, 0, "B", t.fg, t.bg);
        const Cell& orphan_l = wscr.at(10, 0);
        CHECK(wscr.cell_utf8(10, 0) == " " && orphan_l.attrs == ATTR_NONE &&
                  orphan_l.link_id == 0u && orphan_l.extra == 0u && orphan_l.ul == 0u,
              "Medium-5: overwriting wide continuation resets orphaned left lead attrs/link_id/extra");
    }

    // Medium-6 regression: screen_put_vt_cell right-edge clipping prevents wide spill into adjacent pane
    {
        Screen cscr(20, 4);
        cscr.clear(t.bg, t.fg);
        cscr.put(10, 1, "X", t.red, t.bg, true); // adjacent pane sentinel at x = clip_x1
        wh::tui::screen_put_vt_cell(cscr, 9, 1, /*clip_x1=*/10, "日", 2, t.fg, t.bg, false, false, false, false);
        CHECK(cscr.cell_utf8(9, 1) == " " && !cscr.at(9, 1).is_wide_lead(),
              "Medium-6: width-2 glyph at clip_x1 - 1 clipped cleanly to space");
        CHECK(cscr.cell_utf8(10, 1) == "X" && !cscr.at(10, 1).is_continuation(),
              "Medium-6: adjacent pane cell at clip_x1 untouched by wide glyph clipping");
    }

    // Kitty probe response parser
    int kflags = -1;
    CHECK(Terminal::parse_kitty_probe_response("\x1b[?0u\x1b[?62;c", kflags) && kflags == 0,
          "F1B: Kitty probe detects supported terminal flags");
    CHECK(!Terminal::parse_kitty_probe_response("\x1b[?62;1;2;6;c", kflags),
          "F1B: Kitty probe rejects plain DA1 without ?u reply");

    // OSC 52 Clipboard base64 encoding
    CHECK(Terminal::format_osc52_copy("hello") == "\x1b]52;c;aGVsbG8=\x07", "F1B: OSC 52 base64 (5 bytes)");
    CHECK(Terminal::format_osc52_copy("a") == "\x1b]52;c;YQ==\x07", "F1B: OSC 52 base64 (1 byte == pad)");
    CHECK(Terminal::format_osc52_copy("ab") == "\x1b]52;c;YWI=\x07", "F1B: OSC 52 base64 (2 bytes = pad)");
    CHECK(Terminal::format_osc52_copy("abc") == "\x1b]52;c;YWJj\x07", "F1B: OSC 52 base64 (3 bytes no pad)");
    CHECK(Terminal::format_osc52_copy("") == "\x1b]52;c;\x07", "F1B: OSC 52 empty clipboard clear");

    // --no-alt-screen & mouse hover & DEC 2048 sequence builders
    Terminal term;
    CHECK(term.build_enter_sequences().find("\x1b[?1049h") != std::string::npos, "F1B: alt screen enabled by default");
    CHECK(term.build_enter_sequences().find("\x1b[?2048h") != std::string::npos, "F1B: DEC 2048 enabled by default");
    CHECK(term.build_enter_sequences().find("\x1b[?1003h") == std::string::npos, "F1B: 1003 hover off by default");
    CHECK(term.build_leave_sequences().find("\x1b[<u") != std::string::npos, "F1B: leave always pops Kitty kbd");
    CHECK(term.build_leave_sequences().find("\x1b[?1049l") != std::string::npos, "F1B: leave exits alt screen by default");

    term.set_use_alt_screen(false);
    term.set_mouse_hover(true);
    CHECK(term.build_enter_sequences().find("\x1b[?1049h") == std::string::npos, "F1B: --no-alt-screen skips 1049h");
    CHECK(term.build_enter_sequences().find("\x1b[?1003h") != std::string::npos, "F1B: set_mouse_hover(true) enables 1003h");
    CHECK(term.build_leave_sequences().find("\x1b[?1049l") == std::string::npos, "F1B: --no-alt-screen skips 1049l");
    CHECK(term.build_leave_sequences().find("\x1b[?1003l") != std::string::npos, "F1B: leave disables 1003 hover");
}

void test_w6_tui_interactive_ux() {
    // 1. Pac-Man token-eating animation track progression & wrap
    {
        std::string f0 = format_pacman_track(0, 6);
        std::string f1 = format_pacman_track(1, 6);
        std::string f2 = format_pacman_track(2, 6);
        std::string f5 = format_pacman_track(5, 6);
        std::string f6 = format_pacman_track(6, 6);

        CHECK(f0 == "ᗧ · · · · ·", "W6: Pac-Man frame 0 starts with open mouth and 5 dots");
        CHECK(f1 == "  c · · · ·", "W6: Pac-Man frame 1 eats dot 0 and alternates mouth");
        CHECK(f2 == "    ᗧ · · ·", "W6: Pac-Man frame 2 eats dot 1 leaving empty trail");
        CHECK(f5 == "          c", "W6: Pac-Man frame 5 finishes all dots cleanly");
        CHECK(f6 == f0, "W6: Pac-Man track wraps cleanly at track_len");
        CHECK(utf8_display_width(f0) == 11 && utf8_display_width(f1) == 11 &&
              utf8_display_width(f2) == 11 && utf8_display_width(f5) == 11,
              "W6: Pac-Man track preserves constant column width across frames");
    }

    // 2. LiveActivityState rendering, Welcome Card hiding, streaming & Escape cancel
    {
        TuiApp app;
        app.populate_demo_state();
        app.state().messages.clear();
        app.state().pending_diffs.clear();
        app.state().cockpit.decode_tok_s = 0.0f;

        int cancel_calls = 0;
        app.on_cancel_turn = [&]() { ++cancel_calls; };

        app.state().live.active              = true;
        app.state().live.phase               = "pensando";
        app.state().live.live_tok_s          = 15.9f;
        app.state().live.live_tokens         = 184;
        app.state().live.elapsed_sec         = 4.2;
        app.state().live.anim_frame          = 0;
        app.state().live.streaming_reasoning = "Analisando contrato de layout TUI";
        app.state().live.streaming_content   = "Resposta ao vivo em andamento";

        std::string snap0 = app.render_plain_snapshot(120, 36);
        WorkbenchLayout L_live = compute_layout(120, 36, app.state());
        CHECK(L_live.welcome_card_rect.empty(), "W6: Welcome card hidden while live turn is active");
        CHECK(snap0.find("ᗧ") != std::string::npos, "W6: Live Pac-Man bar renders ᗧ on even frame");
        CHECK(snap0.find("PENSANDO") != std::string::npos, "W6: Live Pac-Man bar renders uppercase PENSANDO phase");
        CHECK(snap0.find("15.9 tok/s") != std::string::npos, "W6: Live Pac-Man bar renders live tok/s");
        CHECK(snap0.find("184 tok") != std::string::npos, "W6: Live Pac-Man bar renders live token count");
        CHECK(snap0.find("4.2s") != std::string::npos, "W6: Live Pac-Man bar renders elapsed seconds");
        CHECK(snap0.find("(Esc cancelar)") != std::string::npos, "W6: Live Pac-Man bar renders Esc cancel hint");
        CHECK(snap0.find("Analisando contrato de layout TUI") != std::string::npos,
              "W6: Live streaming reasoning tail renders in chat pane");
        CHECK(snap0.find("Resposta ao vivo em andamento") != std::string::npos,
              "W6: Live streaming assistant content renders in chat pane");

        app.state().live.anim_frame = 1;
        std::string snap1 = app.render_plain_snapshot(120, 36);
        CHECK(snap1.find("[  c ·") != std::string::npos, "W6: Advancing anim_frame animates Pac-Man chomp");

        app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});
        CHECK(cancel_calls == 1, "W6: Escape during active live turn fires on_cancel_turn");

        // Between turns, last_tok_s still appears in statusbar
        app.state().live.active = false;
        app.state().last_tok_s  = 15.9f;
        std::string idle_snap = app.render_plain_snapshot(120, 36);
        CHECK(idle_snap.find("15.9 tok/s") != std::string::npos,
              "W6: Statusbar preserves last measured tok/s between turns");
    }

    // 3. Clickable & Shift+Tab [PLAN|MANUAL|AUTO] execution mode switcher
    {
        TuiApp app;
        app.populate_demo_state();
        std::vector<int> modes_fired;
        app.on_change_execution_mode = [&](int m) { modes_fired.push_back(m); };

        CHECK(app.state().execution_mode == 1, "W6: Default execution_mode is MANUAL (1)");
        std::string s_manual = app.render_plain_snapshot(120, 36);
        WorkbenchLayout L = compute_layout(120, 36, app.state());
        CHECK(!L.prompt_mode_rect.empty(), "W6: prompt_mode_rect allocated on prompt border");
        CHECK(!L.hdr_btn_mode.empty(), "W6: hdr_btn_mode allocated in desktop header");
        CHECK(!rects_overlap(L.hdr_btn_mode, L.top_memory_badge),
              "W6: hdr_btn_mode does not overlap [Mem] badge");
        CHECK(s_manual.find("[MODE: MANUAL · Shift+Tab->AUTO]") != std::string::npos,
              "W6: Prompt border renders [MODE: MANUAL · Shift+Tab->AUTO]");

        // Click prompt mode pill -> MANUAL (1) -> AUTO (2)
        app.handle_event(InputEvent{Key::MouseClick, "", L.prompt_mode_rect.x + 2, L.prompt_mode_rect.y, 0, 0, 0});
        CHECK(app.state().execution_mode == 2, "W6: Clicking prompt_mode_rect cycles MANUAL -> AUTO");
        std::string s_auto = app.render_plain_snapshot(120, 36);
        CHECK(s_auto.find("[MODE: FULL AUTO · Shift+Tab]") != std::string::npos,
              "W6: Prompt border updates to [MODE: FULL AUTO · Shift+Tab]");

        // Shift+Tab (Key::BackTab) -> AUTO (2) -> PLAN (0)
        app.handle_event(InputEvent{Key::BackTab, "", 0, 0, 0, 0, 0, MOD_SHIFT});
        CHECK(app.state().execution_mode == 0, "W6: Shift+Tab cycles AUTO -> PLAN");
        std::string s_plan = app.render_plain_snapshot(120, 36);
        CHECK(s_plan.find("[MODE: PLAN · Shift+Tab->AUTO]") != std::string::npos,
              "W6: Prompt border updates to [MODE: PLAN · Shift+Tab->AUTO]");

        // Click header mode badge -> PLAN (0) -> MANUAL (1)
        L = compute_layout(120, 36, app.state());
        app.handle_event(InputEvent{Key::MouseClick, "", L.hdr_btn_mode.x + 1, L.hdr_btn_mode.y, 0, 0, 0});
        CHECK(app.state().execution_mode == 1, "W6: Clicking hdr_btn_mode cycles PLAN -> MANUAL");
        CHECK(modes_fired.size() == 3 && modes_fired[0] == 2 && modes_fired[1] == 0 && modes_fired[2] == 1,
              "W6: on_change_execution_mode fired with exact sequence 2, 0, 1");
    }

    // 4. Interactive Permission / Approval Modal (keyboard + arrows + mouse)
    {
        TuiApp app;
        app.populate_demo_state();
        std::vector<int> decisions;
        app.on_resolve_approval = [&](int d) { decisions.push_back(d); };

        app.open_approval_modal("bash", "rm -rf build/tmp", "Comando altera arquivos locais", "MANUAL");
        CHECK(app.state().approval.visible, "W6: open_approval_modal opens modal");

        std::string snap = app.render_plain_snapshot(120, 36);
        WorkbenchLayout L = compute_layout(120, 36, app.state());
        CHECK(!L.approval_modal_rect.empty(), "W6: approval_modal_rect allocated");
        for (int i = 0; i < 3; ++i) {
            CHECK(!L.approval_btn_rects[i].empty(), "W6: approval_btn_rects[i] allocated");
            for (int j = i + 1; j < 3; ++j) {
                CHECK(!rects_overlap(L.approval_btn_rects[i], L.approval_btn_rects[j]),
                      "W6: approval_btn_rects do not overlap");
            }
        }
        CHECK(snap.find("AUTORIZACAO NECESSARIA") != std::string::npos, "W6: Approval modal title rendered");
        CHECK(snap.find("bash") != std::string::npos, "W6: Approval modal renders tool_name");
        CHECK(snap.find("rm -rf build/tmp") != std::string::npos, "W6: Approval modal renders target");
        CHECK(snap.find("Comando altera arquivos locais") != std::string::npos, "W6: Approval modal renders reason");
        CHECK(snap.find("[1/a]") != std::string::npos && snap.find("[2/s]") != std::string::npos &&
              snap.find("[3/n]") != std::string::npos,
              "W6: Approval modal renders all 3 action buttons");

        // Hotkeys 1/a -> 1, 2/s -> 2, 3/n/Esc -> 0
        app.handle_event(InputEvent{Key::Char, "1", 0, 0, 0, 0, 0});
        CHECK(!app.state().approval.visible && decisions.back() == 1, "W6: '1' resolves AllowOnce (1)");

        app.open_approval_modal("bash", "t", "r", "MANUAL");
        app.handle_event(InputEvent{Key::Char, "a", 0, 0, 0, 0, 0});
        CHECK(!app.state().approval.visible && decisions.back() == 1, "W6: 'a' resolves AllowOnce (1)");

        app.open_approval_modal("bash", "t", "r", "MANUAL");
        app.handle_event(InputEvent{Key::Char, "2", 0, 0, 0, 0, 0});
        CHECK(!app.state().approval.visible && decisions.back() == 2, "W6: '2' resolves AllowSession (2)");

        app.open_approval_modal("bash", "t", "r", "MANUAL");
        app.handle_event(InputEvent{Key::Char, "s", 0, 0, 0, 0, 0});
        CHECK(!app.state().approval.visible && decisions.back() == 2, "W6: 's' resolves AllowSession (2)");

        app.open_approval_modal("bash", "t", "r", "MANUAL");
        app.handle_event(InputEvent{Key::Char, "3", 0, 0, 0, 0, 0});
        CHECK(!app.state().approval.visible && decisions.back() == 0, "W6: '3' resolves Deny (0)");

        app.open_approval_modal("bash", "t", "r", "MANUAL");
        app.handle_event(InputEvent{Key::Char, "n", 0, 0, 0, 0, 0});
        CHECK(!app.state().approval.visible && decisions.back() == 0, "W6: 'n' resolves Deny (0)");

        app.open_approval_modal("bash", "t", "r", "MANUAL");
        app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0});
        CHECK(!app.state().approval.visible && decisions.back() == 0, "W6: Escape resolves Deny (0)");

        // Right + Enter -> AllowSession (2)
        app.open_approval_modal("bash", "t", "r", "MANUAL");
        app.handle_event(InputEvent{Key::Right, "", 0, 0, 0, 0, 0});
        CHECK(app.state().approval.selected == 1, "W6: Right moves selection to AllowSession");
        app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
        CHECK(!app.state().approval.visible && decisions.back() == 2, "W6: Enter confirms AllowSession (2)");

        // Mouse clicks on all 3 buttons -> 1, 2, 0
        const int expected_btn_decisions[3] = {1, 2, 0};
        for (int bi = 0; bi < 3; ++bi) {
            app.open_approval_modal("write_file", "foo.cpp", "Editar arquivo", "MANUAL");
            app.render_single_frame(120, 36);
            L = compute_layout(120, 36, app.state());
            app.handle_event(InputEvent{Key::MouseClick, "",
                                        L.approval_btn_rects[bi].x + 1,
                                        L.approval_btn_rects[bi].y, 0, 0, 0});
            CHECK(!app.state().approval.visible && decisions.back() == expected_btn_decisions[bi],
                  "W6: Mouse click on approval button resolves exact decision");
        }
    }

    // 5. Sidebar FILES on_change_directory navigation (".." & directories)
    {
        TuiApp app;
        app.populate_demo_state();
        app.state().files.insert(app.state().files.begin(), ExplorerEntry{"..", "..", true, 0, ' ', true});
        app.state().focused_pane = 0;
        app.state().sidebar_focus_section = 1;
        app.state().sidebar_subtab = 0;
        app.state().selected_file_idx = 0;

        std::vector<std::string> dirs_changed;
        app.on_change_directory = [&](const std::string& d) { dirs_changed.push_back(d); };

        app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
        CHECK(dirs_changed.size() == 1 && dirs_changed[0] == "..",
              "W6: Pressing Enter on '..' invokes on_change_directory('..')");

        app.state().selected_file_idx = 1; // "src/"
        app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
        CHECK(dirs_changed.size() == 2 && dirs_changed[1] == "src/",
              "W6: Pressing Enter on directory invokes on_change_directory('src/')");

        // Clicking arrow column collapses dir without firing on_change_directory; clicking dir name fires it
        app.render_single_frame(120, 36);
        WorkbenchLayout L = compute_layout(120, 36, app.state());
        app.handle_event(InputEvent{Key::MouseClick, "", L.left_subtab_body.x, L.left_subtab_body.y + 1, 0, 0, 0});
        CHECK(dirs_changed.size() == 2 && app.state().collapsed_dirs.count("src/") == 1,
              "W6: Clicking ▾ arrow toggles collapse without cd");
        app.handle_event(InputEvent{Key::MouseClick, "", L.left_subtab_body.x + 3, L.left_subtab_body.y + 1, 0, 0, 0});
        CHECK(dirs_changed.size() == 3 && dirs_changed[2] == "src/",
              "W6: Clicking directory name past arrow invokes on_change_directory");
    }

    // 6. Gamification badge, Supervisor alert, workspace_dir, git_remote_label & command hints
    {
        TuiApp app;
        app.populate_demo_state();
        app.state().gamification_badge = "⚡ Executor · Nota A+ · Eco: 14.2K tok";
        app.state().supervisor_alert   = "[⚠ L5] testes OK sem run novo";
        app.state().workspace_dir      = "/tmp/mako-demo-ws";
        app.state().git_remote_label   = "github.com/user/mako";

        std::string snap = app.render_plain_snapshot(120, 36);
        CHECK(snap.find("Executor") != std::string::npos && snap.find("Nota A+") != std::string::npos,
              "W6: gamification_badge renders cleanly in statusbar");
        CHECK(snap.find("[⚠ L5] testes OK sem run novo") != std::string::npos,
              "W6: supervisor_alert renders cleanly as warning banner above prompt");
        CHECK(snap.find("/tmp/mako-demo-ws") != std::string::npos,
              "W6: workspace_dir renders visibly in chat breadcrumb");
        CHECK(snap.find("github.com/user/mako") != std::string::npos,
              "W6: git_remote_label renders visibly in header/breadcrumb");
        CHECK(snap.find("!ls !cd !rm") != std::string::npos && snap.find("/mode") != std::string::npos,
              "W6: Prompt placeholder hints !ls !cd !rm · /skill · /mcp · /mode");

        app.open_help_modal();
        std::string hsnap = app.render_plain_snapshot(120, 36);
        CHECK(hsnap.find("Shift+Tab") != std::string::npos && hsnap.find("!ls !cd !rm") != std::string::npos,
              "W6: Help modal documents Shift+Tab and !ls !cd !rm · /skill · /mcp · /mode");
    }
}

void test_ux_keyboard_and_model_fixes() {
    auto decode = [](std::string_view seq) {
        size_t consumed = 0;
        return Terminal::parse_input_bytes(seq.data(), seq.size(), consumed);
    };

    // 1. SS3 arrows & keypad Enter must decode properly (never Escape + "OA")
    CHECK(decode("\x1bOA").key == Key::Up,    "SS3 Up arrow decodes cleanly");
    CHECK(decode("\x1bOB").key == Key::Down,  "SS3 Down arrow decodes cleanly");
    CHECK(decode("\x1bOC").key == Key::Right, "SS3 Right arrow decodes cleanly");
    CHECK(decode("\x1bOD").key == Key::Left,  "SS3 Left arrow decodes cleanly");
    CHECK(decode("\x1bOM").key == Key::Enter, "SS3 Keypad Enter decodes cleanly");

    // 2. CSI F1-F4 (plain & modified) + VT220 F6-F12
    CHECK(decode("\x1b[P").key == Key::F1,     "CSI F1 (\\x1b[P)");
    CHECK(decode("\x1b[1;1S").key == Key::F4,  "CSI modified F4 (\\x1b[1;1S)");
    CHECK(decode("\x1b[17~").key == Key::F6,   "VT220 F6 (\\x1b[17~)");
    CHECK(decode("\x1b[15;1~").key == Key::F5, "Modified VT220 F5 (\\x1b[15;1~)");

    // 3. Kitty CSI-u shifted letters, shifted codepoint, keypad Enter, and Alt+M
    {
        InputEvent ev_sh = decode("\x1b[97;2u");
        CHECK(ev_sh.key == Key::Char && ev_sh.text == "A", "Kitty CSI-u Shift+a produces uppercase 'A'");
        InputEvent ev_sh2 = decode("\x1b[47:63;2u");
        CHECK(ev_sh2.key == Key::Char && ev_sh2.text == "?", "Kitty CSI-u shifted codepoint 47:63 produces '?'");
        CHECK(decode("\x1b[57414u").key == Key::Enter, "Kitty CSI-u keypad Enter (57414) produces Enter");
        InputEvent ev_altm = decode("\x1bm");
        CHECK(ev_altm.key == Key::Char && ev_altm.text == "m" && (ev_altm.modifiers & MOD_ALT) != 0,
              "Legacy Alt+m decodes as Char 'm' with MOD_ALT");
        InputEvent ev_alte = decode("\x1b\r");
        CHECK(ev_alte.key == Key::Enter && (ev_alte.modifiers & MOD_ALT) != 0,
              "Legacy Alt+Enter (\\x1b\\r) decodes directly as Enter with MOD_ALT");
    }

    // 4. F6 / Alt+M / clickable [⚡ model] header pill open Model Picker; Tab skips invisible pane 2 & never traps
    TuiApp app;
    app.populate_demo_state();
    app.state().focused_pane = 3;
    app.state().layout.agentcenter_open = false;
    app.state().layout.cockpit_dock = CockpitDock::LeftBottom;

    // Typing '?' in Composer (pane 3) must type '?' instead of hijacking for Help modal
    app.handle_event(InputEvent{Key::Char, "?", 0, 0, 0, 0, 0});
    CHECK(!app.state().help_modal_visible && app.state().input_buffer == "?",
          "Typing '?' in Composer inserts '?' instead of opening Help modal");

    // Ctrl+C clears non-empty draft without exiting app
    bool still_running = app.handle_event(InputEvent{Key::CtrlC, "", 0, 0, 0, 0, 0});
    CHECK(still_running && app.state().input_buffer.empty(),
          "Single Ctrl+C with non-empty draft clears input without quitting");

    // Tab cycles visible panes cleanly: 3 -> 1 -> 0 -> 3 (never traps in 0, never lands on hidden 2)
    app.handle_event(InputEvent{Key::Tab, "", 0, 0, 0, 0, 0});
    CHECK(app.state().focused_pane == 1, "Tab moves 3 -> 1");
    app.handle_event(InputEvent{Key::Tab, "", 0, 0, 0, 0, 0});
    CHECK(app.state().focused_pane == 0, "Tab moves 1 -> 0");
    app.handle_event(InputEvent{Key::Tab, "", 0, 0, 0, 0, 0});
    CHECK(app.state().focused_pane == 3, "Tab escapes sidebar 0 -> 3 (skips closed pane 2)");

    // F6 opens & closes Model Picker; Alt+M opens it; clickable header_model_rect opens it
    app.handle_event(InputEvent{Key::F6, "", 0, 0, 0, 0, 0});
    CHECK(app.state().model_picker_visible, "F6 opens Model Picker");
    app.handle_event(InputEvent{Key::F6, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().model_picker_visible, "F6 closes Model Picker");

    app.handle_event(InputEvent{Key::Char, "m", 0, 0, 0, 0, 0, MOD_ALT});
    CHECK(app.state().model_picker_visible, "Alt+M opens Model Picker");
    app.handle_event(InputEvent{Key::Escape, "", 0, 0, 0, 0, 0, 0});

    (void)app.render_plain_snapshot(140, 36);
    WorkbenchLayout L140 = compute_layout(140, 36, app.state());
    CHECK(!L140.header_model_rect.empty(), "Desktop header exposes clickable header_model_rect");
    app.handle_event(InputEvent{Key::MouseClick, "", L140.header_model_rect.x + 1, L140.header_model_rect.y, 0, 0, 0});
    CHECK(app.state().model_picker_visible, "Clicking header [⚡ model] pill opens Model Picker");
}

void test_chat_scrollbar() {
    using wh::tui::ChatScrollbar;
    auto mouse = [](Key k, int x, int y) { return InputEvent{k, "", x, y, 0, 0, 0}; };
    auto numbered = [](const std::string& tag, int n) {
        Message m;
        m.role = Role::Assistant;
        for (int i = 1; i <= n; ++i) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%s-%04d", tag.c_str(), i);
            m.content += (i > 1 ? "\n" : "") + std::string(buf);
        }
        return m;
    };

    // Geometry: bounds, thumb size and the thumb position <-> chat_scroll round trip
    for (int h : {3, 7, 8, 30}) {
        const Rect track{50, 4, 1, h};
        CHECK(compute_chat_scrollbar(h, 0, track).empty(), "scrollbar: none when the text exactly fits");
        for (int total : {h + 1, h * 2, 1000, 200000}) {
            if (total <= h) continue;
            const ChatScrollbar bot = compute_chat_scrollbar(total, 0, track);
            const ChatScrollbar top = compute_chat_scrollbar(total, total * 2, track); // over-scrolled
            CHECK(!bot.empty() && bot.max_scroll == total - h, "scrollbar: max_scroll == hidden lines");
            CHECK(bot.thumb_h >= 1 && bot.thumb_h < h, "scrollbar: thumb always leaves room to travel");
            CHECK(h < 8 || bot.thumb_h >= 2, "scrollbar: thumb stays at least 2 rows on a normal pane");
            CHECK(bot.thumb_y + bot.thumb_h == track.y + h, "scrollbar: thumb touches the end at the latest line");
            CHECK(top.thumb_y == track.y, "scrollbar: thumb touches the start at the first line");
            CHECK(bot.scroll_for_thumb_y(track.y) == bot.max_scroll, "scrollbar: top row -> first line");
            CHECK(bot.scroll_for_thumb_y(track.y + h - bot.thumb_h) == 0, "scrollbar: bottom row -> latest line");
            CHECK(bot.scroll_for_thumb_y(-999) == bot.max_scroll && bot.scroll_for_thumb_y(999) == 0,
                  "scrollbar: positions outside the track are clamped");
            if (total >= h * 2) {
                bool round_trip = true;
                for (int y = track.y; y <= track.y + h - bot.thumb_h; ++y) {
                    if (compute_chat_scrollbar(total, bot.scroll_for_thumb_y(y), track).thumb_y != y) round_trip = false;
                }
                CHECK(round_trip, "scrollbar: the thumb is drawn on the row it was dragged to");
            }
        }
    }
    CHECK(compute_chat_scrollbar(100, 0, Rect{0, 0, 1, 40}).thumb_h == 16, "scrollbar: thumb is proportional to the visible part");

    TuiApp app;
    std::string clip;
    app.on_copy_to_clipboard = [&](const std::string& s) { clip = s; return true; };
    app.set_agentcenter_open(false);

    // Text that fits: no bar
    app.state().messages = {numbered("CURTO", 3)};
    app.render_single_frame(120, 36);
    CHECK(render_workbench(app.screen(), app.state()).primary_scrollbar.empty(), "scrollbar: hidden when the chat fits");

    app.state().messages = {numbered("LINHA", 400)};
    std::string plain = app.render_plain_snapshot(120, 36);
    ChatScrollbar bar = render_workbench(app.screen(), app.state()).primary_scrollbar;
    WorkbenchLayout L = compute_layout(120, 36, app.state());
    CHECK(!bar.empty(), "scrollbar: shown when the chat overflows");
    CHECK(bar.track.x == L.center_primary.x + L.center_primary.w - 2, "scrollbar: on the right edge, inside the pane");
    CHECK(app.screen().cell_utf8(bar.track.x, bar.thumb_y) == "█" &&
          app.screen().cell_utf8(bar.track.x, bar.track.y) == "░", "scrollbar: thumb and track are drawn");
    CHECK(plain.find("LINHA-0400") != std::string::npos && plain.find("LINHA-0001") == std::string::npos,
          "scrollbar: chat starts at the latest line");

    // Grab the thumb: no jump on click nor on sideways motion, then drag to the top and back
    const int focus_before = app.state().focused_pane;
    const int grab_y = bar.thumb_y + bar.thumb_h - 1;
    app.handle_event(mouse(Key::MouseClick, bar.track.x, grab_y));
    CHECK(app.state().dragging_scrollbar == WorkbenchState::ScrollbarDrag::Primary, "scrollbar: click grabs the thumb");
    CHECK(app.state().chat_scroll == 0, "scrollbar: grabbing the thumb does not scroll");
    CHECK(!app.state().selection.dragging, "scrollbar: grabbing does not start a text selection");
    app.render_single_frame(120, 36);
    CHECK(app.screen().at(bar.track.x, bar.thumb_y).fg_rgb() == app.state().theme.accent, "scrollbar: thumb highlighted while held");
    app.handle_event(mouse(Key::MouseDrag, bar.track.x, 0));
    plain = app.render_plain_snapshot(120, 36);
    CHECK(app.state().chat_scroll == bar.max_scroll && plain.find("LINHA-0001") != std::string::npos,
          "scrollbar: dragging to the top shows the first line");
    app.handle_event(mouse(Key::MouseDrag, bar.track.x - 20, 35)); // pointer may leave the column
    plain = app.render_plain_snapshot(120, 36);
    CHECK(app.state().chat_scroll == 0 && plain.find("LINHA-0400") != std::string::npos,
          "scrollbar: dragging to the bottom shows the latest line");
    app.handle_event(mouse(Key::MouseRelease, bar.track.x, 35));
    CHECK(app.state().dragging_scrollbar == WorkbenchState::ScrollbarDrag::None, "scrollbar: release drops the thumb");
    CHECK(clip.empty() && app.state().toast_text.empty(), "scrollbar: dragging copies nothing");
    CHECK(app.state().focused_pane == focus_before, "scrollbar: does not steal the focus from the composer");
    app.handle_event(mouse(Key::MouseDrag, bar.track.x, bar.track.y));
    CHECK(app.state().chat_scroll == 0, "scrollbar: motion after the release does not scroll");

    // Sideways motion keeps the exact line
    app.state().chat_scroll = 101;
    app.render_single_frame(120, 36);
    bar = render_workbench(app.screen(), app.state()).primary_scrollbar;
    app.handle_event(mouse(Key::MouseClick, bar.track.x, bar.thumb_y));
    app.handle_event(mouse(Key::MouseDrag, bar.track.x - 3, bar.thumb_y));
    CHECK(app.state().chat_scroll == 101, "scrollbar: sideways motion keeps the exact line");
    app.handle_event(mouse(Key::MouseRelease, bar.track.x, bar.thumb_y));

    // Click on the track jumps there; the pane border next to the bar works too
    app.handle_event(mouse(Key::MouseClick, bar.track.x + 1, bar.track.y));
    CHECK(app.state().chat_scroll == bar.max_scroll, "scrollbar: clicking the start of the track jumps to the first line");
    app.render_single_frame(120, 36);
    app.handle_event(mouse(Key::MouseRelease, bar.track.x, bar.track.y));
    app.handle_event(mouse(Key::MouseClick, bar.track.x, bar.track.y + bar.track.h / 2));
    CHECK(std::abs(app.state().chat_scroll - bar.max_scroll / 2) <= bar.max_scroll / 10,
          "scrollbar: clicking the middle of the track jumps to the middle");

    // A modal may swallow the release: the next click must not keep dragging the bar
    app.handle_event(mouse(Key::MouseClick, L.center_primary.x + 5, L.center_primary.y + 5));
    CHECK(app.state().dragging_scrollbar == WorkbenchState::ScrollbarDrag::None, "scrollbar: a new click elsewhere ends a lost drag");
    app.handle_event(mouse(Key::MouseRelease, L.center_primary.x + 5, L.center_primary.y + 5));

    // Wheel still works, and selected text never carries the bar's glyphs
    app.state().chat_scroll = 50;
    app.handle_event(mouse(Key::MouseWheelUp, L.center_primary.x + 5, L.center_primary.y + 5));
    CHECK(app.state().chat_scroll == 53, "scrollbar: mouse wheel still scrolls the chat");
    app.render_single_frame(120, 36);
    app.handle_event(mouse(Key::MouseClick, L.center_primary.x + 1, L.center_primary.y + 3));
    app.handle_event(mouse(Key::MouseDrag, bar.track.x + 1, L.center_primary.y + 20));
    app.handle_event(mouse(Key::MouseRelease, bar.track.x + 1, L.center_primary.y + 20));
    CHECK(clip.find("LINHA-") != std::string::npos && clip.find("░") == std::string::npos &&
          clip.find("█") == std::string::npos, "scrollbar: copied text has no scrollbar glyphs");

    // Live streaming: the bar follows the stream area, above the activity bar
    app.state().chat_scroll = 0;
    app.state().live.active = true;
    app.state().live.streaming_content = "resposta parcial";
    app.render_single_frame(120, 36);
    bar = render_workbench(app.screen(), app.state()).primary_scrollbar;
    CHECK(bar.track.h == L.center_primary.h - 3, "scrollbar: live activity bar is not covered");
    app.handle_event(mouse(Key::MouseClick, bar.track.x, bar.track.y));
    CHECK(app.state().chat_scroll == bar.max_scroll, "scrollbar: works while the answer is streaming");
    app.handle_event(mouse(Key::MouseRelease, bar.track.x, bar.track.y));
    app.state().live.active = false;

    // Split: each pane has its own bar
    app.toggle_split_pane();
    app.state().secondary_messages = {numbered("OUTRA", 300)};
    app.state().chat_scroll = 0;
    app.state().secondary_chat_scroll = 0;
    app.render_single_frame(120, 36);
    const WorkbenchLayout R = render_workbench(app.screen(), app.state());
    CHECK(!R.primary_scrollbar.empty() && !R.secondary_scrollbar.empty(), "scrollbar: one per split pane");
    app.handle_event(mouse(Key::MouseClick, R.secondary_scrollbar.track.x, R.secondary_scrollbar.track.y));
    app.handle_event(mouse(Key::MouseRelease, R.secondary_scrollbar.track.x, R.secondary_scrollbar.track.y));
    CHECK(app.state().secondary_chat_scroll == R.secondary_scrollbar.max_scroll && app.state().chat_scroll == 0,
          "scrollbar: secondary bar scrolls only the secondary pane");
    app.handle_event(mouse(Key::MouseClick, R.primary_scrollbar.track.x, R.primary_scrollbar.track.y));
    app.handle_event(mouse(Key::MouseRelease, R.primary_scrollbar.track.x, R.primary_scrollbar.track.y));
    CHECK(app.state().chat_scroll == R.primary_scrollbar.max_scroll, "scrollbar: primary bar works next to the split divider");
    app.handle_event(mouse(Key::MouseClick, R.split_divider_x, R.center_top.y + 4));
    CHECK(app.state().dragging_split_divider, "scrollbar: split divider can still be dragged");
    app.handle_event(mouse(Key::MouseRelease, R.split_divider_x, R.center_top.y + 4));
}

void test_herdr_selection_autocopy_and_zoom() {
    TuiApp app;
    std::string captured_clip;
    app.on_copy_to_clipboard = [&](const std::string& utf8) {
        captured_clip = utf8;
        return true;
    };
    app.on_ctrl_v = [](const std::string&) {
        ClipboardData cd;
        cd.ok = true;
        cd.text = "pasted-via-rclick";
        return cd;
    };

    Message m1;
    m1.role = Role::Assistant;
    const std::string path = "/workspace/mako";
    m1.content = "Check " + path + " and run:\n```bash\necho hello_herdr\n```";
    app.state().messages.push_back(m1);

    // Render frame so Screen cells contain the chat message
    (void)app.render_single_frame(120, 36);
    WorkbenchLayout L = compute_layout(120, 36, app.state());
    CHECK(!L.center_primary.empty(), "Chat pane exists for selection test");

    // Find the row and exact terminal column where "/workspace/mako" starts
    int found_y = -1;
    int found_x = -1;
    for (int y = L.center_primary.y + 1; y < L.center_primary.y + L.center_primary.h - 1; ++y) {
        std::string row_txt;
        std::vector<int> byte_to_col;
        for (int x = L.center_primary.x + 1; x < L.center_primary.x + L.center_primary.w - 1; ++x) {
            std::string ch = app.screen().cell_utf8(x, y);
            for (size_t bi = 0; bi < ch.size(); ++bi) byte_to_col.push_back(x);
            row_txt += ch;
        }
        size_t pos = row_txt.find(path);
        if (pos != std::string::npos && pos < byte_to_col.size()) {
            found_y = y;
            found_x = byte_to_col[pos];
            break;
        }
    }
    CHECK(found_y >= 0 && found_x >= 0, "Located rendered path text inside chat pane");

    const int path_end = found_x + utf8_display_width(path) - 1;
    // 1. Drag-select across the path and release -> auto-copies (Herdr copy_on_select=true)
    app.handle_event(InputEvent{Key::MouseClick, "", found_x, found_y, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseDrag, "", path_end, found_y, 0, 0, 0});
    CHECK(app.state().selection.active, "Drag activates live selection highlight");
    app.handle_event(InputEvent{Key::MouseRelease, "", path_end, found_y, 0, 0, 0});
    CHECK(!app.state().selection.active, "Auto-copy clears selection after mouse release");
    CHECK(captured_clip == path, "Drag-select auto-copied exact path");
    CHECK(app.state().pending_osc52_payload == path, "OSC 52 payload queued");
    CHECK(!app.state().toast_text.empty(), "Herdr clipboard toast is populated");

    // Render frame with toast visible -> verify toast appears in rendered screen
    std::string with_toast = app.render_plain_snapshot(120, 36);
    CHECK(with_toast.find("Copiado") != std::string::npos, "Floating clipboard toast renders on screen");

    // 2. Double-click on the path -> selects full path and auto-copies
    captured_clip.clear();
    app.state().selection.last_click_ms = 0; // reset streak
    app.handle_event(InputEvent{Key::MouseClick, "", found_x + 4, found_y, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseRelease, "", found_x + 4, found_y, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseClick, "", found_x + 4, found_y, 0, 0, 0});
    CHECK(captured_clip == path, "Double-click auto-copied full path word");

    // 3. Triple-click on the same spot -> selects full trimmed line and auto-copies
    captured_clip.clear();
    app.handle_event(InputEvent{Key::MouseClick, "", found_x + 4, found_y, 0, 0, 0});
    CHECK(captured_clip.find("Check /workspace/mako") != std::string::npos,
          "Triple-click auto-copied full trimmed line");

    // 4. Manual copy_on_select=false retains selection until Ctrl+C copies & clears it
    app.toggle_copy_on_select();
    CHECK(!app.state().copy_on_select, "toggle_copy_on_select switches to manual mode");
    captured_clip.clear();
    app.state().selection.last_click_ms = 0;
    app.handle_event(InputEvent{Key::MouseClick, "", found_x, found_y, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseDrag, "", found_x + 10, found_y, 0, 0, 0});
    app.handle_event(InputEvent{Key::MouseRelease, "", found_x + 10, found_y, 0, 0, 0});
    CHECK(app.state().selection.active && captured_clip.empty(),
          "Manual mode retains selection until Ctrl+C");
    app.handle_event(InputEvent{Key::CtrlC, "", 0, 0, 0, 0, 0});
    CHECK(!app.state().selection.active && captured_clip == "/workspace/",
          "Ctrl+C copies active selection and clears highlight without quitting");

    // 5. Right-click with no selection pastes from clipboard
    app.state().input_buffer.clear();
    app.handle_event(InputEvent{Key::MouseClick, "", found_x, found_y, 2, 0, 0});
    CHECK(app.state().input_buffer.find("pasted-via-rclick") != std::string::npos,
          "Right-click pastes clipboard into composer");

    // 6. copy_last_assistant_reply (code_only=true extracts fenced code block)
    captured_clip.clear();
    app.copy_last_assistant_reply(true);
    CHECK(captured_clip == "echo hello_herdr", "/copy code extracts last fenced code block");

    // 7. Herdr Pane Zoom (Alt+Z hides sidebar and restores cleanly)
    CHECK(app.state().layout.show_left_sidebar, "Sidebar initially visible before zoom");
    app.handle_event(InputEvent{Key::Char, "z", 0, 0, 0, 0, 0, MOD_ALT});
    CHECK(app.state().pane_zoomed && !app.state().layout.show_left_sidebar,
          "Alt+Z zooms center pane and hides sidebar");
    std::string zoomed_snap = app.render_plain_snapshot(120, 36);
    CHECK(zoomed_snap.find("[ZOOM]") != std::string::npos, "Zoomed header displays [ZOOM] pill");
    app.handle_event(InputEvent{Key::Char, "z", 0, 0, 0, 0, 0, MOD_ALT});
    CHECK(!app.state().pane_zoomed && app.state().layout.show_left_sidebar,
          "Second Alt+Z restores previous layout");
}

// Text of one screen row, cut to [x, x + w).
std::string row_text(const Screen& scr, int x, int y, int w) {
    std::string out;
    for (int cx = x; cx < x + w; ++cx) out += scr.cell_utf8(cx, y);
    return out;
}

// First row in [y0, y1) with `name` at column x, or -1.
int find_bar_row(const Screen& scr, int x, int y0, int y1, const std::string& name) {
    for (int y = y0; y < y1; ++y) {
        if (row_text(scr, x, y, static_cast<int>(name.size())) == name) return y;
    }
    return -1;
}

size_t count_occurrences(const std::string& hay, const std::string& needle) {
    size_t n = 0;
    for (size_t pos = hay.find(needle); pos != std::string::npos; pos = hay.find(needle, pos + needle.size())) ++n;
    return n;
}

void test_wave1_inline_labeled_bars() {
    const Rgb fill_bg{10, 200, 10}, fill_fg{1, 1, 1}, track_bg{40, 40, 40}, track_fg{250, 250, 250};
    auto filled_cells = [&](const Screen& scr, int x, int w) {
        int n = 0;
        while (n < w && scr.at(x + n, 1).bg_rgb() == fill_bg) ++n;
        return n;
    };

    // The label sits inside the bar and each half takes the colours of the cell under it.
    {
        Screen scr(40, 3);
        scr.clear(Rgb{0, 0, 0}, Rgb{255, 255, 255});
        wh::tui::draw_labeled_bar(scr, 5, 1, 20, 50.0f, "76K/262K 29%", fill_bg, fill_fg, track_bg, track_fg);
        CHECK(row_text(scr, 5, 1, 20) == "    76K/262K 29%    ", "labeled bar: label centered inside the bar");
        CHECK(filled_cells(scr, 5, 20) == 10, "labeled bar: 50% fills half of the cells");
        CHECK(scr.at(9, 1).bg_rgb() == fill_bg && scr.at(9, 1).fg_rgb() == fill_fg, "labeled bar: text over the fill");
        CHECK(scr.at(18, 1).bg_rgb() == track_bg && scr.at(18, 1).fg_rgb() == track_fg, "labeled bar: text over the track");
        CHECK(scr.at(4, 1).bg_rgb() == (Rgb{0, 0, 0}) && scr.at(25, 1).bg_rgb() == (Rgb{0, 0, 0}),
              "labeled bar: never paints outside its width");
    }
    // Percent edges and narrow widths
    {
        struct Case { float pct; int w; int want; };
        const Case cases[] = {{0.0f, 20, 0}, {0.4f, 20, 1}, {100.0f, 20, 20}, {250.0f, 20, 20},
                              {-5.0f, 20, 0}, {NAN, 20, 0}, {50.0f, 1, 1}};
        for (const auto& c : cases) {
            Screen scr(40, 3);
            scr.clear(Rgb{0, 0, 0}, Rgb{255, 255, 255});
            wh::tui::draw_labeled_bar(scr, 5, 1, c.w, c.pct, "label", fill_bg, fill_fg, track_bg, track_fg);
            CHECK(filled_cells(scr, 5, c.w) == c.want, "labeled bar: fill is clamped to 0..w and >0% shows one cell");
            CHECK(scr.at(5 + c.w, 1).bg_rgb() == (Rgb{0, 0, 0}), "labeled bar: long label is cut at the bar width");
        }
        Screen scr(10, 3);
        scr.clear(Rgb{0, 0, 0}, Rgb{255, 255, 255});
        wh::tui::draw_labeled_bar(scr, 2, 1, 0, 50.0f, "x", fill_bg, fill_fg, track_bg, track_fg);
        CHECK(scr.at(2, 1).bg_rgb() == (Rgb{0, 0, 0}), "labeled bar: zero width draws nothing");
    }
    // TOT label: session tokens, with the compute share when the cache helped
    {
        CockpitSnapshot c;
        c.total_input_tokens  = 12300000;
        c.total_output_tokens = 100000;
        c.total_cached_tokens = 12199000;
        CHECK(wh::tui::format_session_total_label(c, 40) == "12.4M (201K new)", "TOT label: total and uncached share");
        CHECK(wh::tui::format_session_total_label(c, 8) == "12.4M", "TOT label: falls back to the total when narrow");
        c.total_input_tokens  = 36200;
        c.total_output_tokens = 12000;
        c.total_cached_tokens = 0;
        CHECK(wh::tui::format_session_total_label(c, 40) == "48.2K (12K out)", "TOT label: output share without cache");
        CHECK(wh::tui::session_total_fill_pct(0) == 0.0f, "TOT fill: empty session is empty");
        CHECK(wh::tui::session_total_fill_pct(1000) < wh::tui::session_total_fill_pct(50000) &&
                  wh::tui::session_total_fill_pct(50000) < wh::tui::session_total_fill_pct(5000000) &&
                  wh::tui::session_total_fill_pct(5000000) < 100.0f && wh::tui::session_total_fill_pct(50000000) == 100.0f,
              "TOT fill: grows with the session and saturates at 100%");
    }
}

void test_wave1_cockpit_token_bars() {
    for (const CockpitDock dock : {CockpitDock::LeftBottom, CockpitDock::Right}) {
        TuiApp app;
        app.populate_demo_state();
        app.set_cockpit_dock(dock);
        auto& c = app.state().cockpit;
        c.ctx_used_tokens     = 76000;
        c.ctx_hard_limit      = 262000;
        c.ctx_effective_limit = 131000;
        c.ctx_pct             = 29.0f;
        c.effective_ctx_pct   = 58.0f;
        c.payback_turns       = 4.2f; // used to push the session totals out of the docked view
        c.total_input_tokens  = 12300000;
        c.total_output_tokens = 100000;
        c.total_cached_tokens = 12199000;

        app.render_single_frame(120, 36);
        const WorkbenchLayout L = compute_layout(120, 36, app.state());
        const Rect r = (dock == CockpitDock::Right) ? L.right : L.left_cockpit;
        const int border = (dock == CockpitDock::Right) ? 1 : 0; // the docked panel has no side border
        const int ix     = r.x + border;
        const int ctx_y  = find_bar_row(app.screen(), ix, r.y, r.y + r.h, "CTX ");
        const int eff_y  = find_bar_row(app.screen(), ix, r.y, r.y + r.h, "EFF ");
        const int tot_y  = find_bar_row(app.screen(), ix, r.y, r.y + r.h, "TOT ");
        CHECK(ctx_y >= 0 && eff_y == ctx_y + 1 && tot_y == eff_y + 1, "cockpit: CTX, EFF and TOT are consecutive rows");
        if (ctx_y < 0 || tot_y < 0) continue;
        const int bx = ix + 4;
        const int bw = r.w - 2 * border - 4;
        CHECK(row_text(app.screen(), bx, ctx_y, bw).find("76K/262K 29%") != std::string::npos, "cockpit: CTX label inline");
        CHECK(row_text(app.screen(), bx, eff_y, bw).find("76K/131K 58%") != std::string::npos, "cockpit: EFF label inline");
        CHECK(row_text(app.screen(), bx, tot_y, bw).find("12.4M (201K new)") != std::string::npos,
              "cockpit: TOT label inline even with a payback estimate");
        for (const int y : {ctx_y, eff_y, tot_y}) {
            CHECK(app.screen().at(bx, y).bg_rgb() != app.state().theme.bg_sidebar &&
                      app.screen().at(bx + bw - 1, y).bg_rgb() != app.state().theme.bg_sidebar,
                  "cockpit: the bar spans the whole row, label included");
        }

        // CTX is authoritative: it goes down as well as up
        c.ctx_used_tokens = 12000;
        c.ctx_pct         = 5.0f;
        app.render_single_frame(120, 36);
        CHECK(row_text(app.screen(), bx, ctx_y, bw).find("12K/262K 5%") != std::string::npos, "cockpit: CTX bar shrinks");
    }

    // Default height keeps Verdict + cache hit; growing it reveals WarpGrid + HiCache without clipping.
    TuiApp app;
    app.populate_demo_state();
    std::string plain = app.render_plain_snapshot(120, 36);
    CHECK(plain.find("TOT ") != std::string::npos && plain.find("Verdict:") != std::string::npos &&
              plain.find("Hit 96%") != std::string::npos,
          "cockpit: default docked height shows TOT, Verdict and cache hit");
    app.state().layout.cockpit_height = 13;
    plain = app.render_plain_snapshot(120, 36);
    CHECK(plain.find("WG ") != std::string::npos && plain.find("HiC") != std::string::npos,
          "cockpit: expanded docked height shows WarpGrid and HiCache rows");
}

void test_wave1_chat_tool_header_and_empty_assistant() {
    TuiApp app;
    app.populate_demo_state();
    app.state().pending_diffs.clear();
    app.state().messages.clear();

    Message u;
    u.role    = Role::User;
    u.content = "conte as ocorrencias";
    Message silent; // tool-call-only round
    silent.role    = Role::Assistant;
    silent.content = " \n";
    silent.tool_calls.push_back(ToolCall{"c1", "run_command", R"({"cmd":"cd games/folclore-quest && grep -c x a.js"})"});
    Message tool;
    tool.role         = Role::Tool;
    tool.tool_name    = "run_command";
    tool.tool_summary = "cd games/folclore-quest && grep -c x a.js";
    tool.content      = "SAIDA_DO_GREP=7";
    Message pruned    = tool;
    pruned.tool_name    = "read_file";
    pruned.tool_summary = "src/grande.cpp";
    pruned.content      = "artifact abc123";
    pruned.pruned       = true;
    app.state().messages = {u, silent, tool, pruned};

    std::string plain = app.render_plain_snapshot(140, 36);
    CHECK(plain.find("⚙ run_command · cd games/folclore-quest && grep -c x a.js") != std::string::npos,
          "chat: tool block header shows the tool and its command");
    CHECK(plain.find("SAIDA_DO_GREP=7") != std::string::npos, "chat: tool output stays below the header");
    CHECK(plain.find("[artifact] read_file · src/grande.cpp") != std::string::npos, "chat: pruned tool keeps its marker");
    CHECK(plain.find("◆") == std::string::npos, "chat: tool-call-only assistant round draws no empty ◆");

    Message answer;
    answer.role    = Role::Assistant;
    answer.content = "Sao 7.";
    app.state().messages.push_back(answer);
    plain = app.render_plain_snapshot(140, 36);
    CHECK(count_occurrences(plain, "◆") == 1 && plain.find("◆ Sao 7.") != std::string::npos,
          "chat: a real answer still gets its ◆");

    // A command longer than the pane is cut on one line
    app.state().messages = {tool};
    app.state().messages[0].tool_summary = std::string(400, 'x') + "FIM_DO_COMANDO";
    plain = app.render_plain_snapshot(120, 36);
    CHECK(plain.find("⚙ run_command · xxx") != std::string::npos && plain.find("…") != std::string::npos &&
              plain.find("FIM_DO_COMANDO") == std::string::npos,
          "chat: long command is truncated on the header line");
}

void test_wave1_footer_badge_once() {
    TuiApp app;
    app.populate_demo_state();
    const std::string badge = "Nv7 · 420 XP";
    auto footer = [&]() {
        const std::string plain = app.render_plain_snapshot(200, 36);
        return plain.substr(plain.rfind('\n', plain.size() - 2) + 1);
    };
    app.state().gamification_badge = badge;
    app.state().status_flash       = "pronto";
    CHECK(count_occurrences(footer(), badge) == 1, "footer: badge shown once");
    app.state().status_flash = "Turno ok | " + badge;
    CHECK(count_occurrences(footer(), badge) == 1, "footer: badge not repeated when the flash already has it");
}

void test_wave1_live_slot_spinner() {
    TuiApp app;
    app.populate_demo_state();
    app.state().messages.clear();
    app.state().pending_diffs.clear();
    auto& live = app.state().live;
    auto reset = [&]() {
        live             = LiveActivityState{};
        live.active      = true;
        live.phase       = "pensando";
        live.elapsed_sec = 63.0;
        live.round_sec   = 4.2;
    };

    wh::tui::LiveSlotStats slot;
    slot.active         = true;
    slot.parse_mode     = "tool_json";
    slot.pos            = 76000;
    slot.generated      = 812;
    slot.tool_buf_bytes = 3174;
    slot.decode_tok_s   = 41.3f;

    reset();
    wh::tui::apply_live_slot_stats(live, slot);
    std::string plain = app.render_plain_snapshot(140, 36);
    CHECK(plain.find("ESCREVENDO TOOL (812 tok · 3.1 KB) · 41.3 tok/s · 4.2s") != std::string::npos,
          "spinner: tool_json shows tokens, buffer size, tok/s and the round timer");
    CHECK(plain.find("(turno 63s)") != std::string::npos, "spinner: whole-turn time stays separate from the round");

    slot.parse_mode    = "content";
    slot.generated     = 0;
    slot.cached_tokens = 74000;
    reset();
    wh::tui::apply_live_slot_stats(live, slot);
    plain = app.render_plain_snapshot(140, 36);
    CHECK(plain.find("PREFILL (74.0K/76.0K cache) · 4.2s") != std::string::npos, "spinner: prefill shows cached/total");

    // Back to a normal phase: the server detail must not stick, and an idle slot never overrides the phase
    slot.generated = 20;
    live.phase     = "gerando";
    wh::tui::apply_live_slot_stats(live, slot);
    CHECK(live.phase == "gerando" && live.phase_detail.empty(), "spinner: stale slot detail is cleared");
    reset();
    slot.active     = false;
    slot.parse_mode = "tool_json";
    wh::tui::apply_live_slot_stats(live, slot);
    CHECK(live.phase == "pensando" && live.phase_detail.empty(), "spinner: idle slot is ignored");

    // First round: round == turn, so only one timer is shown
    reset();
    live.elapsed_sec = live.round_sec = 4.2;
    plain = app.render_plain_snapshot(140, 36);
    CHECK(plain.find("4.2s") != std::string::npos && plain.find("(turno") == std::string::npos,
          "spinner: single timer on the first round");
}

} // namespace

int main() {
    test_themes();
    test_screen_double_buffer_and_utf8();
    test_terminal_input_decoder();
    test_demo_composer_header();
    test_full_workbench_render_120x36();
    test_cockpit_zones_and_cache_break_alert();
    test_spaces_drilldown_and_pane_selection();
    test_all_cockpit_dock_modes_and_no_overlap();
    test_split_vertical_panes();
    test_cockpit_loop_verdict_alert();
    test_fuzzy_quick_open_palette_and_hunks();
    test_collapsible_directory_tree();
    test_collapsible_left_sidebar_rail();
    test_drag_all_dividers();
    test_agentcenter_mini_ondemand_drawer();
    test_setup_modal_help_modal_and_mcp_tab();
    test_resize_stress_and_latency();
    test_mobile_termux_responsive_layout_and_overlays();
    test_projetos_quick_panes_and_pane_icons();
    test_welcome_quickstart_card();
    test_open_project_modal();
    test_agenfk_board_modal_and_palette();
    test_novo_terminal_modal_option();
    test_model_picker_modal();
    test_setup_modal_inline_api_key_and_dgx_spark_url();
    test_sovereign_memory_modal();
    test_f1b_cell24_grapheme_osc8_and_protocols();
    test_w6_tui_interactive_ux();
    test_ux_keyboard_and_model_fixes();
    test_herdr_selection_autocopy_and_zoom();
    test_chat_scrollbar();
    test_wave1_inline_labeled_bars();
    test_wave1_cockpit_token_bars();
    test_wave1_chat_tool_header_and_empty_assistant();
    test_wave1_footer_badge_once();
    test_wave1_live_slot_spinner();

    std::printf("test_b4_tui: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
