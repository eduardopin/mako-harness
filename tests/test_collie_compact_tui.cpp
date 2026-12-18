// MAKO Harness v4 — Pilar 3: Compact Narrow-Terminal / Herdr Mode Regression Test Suite
// Verifies:
//  1. Auto-compact activation at width < 80 (40x16, 40x24, 48x24, 60x24, 79x24):
//     - Zero crashes / zero OOB writes even at tiny dimensions (including 20x8, 12x4, 1x1).
//     - Left sidebar (spaces panel), right cockpit, and bottom cockpit collapsed.
//     - 1-line header fits strictly within `width` columns without overflow/wrapping.
//     - Chat messages remain visible & readable, and composer + statusbar never overlap chat.
//  2. Desktop layout at >= 80 cols (80x24, 120x36) with --compact off is 100% unchanged.
//  3. Forced compact mode (--compact / layout.compact_mode = true) at 120x36 and narrow widths:
//     - Chat pane gets 100% of terminal width (x == 0, w == width, zero side rails).
//     - Crisp 1-line header: MAKO · <model> · CTX <N>% · <mode> strictly within width.
//     - Compact borderless composer + 1-line statusbar with zero overlap.
//  4. Dynamic resize 120x36 -> 79x24 -> 48x24 -> 120x36 automatically toggles compact/desktop,
//     and stays compact at 120x36 when --compact forced it.
//  5. Real CLI binary `--snapshot --plain --width 48 --height 24` and `--compact` E2E checks.

#include "tui/app.hpp"

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <vector>

using namespace wh::tui;

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond, msg)                                                                        \
    do {                                                                                        \
        if (cond) {                                                                             \
            ++g_passed;                                                                         \
        } else {                                                                                \
            ++g_failed;                                                                         \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));              \
        }                                                                                       \
    } while (0)

std::vector<std::string> split_lines(const std::string& s) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t nl = s.find('\n', pos);
        if (nl == std::string::npos) {
            out.push_back(s.substr(pos));
            break;
        }
        out.push_back(s.substr(pos, nl - pos));
        pos = nl + 1;
    }
    return out;
}

bool rects_overlap(const Rect& a, const Rect& b) {
    if (a.empty() || b.empty()) return false;
    return a.x < b.x + b.w && a.x + a.w > b.x && a.y < b.y + b.h && a.y + a.h > b.y;
}

bool rect_inside(const Rect& r, int W, int H) {
    if (r.empty()) return true;
    return r.x >= 0 && r.y >= 0 && r.x + r.w <= W && r.y + r.h <= H;
}

void populate_chat_state(TuiApp& app) {
    app.populate_demo_state();
    // Clear pending diff so chat messages are clearly visible in the chat stream
    app.state().pending_diffs.clear();
    app.state().messages.clear();
    wh::Message u1;
    u1.role = wh::Role::User;
    u1.content = "Check narrow layout readability";
    app.state().messages.push_back(u1);

    wh::Message a1;
    a1.role = wh::Role::Assistant;
    a1.content = "COLLIE_CHAT_VISIBLE_OK: Compact mode renders cleanly without garbled boxes.";
    app.state().messages.push_back(a1);

    app.state().model_label     = "Qwen3-8B-Q4_K_M";
    app.state().cockpit.ctx_pct = 62.0f;
    app.state().execution_mode  = 1; // MANUAL
    app.state().chat_scroll     = 0;
}

void verify_frame_bounds(const std::string& snap, int W, int H, const char* label) {
    auto lines = split_lines(snap);
    CHECK(static_cast<int>(lines.size()) == H,
          (std::string(label) + ": exact row count == H").c_str());
    bool all_fit = true;
    for (int row = 0; row < static_cast<int>(lines.size()); ++row) {
        int dw = utf8_display_width(lines[static_cast<size_t>(row)]);
        if (dw > W) {
            all_fit = false;
            std::fprintf(stderr, "  [%s] row %d display width %d > %d: '%s'\n",
                         label, row, dw, W, lines[static_cast<size_t>(row)].c_str());
        }
    }
    CHECK(all_fit, (std::string(label) + ": every rendered row display width <= W (zero wrap/overflow)").c_str());
}

