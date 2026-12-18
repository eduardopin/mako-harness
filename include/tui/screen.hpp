#pragma once
// Double-buffered 24-bit ANSI/VT100 Screen renderer & POSIX termios Terminal
// F1B 120 FPS Engine: 24-byte POD Cell, GraphemePool, OSC 8 HyperlinkTable,
// DEC 2026 Synchronized Output, Kitty Keyboard Protocol, SGR 1006 Mouse (incl. 1003 hover),
// DEC 2048 In-Band Resize, OSC 52 Clipboard, --no-alt-screen, and IME cursor positioning.
// Zero external dependencies (no ncurses, no FTXUI).

#include "themes.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <termios.h>
#endif

namespace wh::tui {

// ---------------------------------------------------------------------------
// UTF-8 decoding, FNV-1a hashing, and terminal column display width helpers
// ---------------------------------------------------------------------------

size_t utf8_next_codepoint(const std::string& s, size_t pos, uint32_t& cp);
size_t utf8_next_codepoint(std::string_view s, size_t pos, uint32_t& cp);
int utf8_codepoint_width(uint32_t cp);
int utf8_display_width(const std::string& s);
std::string utf8_truncate(const std::string& s, int max_cols);
void utf8_append_codepoint(std::string& out, uint32_t cp);

constexpr uint32_t fnv1a_32(std::string_view s) noexcept {
    uint32_t h = 2166136261u;
    for (char ch : s) {
        h ^= static_cast<unsigned char>(ch);
        h *= 16777619u;
    }
    return h;
}

// ---------------------------------------------------------------------------
// 24-Byte POD Cell, GraphemePool & HyperlinkTable
// ---------------------------------------------------------------------------

enum ColorMode : uint8_t {
    COLOR_DEFAULT = 0,
    COLOR_INDEXED = 1,
    COLOR_RGB     = 2,
};

enum UnderlineStyle : uint8_t {
    UL_NONE   = 0,
    UL_SINGLE = 1,
    UL_DOUBLE = 2,
    UL_CURLY  = 3,
    UL_DOTTED = 4,
    UL_DASHED = 5,
};

enum CellAttr : uint16_t {
    ATTR_NONE      = 0u,
    ATTR_BOLD      = 1u << 0,
    ATTR_DIM       = 1u << 1,
    ATTR_ITALIC    = 1u << 2,
    ATTR_UNDERLINE = 1u << 3,
    ATTR_UNDERCURL = 1u << 4,
    ATTR_BLINK     = 1u << 5,
    ATTR_REVERSE   = 1u << 6,
    ATTR_STRIKE    = 1u << 7,
    ATTR_WIDE_LEAD = 1u << 8,
    ATTR_WIDE_CONT = 1u << 9,
    ATTR_GRAPHEME  = 1u << 10,
    ATTR_HYPERLINK = 1u << 11,
};

struct alignas(4) Cell {
    uint32_t glyph   = 0x20u;        // [0..3]  Unicode codepoint (<=0x10FFFF) OR GraphemePool index when ATTR_GRAPHEME set
    uint32_t fg      = pack_rgb({}); // [4..7]  (mode<<24) | (r<<16) | (g<<8) | b
    uint32_t bg      = pack_rgb({}); // [8..11] (mode<<24) | (r<<16) | (g<<8) | b
    uint32_t ul      = 0u;           // [12..15](ul_style<<24) | (r<<16) | (g<<8) | b
    uint16_t attrs   = ATTR_NONE;    // [16..17] bold|dim|italic|underline|undercurl|blink|reverse|strike|wide_lead|wide_cont|grapheme|hyperlink
    uint16_t link_id = 0u;           // [18..19] OSC 8 hyperlink index in Screen::HyperlinkTable (0 = none)
    uint32_t extra   = 0u;           // [20..23] FNV-1a 32-bit hash of multi-codepoint grapheme cluster (0 for single codepoint)

    static constexpr uint32_t pack_rgb(Rgb c) noexcept {
        return (static_cast<uint32_t>(COLOR_RGB) << 24) |
               (static_cast<uint32_t>(c.r) << 16) |
               (static_cast<uint32_t>(c.g) << 8)  |
                static_cast<uint32_t>(c.b);
    }

    static constexpr uint32_t pack_indexed(uint8_t idx) noexcept {
        return (static_cast<uint32_t>(COLOR_INDEXED) << 24) | static_cast<uint32_t>(idx);
    }

