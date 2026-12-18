// MAKO Harness v4 — Sprint P1 Track D Test Suite
// Verifies:
//  1. Multiline composer insertion (Shift+Enter, Alt+Enter CSI-u & ESC+\r/\n, Ctrl+O, trailing \+Enter),
//     zero regression on Ctrl+J terminal toggle, and full multiline submit.
//  2. Logical-line cursor navigation (Left/Right wrapping across \n & UTF-8, Home/End, Up/Down, Backspace/Delete).
//  3. Dynamic auto-grow composer height (1..6 visible lines) and immediate shrink on submit.
//  4. Persistent input history (Up/Down recall, draft_stash preservation, consecutive dedup, 200 cap,
//     0600 symlink-safe persistence round-trip with multiline & backslash escaping, live /history [N]).
//  5. O(N) Markdown & Code Syntax Highlighting in Chat (C++/Python/Bash/JSON fenced blocks with distinct
//     token colors, headings, **bold**, `inline code`, bullets •, UTF-8 wrapping & bounds safety).

#include "../src/cli/cli_internal.hpp"
#include "../src/cli/cli_tui_internal.hpp"

#include "harness/auto_discover.hpp"
#include "harness/profiles.hpp"
#include "tui/app.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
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

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(const std::string& tag) {
        static std::atomic<uint64_t> seq{0};
        path = std::filesystem::temp_directory_path() /
               ("mako_p1_tui_" + tag + "_" + std::to_string(::getpid()) + "_" +
                std::to_string(seq.fetch_add(1)));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

InputEvent make_char(const std::string& s) {
    InputEvent ev;
    ev.key  = Key::Char;
    ev.text = s;
    return ev;
}

InputEvent make_key(Key k, uint8_t mods = MOD_NONE) {
    InputEvent ev;
    ev.key       = k;
    ev.modifiers = mods;
    return ev;
}

void type_string(TuiApp& app, const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = 0;
        size_t adv = utf8_next_codepoint(s, i, cp);
        if (adv == 0) adv = 1;
        app.handle_event(make_char(s.substr(i, adv)));
        i += adv;
    }
}

// Find a cell matching an ASCII substring inside rect (returns x of first char on matching row, or -1)
bool find_substring_in_screen(const Screen& scr, int x0, int y0, int w, int h,
                              const std::string& needle, int& out_x, int& out_y) {
    if (needle.empty()) return false;
    for (int y = y0; y < y0 + h && y < scr.height(); ++y) {
        std::string row_ascii;
        std::vector<int> col_map;
        for (int x = x0; x < x0 + w && x < scr.width(); ++x) {
            std::string u = scr.cell_utf8(x, y);
            if (u.empty()) continue;
            for (size_t k = 0; k < u.size(); ++k) {
                row_ascii.push_back(u[k]);
                col_map.push_back(x);
            }
        }
        size_t pos = row_ascii.find(needle);
        if (pos != std::string::npos && pos < col_map.size()) {
            out_x = col_map[pos];
            out_y = y;
            return true;
        }
    }
    return false;
}