// ============================================================================
// 1. Auto-compact rendering at 40x16, 40x24, 48x24, 60x24, 79x24 + extreme sizes
// ============================================================================
void test_auto_compact_narrow_viewports() {
    std::cout << "[TEST 1] Auto-compact rendering at 40x16, 40x24, 48x24, 60x24, 79x24 + tiny stress...\n";
    TuiApp app;
    populate_chat_state(app);

    struct Case { int w; int h; const char* tag; bool expect_linear; };
    const Case cases[] = {
        {40, 16, "auto 40x16", false},
        {40, 24, "auto 40x24", false},
        {48, 24, "auto 48x24", false},
        {60, 24, "auto 60x24", false},
        {79, 24, "auto 79x24", true},
    };

    for (const auto& tc : cases) {
        std::string snap = app.render_plain_snapshot(tc.w, tc.h);
        verify_frame_bounds(snap, tc.w, tc.h, tc.tag);

        WorkbenchLayout L = compute_layout(tc.w, tc.h, app.state());
        CHECK(L.effective_compact, (std::string(tc.tag) + ": effective_compact == true").c_str());
        CHECK(L.left.empty(), (std::string(tc.tag) + ": left sidebar collapsed").c_str());
        CHECK(L.right.empty(), (std::string(tc.tag) + ": right cockpit collapsed").c_str());
        CHECK(L.bottom_cockpit.empty(), (std::string(tc.tag) + ": bottom cockpit collapsed").c_str());
        CHECK(L.center_secondary.empty(), (std::string(tc.tag) + ": split pane disabled").c_str());
        CHECK(L.header.h == 1 && L.header.w == tc.w, (std::string(tc.tag) + ": 1-line header spans W").c_str());
        CHECK(L.statusbar.h == 1 && L.statusbar.w == tc.w, (std::string(tc.tag) + ": 1-line statusbar spans W").c_str());
        CHECK(!rects_overlap(L.header, L.center_top), (std::string(tc.tag) + ": header & chat do not overlap").c_str());
        CHECK(!rects_overlap(L.center_top, L.center_bottom), (std::string(tc.tag) + ": chat & composer do not overlap").c_str());
        CHECK(!rects_overlap(L.center_bottom, L.statusbar), (std::string(tc.tag) + ": composer & statusbar do not overlap").c_str());
        CHECK(rect_inside(L.center_top, tc.w, tc.h) && rect_inside(L.center_bottom, tc.w, tc.h),
              (std::string(tc.tag) + ": chat & composer rects stay inside viewport").c_str());

        if (tc.expect_linear) {
            CHECK(L.linear_compact, (std::string(tc.tag) + ": linear_compact == true at 79x24").c_str());
            CHECK(L.center_top.x == 0 && L.center_top.w == tc.w,
                  (std::string(tc.tag) + ": chat gets 100% of terminal width").c_str());
            CHECK(L.left_toggle_rect.empty() && L.right_toggle_rect.empty(),
                  (std::string(tc.tag) + ": zero side rails in linear compact").c_str());
            auto lines = split_lines(snap);
            CHECK(lines[0].find("MAKO") != std::string::npos &&
                  lines[0].find("CTX 62%") != std::string::npos &&
                  lines[0].find("MANUAL") != std::string::npos,
                  (std::string(tc.tag) + ": 1-line compact header contains MAKO, CTX 62%, MANUAL").c_str());
        }

        CHECK(snap.find("PROJETOS") == std::string::npos,
              (std::string(tc.tag) + ": left sidebar PROJETOS absent").c_str());
        CHECK(snap.find("COLLIE_CHAT_VISIBLE_OK") != std::string::npos,
              (std::string(tc.tag) + ": chat message visible & readable").c_str());
    }

    // Extreme tiny dimensions: must never crash or write OOB
    const std::pair<int, int> tiny[] = {{20, 8}, {12, 4}, {6, 3}, {1, 1}};
    for (auto [w, h] : tiny) {
        app.set_compact_mode(false);
        std::string s1 = app.render_plain_snapshot(w, h);
        verify_frame_bounds(s1, w, h, "tiny auto");
        app.set_compact_mode(true);
        std::string s2 = app.render_plain_snapshot(w, h);
        verify_frame_bounds(s2, w, h, "tiny --compact");
    }
    app.set_compact_mode(false);
}

