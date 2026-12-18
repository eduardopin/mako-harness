// Production static neovim/libvterm 0.3.3 VtBackend implementation for MAKO Harness v4.

#include "tui/libvterm_backend.hpp"

#include <vterm.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wh::tui {

namespace {

inline bool is_trimmable_blank_cell(const VTermScreenCell& cell) noexcept {
    // Preserve wide-char continuation markers and non-blank glyphs
    if (cell.width != 1) return false;
    if (cell.chars[0] != 0 && !(cell.chars[0] == ' ' && cell.chars[1] == 0)) {
        return false;
    }
    // Preserve cells with non-default background colors or visible space attributes
    if (!VTERM_COLOR_IS_DEFAULT_BG(&cell.bg)) return false;
    if (cell.attrs.reverse || cell.attrs.underline || cell.attrs.strike) return false;
    return true;
}

inline uint16_t map_vterm_attrs(const VTermScreenCellAttrs& a, uint32_t& out_ul) noexcept {
    uint16_t attrs = ATTR_NONE;
    if (a.bold)   attrs |= ATTR_BOLD;
    if (a.dim)    attrs |= ATTR_DIM;
    if (a.italic) attrs |= ATTR_ITALIC;
    if (a.blink)  attrs |= ATTR_BLINK;
    if (a.strike) attrs |= ATTR_STRIKE;

    out_ul = 0u;
    switch (a.underline) {
        case VTERM_UNDERLINE_SINGLE:
            attrs |= ATTR_UNDERLINE;
            out_ul = Cell::pack_ul(UL_SINGLE);
            break;
        case VTERM_UNDERLINE_DOUBLE:
            attrs |= ATTR_UNDERLINE;
            out_ul = Cell::pack_ul(UL_DOUBLE);
            break;
        case VTERM_UNDERLINE_CURLY:
            attrs |= ATTR_UNDERCURL;
            out_ul = Cell::pack_ul(UL_CURLY);
            break;
        default:
            break;
    }
    return attrs;
}

} // namespace

struct LibVTermBackend::Impl {
    struct ScrollbackLine {
        std::vector<VTermScreenCell> cells;
        int  original_cols = 0;
        bool continuation  = false;
    };

    struct alignas(std::max_align_t) AllocHeader {
        size_t size;
    };

    int                     cols               = 120;
    int                     rows               = 36;
    size_t                  max_scrollback     = 2000;
    size_t                  scrollback_offset  = 0;
    size_t                  alloc_live_bytes   = 0;
    size_t                  alloc_peak_bytes   = 0;
    VTermAllocatorFunctions alloc_funcs{};
    VTermScreenCallbacks    screen_cbs{};
    VTerm*                  vt                 = nullptr;
    VTermScreen*            screen             = nullptr;
    VtCursorState           cursor{};
    bool                    alt_screen         = false;
    bool                    dirty              = false;
    bool                    pending_dirty      = false;
    bool                    sync_output_active = false;
    size_t                  sync_match_pos     = 0;
    std::string             pty_responses;
    std::deque<ScrollbackLine> scrollback;

    Impl(int c, int r, size_t max_sb)
        : cols(std::clamp(c, 1, 1000))
        , rows(std::clamp(r, 1, 500))
        , max_scrollback(max_sb) {
        alloc_funcs.malloc = &Impl::alloc_malloc;
        alloc_funcs.free   = &Impl::alloc_free;

        VTermBuilder builder{};
        builder.rows      = rows;
        builder.cols      = cols;
        builder.allocator = &alloc_funcs;
        builder.allocdata = this;

        vt = vterm_build(&builder);
        vterm_set_utf8(vt, 1);
        vterm_output_set_callback(vt, &Impl::on_output, this);

        screen = vterm_obtain_screen(vt);
        vterm_screen_enable_altscreen(screen, 1);
        vterm_screen_enable_reflow(screen, true);
        vterm_screen_set_damage_merge(screen, VTERM_DAMAGE_SCROLL);

        std::memset(&screen_cbs, 0, sizeof(screen_cbs));
        screen_cbs.damage       = &Impl::on_damage;
        screen_cbs.moverect     = &Impl::on_moverect;
        screen_cbs.movecursor   = &Impl::on_movecursor;
        screen_cbs.settermprop  = &Impl::on_settermprop;
        screen_cbs.resize       = &Impl::on_resize;
        screen_cbs.sb_pushline4 = &Impl::on_sb_pushline4;
        screen_cbs.sb_popline   = &Impl::on_sb_popline;
        screen_cbs.sb_clear     = &Impl::on_sb_clear;

        vterm_screen_set_callbacks(screen, &screen_cbs, this);
        vterm_screen_callbacks_has_pushline4(screen);
        vterm_screen_reset(screen, 1);
        dirty = false;
        pending_dirty = false;
    }