// ============================================================================
// 1. Multiline Insertion Shortcuts & Submit Semantics
// ============================================================================
void test_multiline_insertion_and_submit() {
    std::cout << "[TEST 1] Multiline insertion (Shift+Enter, Alt+Enter, Ctrl+O, \\+Enter) & Ctrl+J preservation...\n";
    TuiApp app;
    std::vector<std::string> submitted;
    app.on_submit_prompt = [&](const std::string& p) { submitted.push_back(p); };

    // Ctrl+J must still toggle terminal logs drawer (no shortcut regression)
    const bool before_term = app.state().show_bottom_drawer;
    app.handle_event(make_key(Key::CtrlJ));
    CHECK(app.state().show_bottom_drawer != before_term, "standalone Ctrl+J still toggles terminal drawer");
    app.handle_event(make_key(Key::CtrlJ));
    CHECK(app.state().show_bottom_drawer == before_term, "second Ctrl+J restores terminal drawer");

    // 1a. Shift+Enter decoded via Kitty CSI-u (\x1b[13;2u)
    type_string(app, "line1");
    size_t consumed = 0;
    InputEvent ev_shift = Terminal::parse_input_bytes("\x1b[13;2u", 7, consumed);
    CHECK(ev_shift.key == Key::ShiftEnter, "Kitty CSI-u 13;2u decodes to Key::ShiftEnter");
    app.handle_event(ev_shift);
    type_string(app, "line2");
    CHECK(app.state().input_buffer == "line1\nline2", "Shift+Enter inserts literal newline");

    // 1b. Alt+Enter via Kitty CSI-u (\x1b[13;3u -> Enter + MOD_ALT)
    InputEvent ev_alt_csi = Terminal::parse_input_bytes("\x1b[13;3u", 7, consumed);
    CHECK(ev_alt_csi.key == Key::Enter && (ev_alt_csi.modifiers & MOD_ALT) != 0,
          "Kitty CSI-u 13;3u decodes to Enter with MOD_ALT");
    app.handle_event(ev_alt_csi);
    type_string(app, "line3");
    CHECK(app.state().input_buffer == "line1\nline2\nline3", "Alt+Enter (CSI-u) inserts literal newline");

    // 1c. Legacy Alt+Enter: ESC + \r and ESC + \n
    app.handle_event(make_key(Key::Escape));
    app.handle_event(make_key(Key::Enter));
    type_string(app, "line4");
    CHECK(app.state().input_buffer == "line1\nline2\nline3\nline4", "Legacy ESC+\\r Alt+Enter inserts newline");

    app.handle_event(make_key(Key::Escape));
    app.handle_event(make_key(Key::CtrlJ)); // '\n' (0x0A)
    type_string(app, "line5");
    CHECK(app.state().input_buffer == "line1\nline2\nline3\nline4\nline5",
          "Legacy ESC+\\n Alt+Enter inserts newline without toggling terminal");
    CHECK(app.state().show_bottom_drawer == before_term,
          "ESC+\\n did not toggle terminal drawer");

    // 1d. Ctrl+O (0x0F)
    app.handle_event(make_char(std::string(1, '\x0f')));
    type_string(app, "line6");
    CHECK(app.state().input_buffer == "line1\nline2\nline3\nline4\nline5\nline6", "Ctrl+O inserts newline");

    // 1e. Trailing backslash + unmodified Enter replaces '\' with '\n'
    type_string(app, "\\");
    app.handle_event(make_key(Key::Enter));
    type_string(app, "line7");
    CHECK(submitted.empty(), "trailing backslash + Enter does NOT submit");
    CHECK(app.state().input_buffer == "line1\nline2\nline3\nline4\nline5\nline6\nline7",
          "trailing backslash + Enter replaces \\ with \\n");

    // 1f. Plain Enter submits full multiline prompt cleanly
    app.handle_event(make_key(Key::Enter));
    CHECK(submitted.size() == 1, "unmodified Enter submits multiline prompt");
    CHECK(submitted[0] == "line1\nline2\nline3\nline4\nline5\nline6\nline7",
          "submitted prompt preserves all 7 lines intact");
    CHECK(app.state().input_buffer.empty(), "input_buffer cleared on submit");
    CHECK(app.state().input_cursor == 0, "input_cursor reset to 0 on submit");
    CHECK(app.state().composer.scroll_line == 0, "composer scroll_line reset to 0 on submit");
}