// ============================================================================
// 2. Desktop rendering at 120x36 & 80x24 (100% unchanged)
// ============================================================================
void test_desktop_rendering_unchanged() {
    std::cout << "[TEST 2] Desktop rendering at 120x36 & 80x24 remains 100% unchanged...\n";
    TuiApp app;
    populate_chat_state(app);

    WorkbenchLayout L120 = compute_layout(120, 36, app.state());
    CHECK(!L120.effective_compact, "120x36: effective_compact == false");
    CHECK(!L120.linear_compact, "120x36: linear_compact == false");
    CHECK(!L120.mobile_mode, "120x36: mobile_mode == false");
    CHECK(!L120.left.empty() && L120.left.w >= 18, "120x36: desktop left sidebar visible");
    CHECK(!L120.left_cockpit.empty(), "120x36: desktop left-bottom cockpit visible");
    CHECK(!L120.right_toggle_rect.empty(), "120x36: desktop right rail visible");

    std::string d120 = app.render_plain_snapshot(120, 36);
    verify_frame_bounds(d120, 120, 36, "desktop 120x36");
    CHECK(d120.find("PROJETOS") != std::string::npos, "120x36: PROJETOS sidebar rendered");
    CHECK(d120.find("COCKPIT") != std::string::npos, "120x36: COCKPIT rendered");
    CHECK(d120.find("COLLIE_CHAT_VISIBLE_OK") != std::string::npos, "120x36: chat message visible");

    WorkbenchLayout L80 = compute_layout(80, 24, app.state());
    CHECK(!L80.effective_compact, "80x24: effective_compact == false (desktop threshold is >= 80)");
    CHECK(!L80.left.empty(), "80x24: desktop left sidebar visible at exactly 80 cols");
}

// ============================================================================
// 3. Forced --compact at 120x36 AND narrow widths (100% width linear layout)
// ============================================================================
void test_forced_compact_at_desktop_and_narrow() {
    std::cout << "[TEST 3] Forced --compact at 120x36, 79x24, 60x24, 48x24, 40x24, 40x16...\n";
    TuiApp app;
    populate_chat_state(app);
    app.set_compact_mode(true);
    CHECK(app.state().layout.compact_mode, "set_compact_mode(true) sets layout.compact_mode");

    const std::pair<int, int> dims[] = {
        {120, 36}, {80, 24}, {79, 24}, {60, 24}, {48, 24}, {40, 24}, {40, 16}
    };
    for (auto [w, h] : dims) {
        std::string label = "forced --compact " + std::to_string(w) + "x" + std::to_string(h);
        std::string snap = app.render_plain_snapshot(w, h);
        verify_frame_bounds(snap, w, h, label.c_str());

        WorkbenchLayout L = compute_layout(w, h, app.state());
        CHECK(L.effective_compact && L.linear_compact, (label + ": effective_compact & linear_compact active").c_str());
        CHECK(L.left.empty() && L.right.empty() && L.bottom_cockpit.empty() && L.right_agentcenter.empty(),
              (label + ": sidebar and all cockpit panels hidden").c_str());
        CHECK(L.left_toggle_rect.empty() && L.right_toggle_rect.empty(),
              (label + ": zero edge rails so chat gets full width").c_str());
        CHECK(L.center_top.x == 0 && L.center_top.w == w,
              (label + ": chat pane gets 100% of terminal width").c_str());
        CHECK(L.center_primary.x == 0 && L.center_primary.w == w,
              (label + ": center_primary spans 100% width").c_str());
        CHECK(!L.center_bottom.empty() && L.center_bottom.x == 0 && L.center_bottom.w == w,
              (label + ": compact composer spans 100% width").c_str());
        CHECK(!L.bottom_is_full_drawer,
              (label + ": compact composer avoids bulky drawer box").c_str());
        CHECK(!rects_overlap(L.center_top, L.center_bottom) && !rects_overlap(L.center_bottom, L.statusbar),
              (label + ": chat, composer, statusbar never overlap").c_str());

        auto lines = split_lines(snap);
        CHECK(lines[0].find("MAKO") != std::string::npos, (label + ": header shows MAKO").c_str());
        CHECK(lines[0].find("CTX 62%") != std::string::npos, (label + ": header shows CTX 62%").c_str());
        CHECK(lines[0].find("MANUAL") != std::string::npos, (label + ": header shows MANUAL mode").c_str());
        CHECK(snap.find("PROJETOS") == std::string::npos, (label + ": PROJETOS hidden").c_str());
        CHECK(snap.find("COLLIE_CHAT_VISIBLE_OK") != std::string::npos, (label + ": chat readable").c_str());
    }

    // Verify model name appears in header at 48+ cols and truncates cleanly at 40 cols
    std::string s48 = app.render_plain_snapshot(48, 24);
    CHECK(split_lines(s48)[0].find("Qwen3-8B-Q4_K_M") != std::string::npos,
          "forced --compact 48x24 header displays full model name");

    std::string s40 = app.render_plain_snapshot(40, 24);
    CHECK(split_lines(s40)[0].find("Qwen3-8B") != std::string::npos,
          "forced --compact 40x24 header displays cleanly truncated model name");
    CHECK(utf8_display_width(split_lines(s40)[0]) <= 40,
          "forced --compact 40x24 header display width <= 40");

    // Verify multiline draft in compact mode grows cleanly without overlapping chat or statusbar
    app.state().input_buffer = "line one\nline two\nline three";
    app.state().input_cursor = app.state().input_buffer.size();
    WorkbenchLayout Lml = compute_layout(40, 24, app.state());
    CHECK(Lml.center_bottom.h == 3 && Lml.center_top.h == 24 - 2 - 3,
          "forced --compact 40x24 multiline composer grows to 3 lines cleanly");
    CHECK(!rects_overlap(Lml.center_top, Lml.center_bottom),
          "forced --compact 40x24 multiline composer does not overlap chat");
    verify_frame_bounds(app.render_plain_snapshot(40, 24), 40, 24, "forced --compact 40x24 multiline");
}