    ~Impl() {
        if (vt) {
            vterm_free(vt);
            vt = nullptr;
            screen = nullptr;
        }
    }

    void mark_dirty() noexcept {
        if (sync_output_active) {
            pending_dirty = true;
        } else {
            dirty = true;
        }
    }

    Rgb resolve_color(VTermColor col, Rgb def_fg, Rgb def_bg, bool is_fg) const noexcept {
        if (VTERM_COLOR_IS_DEFAULT_FG(&col)) return def_fg;
        if (VTERM_COLOR_IS_DEFAULT_BG(&col)) return def_bg;
        if (VTERM_COLOR_IS_INDEXED(&col)) {
            vterm_screen_convert_color_to_rgb(screen, &col);
        }
        if (VTERM_COLOR_IS_RGB(&col)) {
            return Rgb{col.rgb.red, col.rgb.green, col.rgb.blue};
        }
        return is_fg ? def_fg : def_bg;
    }

    static void* alloc_malloc(size_t size, void* allocdata) {
        auto* self = static_cast<Impl*>(allocdata);
        const size_t total = sizeof(AllocHeader) + size;
        void* raw = std::calloc(1, total);
        if (!raw) return nullptr;
        auto* hdr = static_cast<AllocHeader*>(raw);
        hdr->size = size;
        if (self) {
            self->alloc_live_bytes += size;
            if (self->alloc_live_bytes > self->alloc_peak_bytes) {
                self->alloc_peak_bytes = self->alloc_live_bytes;
            }
        }
        return static_cast<char*>(raw) + sizeof(AllocHeader);
    }

    static void alloc_free(void* ptr, void* allocdata) {
        if (!ptr) return;
        auto* self = static_cast<Impl*>(allocdata);
        void* raw = static_cast<char*>(ptr) - sizeof(AllocHeader);
        auto* hdr = static_cast<AllocHeader*>(raw);
        if (self && self->alloc_live_bytes >= hdr->size) {
            self->alloc_live_bytes -= hdr->size;
        }
        std::free(raw);
    }

    static void on_output(const char* s, size_t len, void* user) {
        auto* self = static_cast<Impl*>(user);
        self->pty_responses.append(s, len);
    }

    static int on_damage(VTermRect /*rect*/, void* user) {
        static_cast<Impl*>(user)->mark_dirty();
        return 1;
    }

    static int on_moverect(VTermRect /*dest*/, VTermRect /*src*/, void* user) {
        static_cast<Impl*>(user)->mark_dirty();
        return 1;
    }

    static int on_movecursor(VTermPos pos, VTermPos /*oldpos*/, int visible, void* user) {
        auto* self = static_cast<Impl*>(user);
        self->cursor.x = pos.col;
        self->cursor.y = pos.row;
        self->cursor.visible = (visible != 0);
        self->mark_dirty();
        return 1;
    }

    static int on_settermprop(VTermProp prop, VTermValue* val, void* user) {
        auto* self = static_cast<Impl*>(user);
        switch (prop) {
            case VTERM_PROP_CURSORVISIBLE:
                self->cursor.visible = (val->boolean != 0);
                self->mark_dirty();
                break;
            case VTERM_PROP_ALTSCREEN:
                self->alt_screen = (val->boolean != 0);
                if (self->alt_screen) {
                    self->scrollback_offset = 0;
                }
                self->mark_dirty();
                break;
            case VTERM_PROP_CURSORSHAPE:
                switch (val->number) {
                    case VTERM_PROP_CURSORSHAPE_UNDERLINE:
                        self->cursor.shape = VtCursorShape::Underline;
                        break;
                    case VTERM_PROP_CURSORSHAPE_BAR_LEFT:
                        self->cursor.shape = VtCursorShape::Bar;
                        break;
                    case VTERM_PROP_CURSORSHAPE_BLOCK:
                    default:
                        self->cursor.shape = VtCursorShape::Block;
                        break;
                }
                self->mark_dirty();
                break;
            default:
                break;
        }
        return 1;
    }