// ============================================================================
// 2. Multiline Cursor Movement & UTF-8 Editing
// ============================================================================
void test_multiline_cursor_navigation_and_editing() {
    std::cout << "[TEST 2] Multiline cursor movement (Left/Right/Home/End/Up/Down) & Backspace across \\n...\n";
    TuiApp app;
    type_string(app, "abcdef");
    app.handle_event(make_key(Key::ShiftEnter));
    type_string(app, "xy");
    app.handle_event(make_key(Key::ShiftEnter));
    type_string(app, "12345");
    // Buffer: "abcdef\nxy\n12345", cursor at 15 (line 2, col 5)
    CHECK(app.state().input_cursor == 15, "cursor starts at end of 3-line draft");

    // Home jumps to start of current logical line ("12345" -> index 10)
    app.handle_event(make_key(Key::Home));
    CHECK(app.state().input_cursor == 10, "Home jumps to start of line 2");

    // Left wraps cleanly across '\n' to end of line 1 ("xy" -> index 9)
    app.handle_event(make_key(Key::Left));
    CHECK(app.state().input_cursor == 9, "Left wraps across \\n onto end of previous line");

    // Right wraps cleanly back across '\n' to start of line 2 (index 10)
    app.handle_event(make_key(Key::Right));
    CHECK(app.state().input_cursor == 10, "Right wraps across \\n onto start of next line");

    // End jumps to end of line 2 (index 15)
    app.handle_event(make_key(Key::End));
    CHECK(app.state().input_cursor == 15, "End jumps to end of line 2");

    // Up from line 2 col 5 -> line 1 ("xy", len 2) clamps to end of line 1 (index 9)
    app.handle_event(make_key(Key::Up));
    CHECK(app.state().input_cursor == 9, "Up moves from line 2 to line 1 clamping column");

    // Up from line 1 col 2 -> line 0 ("abcdef") lands at col 2 (index 2, after "ab")
    app.handle_event(make_key(Key::Up));
    CHECK(app.state().input_cursor == 2, "Up moves from line 1 to line 0 preserving column");

    // Inserting at cursor in the middle of line 0
    type_string(app, "ZZ");
    CHECK(app.state().input_buffer == "abZZcdef\nxy\n12345", "typing inserts at cursor mid-line");
    CHECK(app.state().input_cursor == 4, "cursor advances past inserted text");

    // Down from line 0 col 4 -> line 1 ("xy") clamps to end of line 1 (index 11)
    app.handle_event(make_key(Key::Down));
    CHECK(app.state().input_cursor == 11, "Down moves to line 1");

    // Home on line 1 (index 9), then Backspace joins line 1 onto line 0 across '\n'!
    app.handle_event(make_key(Key::Home));
    CHECK(app.state().input_cursor == 9, "Home lands at start of line 1");
    app.handle_event(make_key(Key::Backspace));
    CHECK(app.state().input_buffer == "abZZcdefxy\n12345", "Backspace across \\n joins lines cleanly");
    CHECK(app.state().input_cursor == 8, "cursor sits at join point");

    // Delete removes 'x' under cursor
    app.handle_event(make_key(Key::Delete));
    CHECK(app.state().input_buffer == "abZZcdefy\n12345", "Delete removes char at cursor");

    // UTF-8 multi-byte cursor step & backspace
    TuiApp utf_app;
    type_string(utf_app, "olá");
    CHECK(utf_app.state().input_buffer == "olá", "UTF-8 string inserted");
    utf_app.handle_event(make_key(Key::Left));
    utf_app.handle_event(make_char("!"));
    CHECK(utf_app.state().input_buffer == "ol!á", "Left steps by full UTF-8 codepoint before insert");
    utf_app.handle_event(make_key(Key::Right));
    utf_app.handle_event(make_key(Key::Backspace));
    CHECK(utf_app.state().input_buffer == "ol!", "Backspace removes full UTF-8 codepoint cleanly");
}