// ============================================================================
// 4. Dynamic resize 120x36 -> 48x24 -> 120x36 (auto & forced --compact)
// ============================================================================
void test_dynamic_resize_transitions() {
    std::cout << "[TEST 4] Dynamic resize 120x36 -> 79x24 -> 48x24 -> 120x36 (auto & forced)...\n";
    TuiApp app;
    populate_chat_state(app);

    // Start at desktop 120x36
    app.handle_event(InputEvent{Key::Resize, "", 0, 0, 0, 120, 36});
    std::string f1 = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L1 = compute_layout(120, 36, app.state());
    CHECK(!L1.effective_compact && !L1.left.empty() && !app.is_compact_active(),
          "resize step 1 (120x36): desktop active with sidebar");
    CHECK(f1.find("PROJETOS") != std::string::npos, "resize step 1: PROJETOS visible");

    // Shrink to 79x24 -> auto-compact linear!
    app.handle_event(InputEvent{Key::Resize, "", 0, 0, 0, 79, 24});
    std::string f_mid = app.render_plain_snapshot(79, 24);
    WorkbenchLayout L_mid = compute_layout(79, 24, app.state());
    CHECK(L_mid.effective_compact && L_mid.linear_compact && L_mid.left.empty() && app.is_compact_active(),
          "resize step 2 (79x24): auto-compact linear activated");
    CHECK(L_mid.center_top.w == 79, "resize step 2 (79x24): chat gets 79/79 cols");
    CHECK(f_mid.find("PROJETOS") == std::string::npos, "resize step 2 (79x24): sidebar hidden");

    // Shrink to 48x24 -> auto-compact active!
    app.handle_event(InputEvent{Key::Resize, "", 0, 0, 0, 48, 24});
    std::string f2 = app.render_plain_snapshot(48, 24);
    WorkbenchLayout L2 = compute_layout(48, 24, app.state());
    CHECK(L2.effective_compact && L2.left.empty() && app.is_compact_active(),
          "resize step 3 (48x24): auto-compact active, sidebar collapsed");
    CHECK(f2.find("PROJETOS") == std::string::npos, "resize step 3 (48x24): PROJETOS hidden");
    CHECK(f2.find("COLLIE_CHAT_VISIBLE_OK") != std::string::npos, "resize step 3 (48x24): chat readable");

    // Resize back to 120x36 -> automatically restores desktop layout!
    app.handle_event(InputEvent{Key::Resize, "", 0, 0, 0, 120, 36});
    std::string f3 = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L3 = compute_layout(120, 36, app.state());
    CHECK(!L3.effective_compact && !L3.left.empty() && !L3.left_cockpit.empty() && !app.is_compact_active(),
          "resize step 4 (120x36): desktop sidebar & cockpit automatically restored");
    CHECK(f3.find("PROJETOS") != std::string::npos, "resize step 4 (120x36): PROJETOS restored");

    // Now force --compact: resizing 120x36 -> 48x24 -> 120x36 MUST keep compact layout!
    app.set_compact_mode(true);
    app.handle_event(InputEvent{Key::Resize, "", 0, 0, 0, 48, 24});
    (void)app.render_plain_snapshot(48, 24);
    app.handle_event(InputEvent{Key::Resize, "", 0, 0, 0, 120, 36});
    std::string f4 = app.render_plain_snapshot(120, 36);
    WorkbenchLayout L4 = compute_layout(120, 36, app.state());
    CHECK(L4.effective_compact && L4.linear_compact && L4.left.empty() && L4.center_top.w == 120,
          "forced --compact stays compact (120/120 cols) after resize 48x24 -> 120x36");
    CHECK(f4.find("PROJETOS") == std::string::npos, "forced --compact keeps PROJETOS hidden at 120x36");

    // Turning off compact_mode restores desktop cleanly
    app.toggle_compact_mode();
    WorkbenchLayout L5 = compute_layout(120, 36, app.state());
    CHECK(!L5.effective_compact && !L5.left.empty(),
          "toggle_compact_mode() off restores desktop at 120x36");
}