    static int on_resize(int new_rows, int new_cols, void* user) {
        auto* self = static_cast<Impl*>(user);
        self->rows = new_rows;
        self->cols = new_cols;
        self->mark_dirty();
        return 1;
    }

    static int on_sb_pushline4(int cols, const VTermScreenCell* cells, bool continuation, void* user) {
        auto* self = static_cast<Impl*>(user);
        if (self->max_scrollback == 0) return 0;
        if (self->scrollback.size() >= self->max_scrollback) {
            self->scrollback.pop_front();
        }

        // Trim trailing default-blank cells to cut scrollback RAM by ~3-4x without semantic loss.
        int effective_cols = cols;
        while (effective_cols > 0 && is_trimmable_blank_cell(cells[effective_cols - 1])) {
            --effective_cols;
        }

        ScrollbackLine line;
        line.original_cols = cols;
        line.continuation = continuation;
        if (effective_cols > 0) {
            line.cells.reserve(static_cast<size_t>(effective_cols));
            line.cells.assign(cells, cells + effective_cols);
        }
        self->scrollback.push_back(std::move(line));
        return 1;
    }

    static int on_sb_popline(int cols, VTermScreenCell* cells, void* user) {
        auto* self = static_cast<Impl*>(user);
        if (self->scrollback.empty()) return 0;

        const ScrollbackLine& back = self->scrollback.back();
        const int copy_n = std::min(cols, static_cast<int>(back.cells.size()));
        for (int i = 0; i < copy_n; ++i) {
            cells[i] = back.cells[static_cast<size_t>(i)];
        }
        // Re-inflate trimmed trailing default blank cells cleanly.
        for (int i = copy_n; i < cols; ++i) {
            std::memset(&cells[i], 0, sizeof(VTermScreenCell));
            cells[i].width = 1;
            cells[i].fg.type = VTERM_COLOR_DEFAULT_FG;
            cells[i].bg.type = VTERM_COLOR_DEFAULT_BG;
        }
        self->scrollback.pop_back();
        if (self->scrollback_offset > self->scrollback.size()) {
            self->scrollback_offset = self->scrollback.size();
        }
        return 1;
    }

    static int on_sb_clear(void* user) {
        auto* self = static_cast<Impl*>(user);
        self->scrollback.clear();
        self->scrollback_offset = 0;
        return 1;
    }
};

LibVTermBackend::LibVTermBackend(int cols, int rows, size_t max_scrollback)
    : impl_(std::make_unique<Impl>(cols, rows, max_scrollback)) {}

LibVTermBackend::~LibVTermBackend() = default;

void LibVTermBackend::feed(std::string_view bytes) {
    if (bytes.empty()) return;

    // Fast path: no ESC byte and not mid-DEC-2026 sequence.
    if (impl_->sync_match_pos == 0 && bytes.find('\x1b') == std::string_view::npos) {
        vterm_input_write(impl_->vt, bytes.data(), bytes.size());
        vterm_screen_flush_damage(impl_->screen);
        return;
    }

    // Streaming detector for DEC 2026 Synchronized Output (\x1b[?2026h / \x1b[?2026l),
    // handling arbitrarily split chunk boundaries.
    static constexpr std::string_view kPrefix = "\x1b[?2026";
    size_t chunk_start = 0;
    for (size_t i = 0; i < bytes.size(); ++i) {
        const char ch = bytes[i];
        if (impl_->sync_match_pos < kPrefix.size()) {
            if (ch == kPrefix[impl_->sync_match_pos]) {
                ++impl_->sync_match_pos;
            } else {
                impl_->sync_match_pos = (ch == '\x1b') ? 1 : 0;
            }
        } else {
            if (ch == 'h' || ch == 'l') {
                const size_t end_pos = i + 1;
                if (end_pos > chunk_start) {
                    vterm_input_write(impl_->vt, bytes.data() + chunk_start, end_pos - chunk_start);
                    vterm_screen_flush_damage(impl_->screen);
                    chunk_start = end_pos;
                }
                if (ch == 'h') {
                    impl_->sync_output_active = true;
                } else {
                    impl_->sync_output_active = false;
                    if (impl_->pending_dirty) {
                        impl_->dirty = true;
                        impl_->pending_dirty = false;
                    }
                }
            }
            impl_->sync_match_pos = (ch == '\x1b') ? 1 : 0;
        }
    }
    if (chunk_start < bytes.size()) {
        vterm_input_write(impl_->vt, bytes.data() + chunk_start, bytes.size() - chunk_start);
        vterm_screen_flush_damage(impl_->screen);
    }
}

