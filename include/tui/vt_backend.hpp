#pragma once
// Backend-agnostic C++20 virtual terminal emulator interface for MAKO Harness v4.
// Decouples PTY stream emulation (libvterm, libghostty-vt, or reference VT100)
// from wh::tui::Screen composition without modifying screen.hpp or themes.hpp.

#include "screen.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace wh::tui {

enum class VtCursorShape : uint8_t {
    Block     = 0,
    Underline = 1,
    Bar       = 2,
};

struct VtCursorState {
    int           x       = 0;
    int           y       = 0;
    bool          visible = true;
    VtCursorShape shape   = VtCursorShape::Block;

    constexpr bool operator==(const VtCursorState&) const = default;
};

// Encode a single Unicode scalar value (UTF-32 codepoint) into UTF-8 and append to `out`.
inline void append_utf8_codepoint(std::string& out, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        cp = 0xFFFDu;
    }
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// Helper for VtBackend implementations to write a 1-column or 2-column cell into
// wh::tui::Screen while properly marking width-2 continuation cells and strictly
// clipping at `clip_x1` so a width-2 glyph at `clip_x1 - 1` never spills into an
// adjacent pane.
inline void screen_put_vt_cell(Screen& dst, int x, int y, int clip_x1,
                               const std::string& utf8, int width,
                               Rgb fg, Rgb bg,
                               bool bold, bool dim, bool italic, bool underline) {
    const int eff_clip_x1 = std::min(clip_x1, dst.width());
    if (x < 0 || y < 0 || x >= eff_clip_x1 || y >= dst.height()) {
        return;
    }

    const bool at_right_edge = (x + 1) >= eff_clip_x1;
    if (width == 2) {
        if (at_right_edge) {
            // Cannot fit a width-2 glyph in 1 remaining column: emit clipped space
            dst.put(x, y, " ", fg, bg, bold, dim, italic, underline);
            return;
        }
        dst.put(x, y, utf8.empty() ? " " : utf8, fg, bg, bold, dim, italic, underline);
        // Ensure (x + 1, y) is marked continuation even if Screen width table differs from VT backend
        if (!dst.at(x + 1, y).is_continuation()) {
            Cell lead = dst.at(x, y);
            lead.attrs |= ATTR_WIDE_LEAD;
            dst.put_cell(x, y, lead);

            Cell cont;
            cont.glyph   = 0u;
            cont.fg      = Cell::pack_rgb(fg);
            cont.bg      = Cell::pack_rgb(bg);
            cont.ul      = 0u;
            cont.attrs   = static_cast<uint16_t>((lead.attrs & (ATTR_BOLD | ATTR_DIM | ATTR_ITALIC | ATTR_UNDERLINE)) |
                                                 ATTR_WIDE_CONT);
            cont.link_id = 0u;
            cont.extra   = 0u;
            dst.put_cell(x + 1, y, cont);
        }
        return;
    }

    // Even when backend reports width == 1, guard right edge against multi-byte wide graphemes
    if (at_right_edge && utf8.size() > 1 && utf8_display_width(utf8) > 1) {
        dst.put(x, y, " ", fg, bg, bold, dim, italic, underline);
        return;
    }
    dst.put(x, y, utf8.empty() ? " " : utf8, fg, bg, bold, dim, italic, underline);
}

// Abstract virtual terminal backend interface.
// Threading model: single-owner (driven by the TUI/PTY event loop).
class VtBackend {
public:
    virtual ~VtBackend() = default;

    // Feed raw PTY output bytes (ANSI/VT sequences and UTF-8 text) into the emulator.
    virtual void feed(std::string_view bytes) = 0;

    // Resize the virtual terminal grid to `cols` x `rows` (clamped to >= 1).
    virtual void resize(int cols, int rows) = 0;

    // Composite the active viewport into `dst` clipped to (dst_x, dst_y, dst_w, dst_h).
    // Cells with terminal default foreground/background resolve to `def_fg`/`def_bg`.
    virtual void render_to(Screen& dst, int dst_x, int dst_y, int dst_w, int dst_h,
                           Rgb def_fg, Rgb def_bg) const = 0;

    // Convenience overload for any Rect-like struct (e.g. wh::tui::Rect) without
    // introducing a header dependency on widgets.hpp.
    template <typename RectLike>
        requires requires(const RectLike& r) { r.x; r.y; r.w; r.h; }
    void render_to(Screen& dst, const RectLike& rect, Rgb def_fg, Rgb def_bg) const {
        render_to(dst, rect.x, rect.y, rect.w, rect.h, def_fg, def_bg);
    }

    // Returns true if visible terminal state changed since the previous call and
    // clears the dirty flag. When DEC 2026 Synchronized Output is active, backends
    // suppress dirty publication until the frame closes (\x1b[?2026l).
    virtual bool consume_dirty() = 0;

    // Drain queued terminal-to-host response bytes (e.g. DSR \x1b[6n -> \x1b[row;colR,
    // DA1 \x1b[c -> \x1b[?...c) that the caller should write back to the PTY master fd.
    virtual std::string drain_pty_responses() = 0;

    // Current cursor position (0-based within active viewport), visibility, and shape.
    virtual VtCursorState cursor_state() const = 0;

    // True while the alternate screen buffer (\x1b[?1049h / \x1b[?47h / \x1b[?1047h) is active.
    virtual bool alt_screen_active() const = 0;

    // Number of scrollback history lines currently stored above the primary viewport.
    virtual size_t scrollback_lines() const = 0;

    // Short immutable identifier of the concrete backend (e.g. "libvterm-0.3.3").
    virtual const char* backend_name() const = 0;

    // Current virtual terminal grid dimensions.
    virtual int cols() const = 0;
    virtual int rows() const = 0;

    // Optional capabilities with safe defaults.
    virtual bool sync_output_active() const { return false; }
    virtual void set_scrollback_offset(size_t /*lines_up*/) {}
    virtual size_t scrollback_offset() const { return 0; }
};

} // namespace wh::tui

namespace wh {
using tui::VtCursorShape;
using tui::VtCursorState;
using tui::VtBackend;
} // namespace wh