    static constexpr uint32_t pack_default_color() noexcept {
        return static_cast<uint32_t>(COLOR_DEFAULT) << 24;
    }

    static constexpr uint32_t pack_ul(UnderlineStyle style, Rgb c = {}) noexcept {
        return (static_cast<uint32_t>(style) << 24) |
               (static_cast<uint32_t>(c.r) << 16) |
               (static_cast<uint32_t>(c.g) << 8)  |
                static_cast<uint32_t>(c.b);
    }

    static constexpr Rgb unpack_rgb(uint32_t packed) noexcept {
        return Rgb{
            static_cast<uint8_t>((packed >> 16) & 0xFFu),
            static_cast<uint8_t>((packed >> 8)  & 0xFFu),
            static_cast<uint8_t>( packed        & 0xFFu)
        };
    }

    static constexpr ColorMode color_mode(uint32_t packed) noexcept {
        return static_cast<ColorMode>((packed >> 24) & 0xFFu);
    }

    constexpr Rgb fg_rgb() const noexcept { return unpack_rgb(fg); }
    constexpr Rgb bg_rgb() const noexcept { return unpack_rgb(bg); }
    constexpr Rgb ul_rgb() const noexcept { return unpack_rgb(ul); }
    constexpr UnderlineStyle ul_style() const noexcept {
        return static_cast<UnderlineStyle>((ul >> 24) & 0xFFu);
    }

    constexpr bool is_bold() const noexcept         { return (attrs & ATTR_BOLD) != 0; }
    constexpr bool is_dim() const noexcept          { return (attrs & ATTR_DIM) != 0; }
    constexpr bool is_italic() const noexcept       { return (attrs & ATTR_ITALIC) != 0; }
    constexpr bool is_underline() const noexcept    { return (attrs & ATTR_UNDERLINE) != 0; }
    constexpr bool is_undercurl() const noexcept    { return (attrs & ATTR_UNDERCURL) != 0; }
    constexpr bool is_blink() const noexcept        { return (attrs & ATTR_BLINK) != 0; }
    constexpr bool is_reverse() const noexcept      { return (attrs & ATTR_REVERSE) != 0; }
    constexpr bool is_strike() const noexcept       { return (attrs & ATTR_STRIKE) != 0; }
    constexpr bool is_wide_lead() const noexcept    { return (attrs & ATTR_WIDE_LEAD) != 0; }
    constexpr bool is_continuation() const noexcept { return (attrs & ATTR_WIDE_CONT) != 0; }
    constexpr bool is_grapheme() const noexcept     { return (attrs & ATTR_GRAPHEME) != 0; }
    constexpr bool has_hyperlink() const noexcept   { return (attrs & ATTR_HYPERLINK) != 0 && link_id != 0; }

    constexpr bool operator==(const Cell& o) const noexcept = default;
    constexpr bool operator!=(const Cell& o) const noexcept = default;
};

static_assert(sizeof(Cell) == 24);
static_assert(std::is_trivially_copyable_v<Cell>);
static_assert(std::has_unique_object_representations_v<Cell>);

// Flat-arena side table for multi-codepoint grapheme clusters (ZWJ emoji, combining diacritics, VS16).
// Steady-state frame rendering performs zero heap allocations because reset() preserves capacity.
class GraphemePool {
public:
    struct Entry {
        uint32_t offset = 0;
        uint32_t len    = 0;
        uint32_t hash   = 0;
    };

    void reset() noexcept {
        if (entries_.empty()) return;
        arena_.clear();
        entries_.clear();
        std::fill(buckets_.begin(), buckets_.end(), kEmpty);
    }

    uint32_t intern(std::string_view utf8, uint32_t& out_hash);

    std::string_view get(uint32_t idx) const noexcept {
        if (idx >= entries_.size()) return {};
        const Entry& e = entries_[idx];
        return std::string_view(arena_.data() + e.offset, e.len);
    }

    size_t size() const noexcept { return entries_.size(); }
    bool empty() const noexcept  { return entries_.empty(); }

private:
    void rehash(size_t new_cap);