void LibVTermBackend::resize(int cols, int rows) {
    const int nc = std::clamp(cols, 1, 1000);
    const int nr = std::clamp(rows, 1, 500);
    if (nc == impl_->cols && nr == impl_->rows) return;
    impl_->cols = nc;
    impl_->rows = nr;
    vterm_set_size(impl_->vt, impl_->rows, impl_->cols);
    vterm_screen_flush_damage(impl_->screen);
    impl_->mark_dirty();
}

void LibVTermBackend::render_to(Screen& dst, int dst_x, int dst_y, int dst_w, int dst_h,
                                Rgb def_fg, Rgb def_bg) const {
    if (dst_w <= 0 || dst_h <= 0) return;

    const int clip_x0 = std::max(0, dst_x);
    const int clip_y0 = std::max(0, dst_y);
    const int clip_x1 = std::min(dst.width(), dst_x + dst_w);
    const int clip_y1 = std::min(dst.height(), dst_y + dst_h);
    if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1) return;

    const int render_rows = std::min(impl_->rows, clip_y1 - dst_y);
    const int render_cols = std::min(impl_->cols, clip_x1 - dst_x);

    const size_t sb_count = impl_->alt_screen ? 0 : impl_->scrollback.size();
    const size_t view_off = impl_->alt_screen ? 0 : std::min(impl_->scrollback_offset, sb_count);

    std::string utf8_buf;
    utf8_buf.reserve(24);

    for (int r = 0; r < render_rows; ++r) {
        const int sy = dst_y + r;
        if (sy < clip_y0 || sy >= clip_y1) continue;

        const bool from_sb = (!impl_->alt_screen && static_cast<size_t>(r) < view_off);
        const Impl::ScrollbackLine* sb_line = nullptr;
        if (from_sb) {
            const size_t sb_idx = sb_count - view_off + static_cast<size_t>(r);
            sb_line = &impl_->scrollback[sb_idx];
        }

        const int live_row = r - static_cast<int>(view_off);
        int c = 0;
        while (c < render_cols) {
            const int sx = dst_x + c;
            if (sx < clip_x0) {
                ++c;
                continue;
            }

            VTermScreenCell cell{};
            bool has_cell = false;
            if (from_sb) {
                if (c < static_cast<int>(sb_line->cells.size())) {
                    cell = sb_line->cells[static_cast<size_t>(c)];
                    has_cell = true;
                }
            } else if (live_row >= 0 && live_row < impl_->rows) {
                VTermPos pos{live_row, c};
                has_cell = (vterm_screen_get_cell(impl_->screen, pos, &cell) != 0);
            }

            if (!has_cell) {
                dst.put_codepoint(sx, sy, 0x20u, def_fg, def_bg, ATTR_NONE, 0u, 0u);
                ++c;
                continue;
            }

            // Skip continuation placeholder (0xFFFFFFFF) if encountered
            if (cell.chars[0] == static_cast<uint32_t>(-1)) {
                ++c;
                continue;
            }

            Rgb fg = impl_->resolve_color(cell.fg, def_fg, def_bg, true);
            Rgb bg = impl_->resolve_color(cell.bg, def_fg, def_bg, false);
            if (cell.attrs.reverse) {
                std::swap(fg, bg);
            }

            uint32_t ul = 0u;
            const uint16_t attrs = map_vterm_attrs(cell.attrs, ul);
            const int w = (cell.width == 2) ? 2 : 1;

            // Clip protection: never allow a wide char at the right boundary of a sub-rect
            // to write a continuation cell outside clip_x1.
            if (w == 2 && (sx + 1) >= clip_x1) {
                dst.put_codepoint(sx, sy, 0x20u, fg, bg, attrs, ul, 0u);
                c += 1;
                continue;
            }

            if (cell.attrs.conceal || cell.chars[0] == 0) {
                dst.put_codepoint(sx, sy, 0x20u, fg, bg, attrs, ul, 0u);
                c += 1;
                continue;
            }

            // F1B Zero-Allocation Fast Path: single Unicode codepoint -> Screen::put_codepoint()
            if (cell.chars[1] == 0) {
                dst.put_codepoint(sx, sy, cell.chars[0], fg, bg, attrs, ul, 0u);
                c += w;
                continue;
            }

            // Multi-codepoint cluster (combining marks / diacritics): intern via Screen::put()
            utf8_buf.clear();
            for (int k = 0; k < VTERM_MAX_CHARS_PER_CELL && cell.chars[k] != 0; ++k) {
                append_utf8_codepoint(utf8_buf, cell.chars[k]);
            }
            dst.put(sx, sy, utf8_buf, fg, bg,
                    cell.attrs.bold != 0,
                    cell.attrs.dim != 0,
                    cell.attrs.italic != 0,
                    cell.attrs.underline != 0);
            c += w;
        }

        // Pad remaining columns in dst rect if terminal is narrower than dst_w
        for (int pad = render_cols; pad < (clip_x1 - dst_x); ++pad) {
            const int sx = dst_x + pad;
            if (sx >= clip_x0 && sx < clip_x1) {
                dst.put_codepoint(sx, sy, 0x20u, def_fg, def_bg, ATTR_NONE, 0u, 0u);
            }
        }
    }

    // Pad remaining rows in dst rect if terminal is shorter than dst_h
    for (int r = render_rows; r < (clip_y1 - dst_y); ++r) {
        const int sy = dst_y + r;
        if (sy < clip_y0 || sy >= clip_y1) continue;
        for (int sx = clip_x0; sx < clip_x1; ++sx) {
            dst.put_codepoint(sx, sy, 0x20u, def_fg, def_bg, ATTR_NONE, 0u, 0u);
        }
    }
}