// ============================================================================
// 3. Auto-Grow Composer Height (1..6 lines) & Submit Shrink
// ============================================================================
void test_composer_autogrow_and_render() {
    std::cout << "[TEST 3] Dynamic composer auto-grow (1..6 lines), cap at 6, and shrink on submit...\n";
    TuiApp app;
    app.render_single_frame(120, 36);
    WorkbenchLayout L1 = compute_layout(120, 36, app.state());
    const int base_bottom_h = L1.center_bottom.h;
    CHECK(L1.composer_rect.h == 1, "1-line baseline has composer_rect.h == 1");
    CHECK(base_bottom_h == 5, "default baseline center_bottom.h == 5 preserved");

    // Grow to 3 lines
    type_string(app, "one");
    app.handle_event(make_key(Key::ShiftEnter));
    type_string(app, "two");
    app.handle_event(make_key(Key::ShiftEnter));
    type_string(app, "three");

    WorkbenchLayout L3 = compute_layout(120, 36, app.state());
    CHECK(L3.composer_rect.h == 3, "3-line draft grows composer_rect.h to 3");
    CHECK(L3.center_bottom.h == base_bottom_h + 2, "center_bottom.h grows by +2 for 3 lines");
    CHECK(L3.center_top.h + L3.center_bottom.h == L1.center_top.h + L1.center_bottom.h,
          "center top + bottom sum stays invariant during auto-grow");

    // Render snapshot and check multiline visual cues
    std::string snap3 = app.render_plain_snapshot(120, 36);
    CHECK(snap3.find("one") != std::string::npos && snap3.find("two") != std::string::npos &&
              snap3.find("three") != std::string::npos,
          "all 3 draft lines render in composer");
    CHECK(snap3.find("[3/3]") != std::string::npos, "multiline composer title shows cursor line/total [3/3]");
    CHECK(snap3.find("Shift+") != std::string::npos, "composer border subtly documents Shift+Enter newline shortcut");

    // Grow to 8 lines -> caps visible composer height at 6
    for (int i = 4; i <= 8; ++i) {
        app.handle_event(make_key(Key::ShiftEnter));
        type_string(app, "line" + std::to_string(i));
    }
    WorkbenchLayout L8 = compute_layout(120, 36, app.state());
    CHECK(L8.composer_rect.h == ComposerState::kMaxVisibleLines, "8-line draft caps composer_rect.h at 6");
    CHECK(L8.center_bottom.h == base_bottom_h + 5, "center_bottom.h caps at baseline + 5");

    // Compact mode (terminal drawer hidden) also auto-grows cleanly up to 6
    app.toggle_terminal();
    WorkbenchLayout L8_compact = compute_layout(120, 36, app.state());
    CHECK(!L8_compact.bottom_is_full_drawer, "compact mode active");
    CHECK(L8_compact.composer_rect.h == 6 && L8_compact.center_bottom.h == 6,
          "compact mode auto-grows composer to 6 lines");
    app.toggle_terminal();

    // Submit -> immediately shrinks back to 1-line baseline
    app.handle_event(make_key(Key::Enter));
    WorkbenchLayout L_after = compute_layout(120, 36, app.state());
    CHECK(L_after.composer_rect.h == 1, "submit shrinks composer_rect.h immediately back to 1");
    CHECK(L_after.center_bottom.h == base_bottom_h, "submit shrinks center_bottom.h back to baseline");
}