    static constexpr uint32_t kEmpty = 0xFFFFFFFFu;
    std::string arena_;
    std::vector<Entry> entries_;
    std::vector<uint32_t> buckets_;
};

// Flat-arena side table for OSC 8 clickable hyperlink URIs (1-based link_id; 0 = none).
class HyperlinkTable {
public:
    struct Entry {
        uint32_t offset = 0;
        uint32_t len    = 0;
        uint32_t hash   = 0;
    };

    void reset() noexcept {
        if (entries_.empty()) return;
        arena_.clear();
        entries_.clear();
    }

    uint16_t intern(std::string_view uri, uint32_t* out_hash = nullptr);

    std::string_view get(uint16_t id) const noexcept {
        if (id == 0 || id > entries_.size()) return {};
        const Entry& e = entries_[static_cast<size_t>(id) - 1u];
        return std::string_view(arena_.data() + e.offset, e.len);
    }

    size_t size() const noexcept { return entries_.size(); }
    bool empty() const noexcept  { return entries_.empty(); }

private:
    std::string arena_;
    std::vector<Entry> entries_;
};

// ---------------------------------------------------------------------------
// Double-Buffered 120 FPS Screen
// ---------------------------------------------------------------------------

inline constexpr int    kMaxScreenCols  = 4096;
inline constexpr int    kMaxScreenRows  = 2048;
inline constexpr size_t kMaxScreenCells = 2'000'000u;

class Screen {
public:
    Screen() = default;
    Screen(int w, int h);

    int width() const  { return w_; }
    int height() const { return h_; }

    void resize(int w, int h);
    void invalidate() { force_full_redraw_ = true; }
    void clear(Rgb bg, Rgb fg);

    // DEC 2026 Synchronized Output wrapper (\x1b[?2026h ... \x1b[?2026l), enabled by default.
    void set_sync_output(bool enabled) noexcept { sync_output_ = enabled; }
    bool sync_output() const noexcept { return sync_output_; }

    // IME cursor positioning (CURSOR_MARKER) emitted cleanly at end of flush_diff().
    void set_ime_cursor(int x, int y, bool visible) noexcept {
        ime_x_ = x;
        ime_y_ = y;
        ime_visible_ = visible;
    }
    bool ime_cursor_visible() const noexcept { return ime_visible_; }
    int ime_cursor_x() const noexcept { return ime_x_; }
    int ime_cursor_y() const noexcept { return ime_y_; }

    void put(int x, int y, const std::string& utf8, Rgb fg, Rgb bg,
             bool bold = false, bool dim = false,
             bool italic = false, bool underline = false);

    // Zero-allocation fast path for VtBackend and single-codepoint writers.
    void put_codepoint(int x, int y, uint32_t cp, Rgb fg, Rgb bg,
                       uint16_t attrs = ATTR_NONE, uint32_t ul = 0u, uint16_t link_id = 0u);

    void put_codepoint_packed(int x, int y, uint32_t cp, uint32_t fg_packed, uint32_t bg_packed,
                              uint16_t attrs = ATTR_NONE, uint32_t ul = 0u, uint16_t link_id = 0u);

    void put_cell(int x, int y, const Cell& cell);

    void put_hyperlink(int x, int y, const std::string& utf8, const std::string& uri,
                       Rgb fg, Rgb bg, bool bold = false, bool dim = false,
                       bool italic = false, bool underline = true);

    int draw_text(int x, int y, int max_w, const std::string& text,
                  Rgb fg, Rgb bg, bool bold = false, bool dim = false,
                  bool italic = false, bool underline = false);

    int draw_hyperlink(int x, int y, int max_w, const std::string& text, const std::string& uri,
                       Rgb fg, Rgb bg, bool bold = false, bool dim = false,
                       bool italic = false, bool underline = true);

    void fill_rect(int x, int y, int w, int h, Rgb bg, Rgb fg = {212, 212, 212},
                   const std::string& fill_utf8 = " ");

    void draw_hline(int x, int y, int w, const std::string& ch, Rgb fg, Rgb bg);
    void draw_vline(int x, int y, int h, const std::string& ch, Rgb fg, Rgb bg);

    void draw_box(int x, int y, int w, int h, const std::string& title,
                  Rgb border_fg, Rgb title_fg, Rgb bg, bool title_bold = true);

    const Cell& at(int x, int y) const {
        const auto& buf = swapped_ ? front_ : back_;
        return buf[idx(std::clamp(x, 0, w_ - 1), std::clamp(y, 0, h_ - 1))];
    }