bool LibVTermBackend::consume_dirty() {
    if (impl_->sync_output_active) {
        return false;
    }
    const bool d = impl_->dirty;
    impl_->dirty = false;
    return d;
}

std::string LibVTermBackend::drain_pty_responses() {
    std::string out;
    out.swap(impl_->pty_responses);
    return out;
}

VtCursorState LibVTermBackend::cursor_state() const {
    return impl_->cursor;
}

bool LibVTermBackend::alt_screen_active() const {
    return impl_->alt_screen;
}

size_t LibVTermBackend::scrollback_lines() const {
    return impl_->scrollback.size();
}

const char* LibVTermBackend::backend_name() const {
    return "libvterm-0.3.3-mako";
}

int LibVTermBackend::cols() const {
    return impl_->cols;
}

int LibVTermBackend::rows() const {
    return impl_->rows;
}

bool LibVTermBackend::sync_output_active() const {
    return impl_->sync_output_active;
}

void LibVTermBackend::set_scrollback_offset(size_t lines_up) {
    impl_->scrollback_offset = std::min(lines_up, impl_->scrollback.size());
}

size_t LibVTermBackend::scrollback_offset() const {
    return impl_->scrollback_offset;
}

size_t LibVTermBackend::libvterm_live_bytes() const {
    return impl_->alloc_live_bytes;
}

size_t LibVTermBackend::libvterm_peak_bytes() const {
    return impl_->alloc_peak_bytes;
}

size_t LibVTermBackend::scrollback_bytes() const {
    size_t total = impl_->scrollback.size() * sizeof(Impl::ScrollbackLine);
    for (const auto& line : impl_->scrollback) {
        total += line.cells.capacity() * sizeof(VTermScreenCell);
    }
    return total;
}

size_t LibVTermBackend::scrollback_untrimmed_bytes() const {
    size_t total = impl_->scrollback.size() * sizeof(Impl::ScrollbackLine);
    for (const auto& line : impl_->scrollback) {
        total += static_cast<size_t>(std::max(0, line.original_cols)) * sizeof(VTermScreenCell);
    }
    return total;
}

size_t LibVTermBackend::scrollback_stored_cells() const {
    size_t total = 0;
    for (const auto& line : impl_->scrollback) {
        total += line.cells.size();
    }
    return total;
}

size_t LibVTermBackend::total_estimated_bytes() const {
    return sizeof(*this) + sizeof(Impl) + impl_->alloc_live_bytes +
           scrollback_bytes() + impl_->pty_responses.capacity();
}

std::unique_ptr<VtBackend> create_default_vt_backend(int cols, int rows, size_t max_scrollback) {
    return std::make_unique<LibVTermBackend>(cols, rows, max_scrollback);
}

} // namespace wh::tui