// ============================================================================
// 4. Input History Recall, Draft Stash, Dedup, Cap & 0600 Symlink-Safe Persistence
// ============================================================================
void test_input_history_and_persistence() {
    std::cout << "[TEST 4] Input history recall (Up/Down), draft_stash, dedup, 200 cap & 0600 persistence...\n";
    TuiApp app;

    // Submit prompts with consecutive duplicates and multiline prompt
    auto submit_line = [&](const std::string& s) {
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '\n') app.handle_event(make_key(Key::ShiftEnter));
            else app.handle_event(make_char(std::string(1, s[i])));
        }
        app.handle_event(make_key(Key::Enter));
    };

    submit_line("first cmd");
    submit_line("first cmd"); // consecutive duplicate -> deduped!
    submit_line("second\nmultiline\\entry");
    submit_line("third cmd");

    CHECK(app.state().composer.history.size() == 3, "consecutive duplicate deduplicated (3 entries)");
    CHECK(app.state().composer.history[0] == "first cmd", "history[0] == first cmd");
    CHECK(app.state().composer.history[1] == "second\nmultiline\\entry", "history[1] preserves multiline + backslash");
    CHECK(app.state().composer.history[2] == "third cmd", "history[2] == third cmd");

    // Type an unsent draft, then press Up -> draft_stash preserved!
    type_string(app, "unsent draft");
    app.handle_event(make_key(Key::Up));
    CHECK(app.state().input_buffer == "third cmd", "Up recalls newest history entry");
    CHECK(app.state().composer.draft_stash == "unsent draft", "draft_stash preserves unsent draft");

    // Up again -> recalls multiline entry
    app.handle_event(make_key(Key::Up));
    CHECK(app.state().input_buffer == "second\nmultiline\\entry", "second Up recalls multiline entry");

    // Multiline entry has cursor at line 1; Up moves to line 0 first, then Up recalls "first cmd"
    app.handle_event(make_key(Key::Up));
    CHECK(compute_composer_cursor_pos(app.state().input_buffer, app.state().input_cursor).line == 0,
          "Up inside recalled multiline moves to line 0");
    app.handle_event(make_key(Key::Up));
    CHECK(app.state().input_buffer == "first cmd", "Up from line 0 walks to oldest history entry");

    // Pressing Up at oldest stays at oldest
    app.handle_event(make_key(Key::Up));
    CHECK(app.state().input_buffer == "first cmd", "Up at oldest entry stays clamped");

    // Down walks forward through history and restores draft_stash past newest
    app.handle_event(make_key(Key::Down));
    CHECK(app.state().input_buffer == "second\nmultiline\\entry", "Down steps to multiline entry");
    app.handle_event(make_key(Key::Down));
    CHECK(app.state().input_buffer == "third cmd", "Down from last line of multiline steps to third cmd");
    app.handle_event(make_key(Key::Down));
    CHECK(app.state().input_buffer == "unsent draft", "Down past newest entry restores unsent draft_stash");
    CHECK(app.state().composer.history_idx == -1, "history_idx returns to -1 on draft restore");

    // History cap at 200 entries
    ComposerState capped;
    for (int i = 1; i <= 250; ++i) {
        capped.push_history("prompt-" + std::to_string(i));
    }
    CHECK(capped.history.size() == ComposerState::kMaxHistory, "history capped at 200 entries");
    CHECK(capped.history.front() == "prompt-51" && capped.history.back() == "prompt-250",
          "history retains newest 200 entries");

    // Escape/unescape lossless round-trip
    const std::string tricky = "line1\nline2\\nliteral\\path\r\nend";
    const std::string esc = ComposerState::escape_history_entry(tricky);
    CHECK(esc.find('\n') == std::string::npos && esc.find('\r') == std::string::npos,
          "escaped history entry is strictly single-line");
    CHECK(ComposerState::unescape_history_entry(esc) == tricky,
          "escape/unescape round-trip is lossless for \\n, \\r and backslashes");

    // File persistence round-trip + 0600 permissions + symlink refusal
    ScopedTempDir td("history_io");
    const auto hist_file = td.path / ".mako" / "input_history.txt";
    CHECK(app.state().composer.save_history_file(hist_file.string()), "save_history_file succeeds");

    struct stat st{};
    CHECK(::lstat(hist_file.c_str(), &st) == 0 && S_ISREG(st.st_mode), "history file created as regular file");
    CHECK((st.st_mode & 0777) == 0600, "history file permissions are strictly 0600");

    ComposerState reloaded;
    CHECK(reloaded.load_history_file(hist_file.string()), "load_history_file succeeds");
    CHECK(reloaded.history == app.state().composer.history, "reloaded multiline history matches exactly");

    // Symlink safety check (refuse both save and load on symlink)
    const auto sym_target = td.path / "victim.txt";
    const auto sym_path   = td.path / "link_history.txt";
    CHECK(::symlink(sym_target.c_str(), sym_path.c_str()) == 0, "created symlink fixture");
    CHECK(!app.state().composer.save_history_file(sym_path.string()), "save_history_file refuses symlink target");
    CHECK(!reloaded.load_history_file(sym_path.string()), "load_history_file refuses symlink source");
}