    const Cell& front_at(int x, int y) const {
        return front_[idx(std::clamp(x, 0, w_ - 1), std::clamp(y, 0, h_ - 1))];
    }

    // Reconstructs UTF-8 string for cell (x, y) from single codepoint or active GraphemePool.
    std::string cell_utf8(int x, int y) const;

    // Recolors an already-drawn cell in back_ for live selection highlight (zero alloc).
    void highlight_cell(int x, int y, Rgb fg, Rgb bg);

    // Extracts clean trimmed UTF-8 text from normalized selection (x0,y0)..(x1,y1) clipped to rect (bx,by,bw,bh).
    std::string extract_selection_text(int x0, int y0, int x1, int y1,
                                       int bx, int by, int bw, int bh) const;

    // Returns OSC 8 URI associated with cell (x, y), or empty string if none.
    std::string cell_hyperlink(int x, int y) const;

    const GraphemePool& grapheme_pool() const noexcept {
        return swapped_ ? front_pool_ : back_pool_;
    }

    const HyperlinkTable& hyperlink_table() const noexcept {
        return swapped_ ? front_links_ : back_links_;
    }

    // Emits ONLY changed cells relative to front_ as minimal 24-bit ANSI sequences
    // (row-level memcmp skip, std::to_chars, coalesced SGR, OSC 8, DEC 2026),
    // then O(1) swaps front_/back_ + pools + link tables. Returns "" (0 bytes) when identical.
    std::string flush_diff();

    // Plain-text snapshot (no ANSI) for headless testing & diff assertions.
    std::string render_plain_text() const;

private:
    size_t idx(int x, int y) const noexcept {
        return static_cast<size_t>(y) * static_cast<size_t>(w_) + static_cast<size_t>(x);
    }

    void sync_back_from_front();
    void clear_orphan_wide(int x, int y);
    void put_utf8_internal(int x, int y, std::string_view utf8, uint32_t fg_p, uint32_t bg_p,
                           uint16_t base_attrs, uint32_t ul, uint16_t link_id, uint32_t link_hash);
    bool ime_dirty() const noexcept {
        return ime_visible_ != last_ime_visible_ ||
               (ime_visible_ && (ime_x_ != last_ime_x_ || ime_y_ != last_ime_y_));
    }

    int w_ = 0;
    int h_ = 0;
    std::vector<Cell> back_;
    std::vector<Cell> front_;
    GraphemePool back_pool_;
    GraphemePool front_pool_;
    HyperlinkTable back_links_;
    HyperlinkTable front_links_;
    bool force_full_redraw_ = true;
    bool swapped_           = false;
    bool sync_output_       = true;

    // IME cursor state
    int ime_x_              = 0;
    int ime_y_              = 0;
    bool ime_visible_       = false;
    int last_ime_x_         = -1;
    int last_ime_y_         = -1;
    bool last_ime_visible_  = false;
};

// ---------------------------------------------------------------------------
// Input Events & Modern POSIX termios Terminal
// ---------------------------------------------------------------------------

enum KeyMod : uint8_t {
    MOD_NONE  = 0u,
    MOD_SHIFT = 1u << 0, // 1
    MOD_ALT   = 1u << 1, // 2
    MOD_CTRL  = 1u << 2, // 4
    MOD_SUPER = 1u << 3, // 8
};

enum class Key : uint8_t {
    None = 0,
    Char,
    Enter,
    ShiftEnter,
    CtrlEnter,
    Backspace,
    Delete,
    Tab,
    BackTab,
    Escape,
    Up,
    Down,
    Left,
    Right,
    PageUp,
    PageDown,
    Home,
    End,
    F1,
    F2,
    F3,
    F4,
    F5,
    F6,
    F7,
    F8,
    F9,
    F10,
    F11,
    F12,
    CtrlA,
    CtrlB,
    CtrlC,
    CtrlD,
    CtrlE,
    CtrlF,
    CtrlJ,
    CtrlK,
    CtrlL,
    CtrlN,
    CtrlP,
    CtrlQ,
    CtrlR,
    CtrlS,
    CtrlT,
    CtrlU,
    CtrlV,
    CtrlW,
    CtrlZ,
    CtrlShiftC,
    CtrlShiftP,
    Alt1,
    Alt2,
    Alt3,
    Alt4,
    Alt5,
    Alt6,
    Alt7,
    Alt8,
    Alt9,
    Paste,
    MouseClick,
    MouseRelease,
    MouseDrag,
    MouseMove,
    MouseWheelUp,
    MouseWheelDown,
    Resize
};

struct InputEvent {
    Key key = Key::None;
    std::string text;
    int mouse_x = 0;
    int mouse_y = 0;
    int mouse_button = 0;
    int width = 0;
    int height = 0;
    uint8_t modifiers = MOD_NONE;
};

class Terminal {
public:
    Terminal() = default;
    ~Terminal();