// ============================================================================
// 5. Real CLI binary --snapshot --plain E2E (--width 48 --height 24 & --compact)
// ============================================================================
bool run_cmd_capture(const std::string& cmd, std::string& out, int& exit_code) {
    out.clear();
    FILE* fp = ::popen(cmd.c_str(), "r");
    if (!fp) return false;
    char buf[4096];
    while (size_t n = std::fread(buf, 1, sizeof(buf), fp)) {
        out.append(buf, n);
    }
    int status = ::pclose(fp);
    exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return true;
}

void test_cli_snapshot_and_compact_flag() {
    std::cout << "[TEST 5] CLI binary ./mako --demo --snapshot --plain (48x24, 79x24, --compact 120x36)...\n";
    std::string out;
    int rc = -1;

    // 5a. --demo --snapshot --plain --width 48 --height 24
    CHECK(run_cmd_capture("./mako --demo --snapshot --plain --width 48 --height 24", out, rc) && rc == 0,
          "CLI ./mako --demo --snapshot --plain --width 48 --height 24 exits 0");
    if (!out.empty() && out.back() == '\n') out.pop_back();
    verify_frame_bounds(out, 48, 24, "CLI 48x24");
    CHECK(out.find("PROJETOS") == std::string::npos, "CLI 48x24 collapses PROJETOS sidebar");

    // 5b. --demo --snapshot --plain --compact --width 48 --height 24
    CHECK(run_cmd_capture("./mako --demo --snapshot --plain --compact --width 48 --height 24", out, rc) && rc == 0,
          "CLI ./mako --demo --snapshot --plain --compact --width 48 --height 24 exits 0");
    if (!out.empty() && out.back() == '\n') out.pop_back();
    verify_frame_bounds(out, 48, 24, "CLI --compact 48x24");
    {
        auto lines = split_lines(out);
        CHECK(!lines.empty() && lines[0].find("MAKO") != std::string::npos &&
              lines[0].find("CTX 62%") != std::string::npos,
              "CLI --compact 48x24 renders crisp 1-line MAKO compact header");
    }

    // 5c. --demo --snapshot --plain --width 79 --height 24 (auto-compact linear!)
    CHECK(run_cmd_capture("./mako --demo --snapshot --plain --width 79 --height 24", out, rc) && rc == 0,
          "CLI ./mako --demo --snapshot --plain --width 79 --height 24 exits 0");
    if (!out.empty() && out.back() == '\n') out.pop_back();
    verify_frame_bounds(out, 79, 24, "CLI auto 79x24");
    CHECK(out.find("PROJETOS") == std::string::npos, "CLI auto 79x24 hides PROJETOS sidebar");
    CHECK(split_lines(out)[0].find("MAKO") != std::string::npos, "CLI auto 79x24 uses 1-line MAKO header");

    // 5d. --demo --snapshot --plain --compact --width 120 --height 36 (forced compact on desktop!)
    CHECK(run_cmd_capture("./mako --demo --snapshot --plain --compact --width 120 --height 36", out, rc) && rc == 0,
          "CLI ./mako --demo --snapshot --plain --compact --width 120 --height 36 exits 0");
    if (!out.empty() && out.back() == '\n') out.pop_back();
    verify_frame_bounds(out, 120, 36, "CLI --compact 120x36");
    CHECK(out.find("PROJETOS") == std::string::npos, "CLI --compact 120x36 hides PROJETOS sidebar");
    CHECK(split_lines(out)[0].find("MAKO") != std::string::npos &&
          split_lines(out)[0].find("CTX 62%") != std::string::npos,
          "CLI --compact 120x36 renders 1-line compact header");

    // 5e. --demo --snapshot --plain --width 120 --height 36 (desktop unchanged!)
    CHECK(run_cmd_capture("./mako --demo --snapshot --plain --width 120 --height 36", out, rc) && rc == 0,
          "CLI ./mako --demo --snapshot --plain --width 120 --height 36 exits 0");
    if (!out.empty() && out.back() == '\n') out.pop_back();
    verify_frame_bounds(out, 120, 36, "CLI desktop 120x36");
    CHECK(out.find("PROJETOS") != std::string::npos, "CLI desktop 120x36 keeps PROJETOS sidebar");
}

} // namespace

int main() {
    test_auto_compact_narrow_viewports();
    test_desktop_rendering_unchanged();
    test_forced_compact_at_desktop_and_narrow();
    test_dynamic_resize_transitions();
    test_cli_snapshot_and_compact_flag();

    std::printf("\n[Collie-Compact-TUI] %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