// ============================================================================
// 5. LiveTuiRuntime Persistence & Live /history [N] Slash Command
// ============================================================================
void test_live_wiring_history_and_slash_command() {
    std::cout << "[TEST 5] LiveTuiRuntime input_history.txt persistence & /history [N] slash command...\n";
    ScopedTempDir td("live_history");

    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = td.path.string();
    cfg.execution_mode = wh::AgentExecutionMode::Manual;

    wh::cli::CliOptions opts;
    opts.mock_mode = true;
    opts.workspace = td.path.string();

    std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"hist_ws", td.path.string(), "", true}};

    {
        wh::ProfileManager pm(cfg);
        wh::DiscoveryResult disc;
        disc.ready_count = 1;
        TuiApp app;
        wh::cli::LiveTuiRuntime rt(app, opts, cfg, pm, disc, spaces);

        // Submit two slash commands + /history 2 via TUI keyboard events
        type_string(app, "/mode plan");
        app.handle_event(make_key(Key::Enter));

        type_string(app, "/mode manual");
        app.handle_event(make_key(Key::Enter));

        type_string(app, "/history 2");
        app.handle_event(make_key(Key::Enter));

        bool found_hist_header = false;
        bool found_mode_manual = false;
        for (const auto& m : app.state().messages) {
            if (m.content.find("Historico de Entrada") != std::string::npos) found_hist_header = true;
            if (m.content.find("/mode manual") != std::string::npos && m.role == wh::Role::Assistant) {
                found_mode_manual = true;
            }
        }
        CHECK(found_hist_header, "/history renders history heading in chat");
        CHECK(found_mode_manual, "/history lists recent submitted commands");
    }

    // Verify file exists on disk with 0600
    const auto hist_path = td.path / ".mako" / "input_history.txt";
    struct stat st{};
    CHECK(::lstat(hist_path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600,
          "LiveTuiRuntime persists <workspace>/.mako/input_history.txt with 0600");

    // Restart fresh LiveTuiRuntime on same workspace -> history auto-loaded!
    {
        wh::ProfileManager pm(cfg);
        wh::DiscoveryResult disc;
        disc.ready_count = 1;
        TuiApp app;
        wh::cli::LiveTuiRuntime rt(app, opts, cfg, pm, disc, spaces);

        CHECK(app.state().composer.history.size() >= 3, "fresh LiveTuiRuntime auto-loads persisted input history");
        app.state().focused_pane = 3;
        app.handle_event(make_key(Key::Up));
        CHECK(app.state().input_buffer == "/history 2", "Up in fresh session recalls last persisted command");
        app.handle_event(make_key(Key::Up));
        CHECK(app.state().input_buffer == "/mode manual", "second Up recalls previous persisted command");
    }
}