    Terminal(const Terminal&) = delete;
    Terminal& operator=(const Terminal&) = delete;

    static void install_winch_handler();

    // Protocol configuration (set before enter_raw_mode, or toggle mouse hover live).
    void set_kitty_keyboard(bool enabled) noexcept { kitty_kbd_requested_ = enabled; }
    bool kitty_keyboard_enabled() const noexcept   { return kitty_kbd_active_; }
    bool negotiate_kitty_keyboard(int timeout_ms = 25);
    static bool parse_kitty_probe_response(std::string_view resp, int& out_flags) noexcept;

    void set_mouse_hover(bool enabled);
    bool mouse_hover_enabled() const noexcept { return mouse_hover_enabled_; }

    void set_inband_resize(bool enabled) noexcept { inband_resize_enabled_ = enabled; }
    bool inband_resize_enabled() const noexcept   { return inband_resize_enabled_; }

    void set_use_alt_screen(bool enabled) noexcept { use_alt_screen_ = enabled; }
    bool use_alt_screen() const noexcept           { return use_alt_screen_; }

    // OSC 52 clipboard helper: returns "\x1b]52;c;<base64>\x07".
    static std::string format_osc52_copy(std::string_view utf8);

    // Deterministic protocol setup/teardown escape sequence builders (used by enter/leave_raw_mode & tests).
    std::string build_enter_sequences() const;
    std::string build_leave_sequences() const;

    bool enter_raw_mode();
    void leave_raw_mode();
    bool is_raw_active() const { return raw_active_; }

    std::pair<int, int> get_size() const;
    void write_all(const std::string& data) const;

    static constexpr size_t kMaxBracketedPasteBytes = 256u * 1024u;

    static bool is_incomplete_bracketed_paste(const std::string& buf);

    bool poll_event(InputEvent& out, int timeout_ms = 33);
    bool poll_event_from_fd(int fd, InputEvent& out, int timeout_ms = 33);
    bool has_buffered_input() const noexcept { return !rx_buf_.empty(); }

    // Pure, deterministic ANSI/VT100 + Kitty CSI-u + SGR 1006 Mouse + DEC 2048 Resize + UTF-8 decoder.
    static InputEvent parse_input_bytes(const char* buf, size_t len, size_t& consumed);

private:
    static void on_sigwinch(int);

    static std::atomic<bool> winch_flag_;

    bool raw_active_             = false;
    bool use_alt_screen_         = true;
    bool alt_screen_active_      = false;
    bool kitty_kbd_requested_    = true;
    bool kitty_kbd_active_       = false;
    bool mouse_hover_enabled_    = false;
    bool inband_resize_enabled_  = true;
#ifndef _WIN32
    termios orig_termios_{};
#else
    unsigned long orig_in_mode_  = 0;
    unsigned long orig_out_mode_ = 0;
    unsigned int  orig_in_cp_    = 0;
    unsigned int  orig_out_cp_   = 0;
    int           last_win_w_    = 0;
    int           last_win_h_    = 0;
#endif
    std::string rx_buf_;
};

} // namespace wh::tui

namespace wh {
using tui::ColorMode;
using enum tui::ColorMode;
using tui::UnderlineStyle;
using enum tui::UnderlineStyle;
using tui::CellAttr;
using enum tui::CellAttr;
using tui::Cell;
using tui::GraphemePool;
using tui::HyperlinkTable;
using tui::kMaxScreenCols;
using tui::kMaxScreenRows;
using tui::kMaxScreenCells;
using tui::Screen;
using tui::KeyMod;
using enum tui::KeyMod;
using tui::Key;
using tui::InputEvent;
using tui::Terminal;
using tui::utf8_display_width;
using tui::utf8_truncate;
using tui::fnv1a_32;
} // namespace wh