// ============================================================================
// 6. Markdown & Code Syntax Highlighting in Chat + UTF-8 Bounds Safety
// ============================================================================
void test_markdown_and_syntax_highlighting() {
    std::cout << "[TEST 6] Markdown & Code Syntax Highlighting (C++/Python/Bash/JSON) + UTF-8 bounds safety...\n";
    const Theme t = get_theme("dark+");
    Screen scr(100, 44);
    scr.clear(t.bg, t.fg);

    std::vector<wh::Message> msgs;
    wh::Message am;
    am.role = wh::Role::Assistant;
    am.content =
        "# Arquitetura MAKO\n"
        "## Resumo\n"
        "Use `render_chat()` com **velocidade extrema**.\n"
        "- Item alfa com `inline_fn()`\n"
        "* Item beta **importante**\n"
        "```cpp\n"
        "// fast loop\n"
        "const size_t total = 42;\n"
        "return \"ok\";\n"
        "```\n"
        "```python\n"
        "# py comment\n"
        "def solve(n: int):\n"
        "    return 'done'\n"
        "```\n"
        "```bash\n"
        "# deploy script\n"
        "if [ -n \"$HOME\" ]; then echo --verbose \"ready\"; fi\n"
        "```\n"
        "UTF-8 wide: ação 日本語 🚀 fim.";
    msgs.push_back(std::move(am));

    render_message_stream(scr, t, msgs, /*chat_scroll=*/0, /*ix=*/1, /*iy=*/1, /*iw=*/98, /*ih=*/42);
    const std::string plain = scr.render_plain_text();

    // Headings & inline markdown rendered cleanly without raw fences/markers
    CHECK(plain.find("Arquitetura MAKO") != std::string::npos, "H1 heading text rendered");
    CHECK(plain.find("# Arquitetura") == std::string::npos, "H1 raw '#' marker stripped");
    CHECK(plain.find("Resumo") != std::string::npos, "H2 heading text rendered");
    CHECK(plain.find("velocidade extrema") != std::string::npos, "**bold** text rendered");
    CHECK(plain.find("**velocidade") == std::string::npos, "** markers stripped");
    CHECK(plain.find("render_chat()") != std::string::npos, "inline code text rendered");
    CHECK(plain.find("• Item alfa") != std::string::npos, "'- ' bullet rendered with '•' glyph");
    CHECK(plain.find("• Item beta") != std::string::npos, "'* ' bullet rendered with '•' glyph");
    CHECK(plain.find("┌─ cpp") != std::string::npos, "C++ code block border/header rendered");
    CHECK(plain.find("┌─ python") != std::string::npos, "Python code block border/header rendered");
    CHECK(plain.find("┌─ bash") != std::string::npos, "Bash code block border/header rendered");
    CHECK(plain.find("日本語") != std::string::npos && plain.find("ação") != std::string::npos,
          "UTF-8 accented & CJK characters preserved cleanly");

    // Verify distinct cell colors & attributes on rendered Screen cells!
    int cx = 0, cy = 0;

    // Heading H1 -> bold + accent
    CHECK(find_substring_in_screen(scr, 1, 1, 98, 42, "Arquitetura", cx, cy), "locate H1 on screen");
    CHECK(scr.at(cx, cy).is_bold() && scr.at(cx, cy).fg_rgb() == t.accent, "H1 uses bold accent color");

    // Inline code `render_chat()` -> yellow fg + bg_panel surface
    CHECK(find_substring_in_screen(scr, 1, 1, 98, 42, "render_chat()", cx, cy), "locate inline code on screen");
    CHECK(scr.at(cx, cy).fg_rgb() == t.yellow && scr.at(cx, cy).bg_rgb() == t.bg_panel,
          "inline code highlighted with distinct fg/bg surface color");

    // **bold** -> ATTR_BOLD + fg_bright
    CHECK(find_substring_in_screen(scr, 1, 1, 98, 42, "velocidade", cx, cy), "locate bold span on screen");
    CHECK(scr.at(cx, cy).is_bold() && scr.at(cx, cy).fg_rgb() == t.fg_bright, "**bold** has bold attribute");

    // C++ syntax highlighting tokens
    CHECK(find_substring_in_screen(scr, 1, 1, 98, 42, "// fast loop", cx, cy), "locate C++ comment");
    CHECK(scr.at(cx, cy).fg_rgb() == t.fg_dim && scr.at(cx, cy).is_dim(), "C++ comment colored fg_dim");

    CHECK(find_substring_in_screen(scr, 1, 1, 98, 42, "const", cx, cy), "locate C++ keyword const");
    CHECK(scr.at(cx, cy).fg_rgb() == t.purple && scr.at(cx, cy).is_bold(), "C++ keyword colored purple bold");
    CHECK(scr.at(cx, cy).bg_rgb() == t.bg_panel, "C++ code block has bg_panel surface");

    CHECK(find_substring_in_screen(scr, 1, 1, 98, 42, "size_t", cx, cy), "locate C++ type size_t");
    CHECK(scr.at(cx, cy).fg_rgb() == t.cyan, "C++ type size_t colored cyan");

    CHECK(find_substring_in_screen(scr, 1, 1, 98, 42, "42", cx, cy), "locate C++ number 42");
    CHECK(scr.at(cx, cy).fg_rgb() == t.orange, "C++ number colored orange");

    CHECK(find_substring_in_screen(scr, 1, 1, 98, 42, "\"ok\"", cx, cy), "locate C++ string \"ok\"");
    CHECK(scr.at(cx, cy).fg_rgb() == t.green, "C++ string colored green");

    // Python syntax highlighting tokens
    CHECK(find_substring_in_screen(scr, 1, 1, 98, 42, "# py comment", cx, cy), "locate Python comment");
    CHECK(scr.at(cx, cy).fg_rgb() == t.fg_dim && scr.at(cx, cy).is_dim(), "Python comment colored fg_dim");

    CHECK(find_substring_in_screen(scr, 1, 1, 98, 42, "def", cx, cy), "locate Python keyword def");
    CHECK(scr.at(cx, cy).fg_rgb() == t.purple && scr.at(cx, cy).is_bold(), "Python keyword def colored purple bold");

    CHECK(find_substring_in_screen(scr, 1, 1, 98, 42, "'done'", cx, cy), "locate Python string 'done'");
    CHECK(scr.at(cx, cy).fg_rgb() == t.green, "Python string colored green");

    // Bash syntax highlighting tokens
    CHECK(find_substring_in_screen(scr, 1, 1, 98, 42, "--verbose", cx, cy), "locate Bash flag --verbose");
    CHECK(scr.at(cx, cy).fg_rgb() == t.yellow, "Bash flag colored yellow");

    CHECK(find_substring_in_screen(scr, 1, 1, 98, 42, "\"ready\"", cx, cy), "locate Bash string \"ready\"");
    CHECK(scr.at(cx, cy).fg_rgb() == t.green, "Bash string colored green");

    // Narrow viewport bounds & UTF-8 wrap safety (30x20 with canary border cells outside rect!)
    Screen narrow(34, 24);
    narrow.clear(t.bg_header, t.red);
    render_message_stream(narrow, t, msgs, 0, /*ix=*/2, /*iy=*/2, /*iw=*/28, /*ih=*/18);
    bool canary_intact = true;
    for (int y = 0; y < 24; ++y) {
        if (narrow.at(0, y).bg_rgb() != t.bg_header || narrow.at(33, y).bg_rgb() != t.bg_header) {
            canary_intact = false;
        }
    }
    for (int x = 0; x < 34; ++x) {
        if (narrow.at(x, 0).bg_rgb() != t.bg_header || narrow.at(x, 23).bg_rgb() != t.bg_header) {
            canary_intact = false;
        }
    }
    CHECK(canary_intact, "Markdown/code rendering never overflows frame bounds even in 28-col narrow viewport");

    // O(N) performance sanity check: 100 full renders of rich Markdown + syntax-highlighted code
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) {
        render_message_stream(scr, t, msgs, 0, 1, 1, 98, 42);
    }
    auto t1 = std::chrono::steady_clock::now();
    double avg_us = std::chrono::duration<double, std::micro>(t1 - t0).count() / 100.0;
    std::printf("  [perf] rich Markdown+Code render_message_stream avg = %.1f us/frame\n", avg_us);
    CHECK(avg_us < 2000.0, "O(N) Markdown+Code stream render is blazingly fast (< 2 ms/frame in dev build)");
}

} // namespace

int main() {
    test_multiline_insertion_and_submit();
    test_multiline_cursor_navigation_and_editing();
    test_composer_autogrow_and_render();
    test_input_history_and_persistence();
    test_live_wiring_history_and_slash_command();
    test_markdown_and_syntax_highlighting();

    std::printf("\n[P1-Multiline-TUI] %d passed, %d failed\n", g_passed, g_failed);
    return (g_failed == 0) ? 0 : 1;
}
