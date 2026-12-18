#pragma once
// Concrete wh::tui::VtBackend implementation backed by libvterm (C99 static library).
// Zero external runtime dependencies beyond libc.
// Features:
//  - Custom zeroing allocator tracking exact live/peak heap bytes per instance
//  - Bounded ring-buffer scrollback via sb_pushline4 / sb_popline / sb_clear
//  - Reflow enabled (vterm_screen_enable_reflow)
//  - Alt-screen, cursor visibility, cursor shape, DSR/DA1 PTY responses
//  - DEC 2026 Synchronized Output gating (\x1b[?2026h ... \x1b[?2026l) in wrapper
//    (stock libvterm 0.3.3 silently ignores unknown DEC private modes in state.c)

#include "tui/vt_backend.hpp"

#include <vterm.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace wh::tui {

class LibVTermBackend final : public VtBackend {
public:
    explicit LibVTermBackend(int cols = 120, int rows = 36, size_t max_scrollback = 5000)
        : cols_(std::max(1, cols))
        , rows_(std::max(1, rows))
        , max_scrollback_(max_scrollback) {
        alloc_funcs_.malloc = &LibVTermBackend::alloc_malloc;
        alloc_funcs_.free   = &LibVTermBackend::alloc_free;

        VTermBuilder builder{};
        builder.rows      = rows_;
        builder.cols      = cols_;
        builder.allocator = &alloc_funcs_;
        builder.allocdata = this;

        vt_ = vterm_build(&builder);
        vterm_set_utf8(vt_, 1);
        vterm_output_set_callback(vt_, &LibVTermBackend::on_output, this);

        screen_ = vterm_obtain_screen(vt_);
        vterm_screen_enable_altscreen(screen_, 1);
        vterm_screen_enable_reflow(screen_, true);
        vterm_screen_set_damage_merge(screen_, VTERM_DAMAGE_SCROLL);

        std::memset(&screen_cbs_, 0, sizeof(screen_cbs_));
        screen_cbs_.damage       = &LibVTermBackend::on_damage;
        screen_cbs_.moverect     = &LibVTermBackend::on_moverect;
        screen_cbs_.movecursor   = &LibVTermBackend::on_movecursor;
        screen_cbs_.settermprop  = &LibVTermBackend::on_settermprop;
        screen_cbs_.resize       = &LibVTermBackend::on_resize;
        screen_cbs_.sb_pushline4 = &LibVTermBackend::on_sb_pushline4;
        screen_cbs_.sb_popline   = &LibVTermBackend::on_sb_popline;
        screen_cbs_.sb_clear     = &LibVTermBackend::on_sb_clear;

        vterm_screen_set_callbacks(screen_, &screen_cbs_, this);
        vterm_screen_callbacks_has_pushline4(screen_);
        vterm_screen_reset(screen_, 1);
        dirty_ = false;
        pending_dirty_ = false;
    }

    ~LibVTermBackend() override {
        if (vt_) {
            vterm_free(vt_);
            vt_ = nullptr;
            screen_ = nullptr;
        }
    }

    LibVTermBackend(const LibVTermBackend&) = delete;
    LibVTermBackend& operator=(const LibVTermBackend&) = delete;

    void feed(std::string_view bytes) override {
        if (bytes.empty()) return;

        // Lightweight streaming detector for DEC 2026 (\x1b[?2026h / \x1b[?2026l),
        // which stock libvterm 0.3.3 ignores without invoking unrecognised_fallbacks.
        // Fast path: if no ESC byte and not mid-sequence, pass straight through.
        if (sync_match_pos_ == 0 && bytes.find('\x1b') == std::string_view::npos) {
            vterm_input_write(vt_, bytes.data(), bytes.size());
            vterm_screen_flush_damage(screen_);
            return;
        }

        static constexpr std::string_view kPrefix = "\x1b[?2026";
        size_t chunk_start = 0;
        for (size_t i = 0; i < bytes.size(); ++i) {
            char ch = bytes[i];
            if (sync_match_pos_ < kPrefix.size()) {
                if (ch == kPrefix[sync_match_pos_]) {
                    ++sync_match_pos_;
                } else {
                    sync_match_pos_ = (ch == '\x1b') ? 1 : 0;
                }
            } else {
                // Matched "\x1b[?2026", check final byte 'h' or 'l'
                if (ch == 'h' || ch == 'l') {
                    // Feed everything up to and including this byte first
                    size_t end_pos = i + 1;
                    if (end_pos > chunk_start) {
                        vterm_input_write(vt_, bytes.data() + chunk_start, end_pos - chunk_start);
                        vterm_screen_flush_damage(screen_);
                        chunk_start = end_pos;
                    }
                    if (ch == 'h') {
                        sync_output_active_ = true;
                    } else {
                        sync_output_active_ = false;
                        if (pending_dirty_) {
                            dirty_ = true;
                            pending_dirty_ = false;
                        }
                    }
                }
                sync_match_pos_ = (ch == '\x1b') ? 1 : 0;
            }
        }
        if (chunk_start < bytes.size()) {
            vterm_input_write(vt_, bytes.data() + chunk_start, bytes.size() - chunk_start);
            vterm_screen_flush_damage(screen_);
        }
    }

    void resize(int cols, int rows) override {
        int nc = std::max(1, cols);
        int nr = std::max(1, rows);
        if (nc == cols_ && nr == rows_) return;
        cols_ = nc;
        rows_ = nr;
        vterm_set_size(vt_, rows_, cols_);
        vterm_screen_flush_damage(screen_);
        mark_dirty();
    }

    void render_to(Screen& dst, int dst_x, int dst_y, int dst_w, int dst_h,
                   Rgb def_fg, Rgb def_bg) const override {
        if (dst_w <= 0 || dst_h <= 0) return;
        const int clip_x1 = std::min(dst.width(), dst_x + dst_w);
        const int clip_y1 = std::min(dst.height(), dst_y + dst_h);
        const int render_rows = std::min(rows_, clip_y1 - dst_y);
        const int render_cols = std::min(cols_, clip_x1 - dst_x);

        const size_t sb_count = alt_screen_ ? 0 : scrollback_.size();
        const size_t view_off = alt_screen_ ? 0 : std::min(scrollback_offset_, sb_count);

        std::string utf8_buf;
        utf8_buf.reserve(24);

        for (int r = 0; r < render_rows; ++r) {
            const int sy = dst_y + r;
            if (sy < 0) continue;

            // Determine whether row `r` comes from scrollback or live screen
            bool from_sb = (!alt_screen_ && static_cast<size_t>(r) < view_off);
            const ScrollbackLine* sb_line = nullptr;
            if (from_sb) {
                size_t sb_idx = sb_count - view_off + static_cast<size_t>(r);
                sb_line = &scrollback_[sb_idx];
            }

            int live_row = r - static_cast<int>(view_off);
            int c = 0;
            while (c < render_cols) {
                VTermScreenCell cell{};
                bool has_cell = false;
                if (from_sb) {
                    if (c < static_cast<int>(sb_line->cells.size())) {
                        cell = sb_line->cells[static_cast<size_t>(c)];
                        has_cell = true;
                    }
                } else if (live_row >= 0 && live_row < rows_) {
                    VTermPos pos{live_row, c};
                    has_cell = (vterm_screen_get_cell(screen_, pos, &cell) != 0);
                }

                if (!has_cell) {
                    dst.put(dst_x + c, sy, " ", def_fg, def_bg);
                    ++c;
                    continue;
                }

                // Skip continuation placeholder (0xFFFFFFFF) if encountered
                if (cell.chars[0] == static_cast<uint32_t>(-1)) {
                    ++c;
                    continue;
                }

                Rgb fg = resolve_color(cell.fg, def_fg, def_bg, true);
                Rgb bg = resolve_color(cell.bg, def_fg, def_bg, false);
                if (cell.attrs.reverse) {
                    std::swap(fg, bg);
                }

                utf8_buf.clear();
                if (cell.chars[0] == 0) {
                    utf8_buf.push_back(' ');
                } else {
                    for (int k = 0; k < VTERM_MAX_CHARS_PER_CELL && cell.chars[k] != 0; ++k) {
                        append_utf8_codepoint(utf8_buf, cell.chars[k]);
                    }
                }

                int w = (cell.width == 2) ? 2 : 1;
                screen_put_vt_cell(dst, dst_x + c, sy, clip_x1, utf8_buf, w,
                                   fg, bg,
                                   cell.attrs.bold != 0,
                                   false, // libvterm 0.3.3 does not expose SGR 2 dim/faint
                                   cell.attrs.italic != 0,
                                   cell.attrs.underline != 0);
                c += w;
            }
            // Pad remaining columns in dst rect if terminal is narrower than dst_w
            for (int pad = render_cols; pad < (clip_x1 - dst_x); ++pad) {
                dst.put(dst_x + pad, sy, " ", def_fg, def_bg);
            }
        }
        // Pad remaining rows in dst rect if terminal is shorter than dst_h
        for (int r = render_rows; r < (clip_y1 - dst_y); ++r) {
            const int sy = dst_y + r;
            if (sy < 0) continue;
            for (int c = 0; c < (clip_x1 - dst_x); ++c) {
                dst.put(dst_x + c, sy, " ", def_fg, def_bg);
            }
        }
    }

    bool consume_dirty() override {
        if (sync_output_active_) {
            return false;
        }
        bool d = dirty_;
        dirty_ = false;
        return d;
    }

    std::string drain_pty_responses() override {
        std::string out;
        out.swap(pty_responses_);
        return out;
    }

    VtCursorState cursor_state() const override { return cursor_; }
    bool alt_screen_active() const override { return alt_screen_; }
    size_t scrollback_lines() const override { return scrollback_.size(); }
    const char* backend_name() const override { return "libvterm-0.3.3"; }
    int cols() const override { return cols_; }
    int rows() const override { return rows_; }
    bool sync_output_active() const override { return sync_output_active_; }

    void set_scrollback_offset(size_t lines_up) override {
        scrollback_offset_ = std::min(lines_up, scrollback_.size());
    }
    size_t scrollback_offset() const override { return scrollback_offset_; }

    // Memory telemetry (exact bytes allocated by libvterm + scrollback ring buffer)
    size_t libvterm_live_bytes() const { return alloc_live_bytes_; }
    size_t libvterm_peak_bytes() const { return alloc_peak_bytes_; }
    size_t scrollback_bytes() const {
        size_t total = scrollback_.size() * sizeof(ScrollbackLine);
        for (const auto& line : scrollback_) {
            total += line.cells.capacity() * sizeof(VTermScreenCell);
        }
        return total;
    }
    size_t total_estimated_bytes() const {
        return sizeof(*this) + alloc_live_bytes_ + scrollback_bytes() + pty_responses_.capacity();
    }

private:
    struct ScrollbackLine {
        std::vector<VTermScreenCell> cells;
        bool continuation = false;
    };

    struct alignas(std::max_align_t) AllocHeader {
        size_t size;
    };

    static void* alloc_malloc(size_t size, void* allocdata) {
        auto* self = static_cast<LibVTermBackend*>(allocdata);
        const size_t total = sizeof(AllocHeader) + size;
        void* raw = std::calloc(1, total);
        if (!raw) return nullptr;
        auto* hdr = static_cast<AllocHeader*>(raw);
        hdr->size = size;
        if (self) {
            self->alloc_live_bytes_ += size;
            if (self->alloc_live_bytes_ > self->alloc_peak_bytes_) {
                self->alloc_peak_bytes_ = self->alloc_live_bytes_;
            }
        }
        return static_cast<char*>(raw) + sizeof(AllocHeader);
    }

    static void alloc_free(void* ptr, void* allocdata) {
        if (!ptr) return;
        auto* self = static_cast<LibVTermBackend*>(allocdata);
        void* raw = static_cast<char*>(ptr) - sizeof(AllocHeader);
        auto* hdr = static_cast<AllocHeader*>(raw);
        if (self && self->alloc_live_bytes_ >= hdr->size) {
            self->alloc_live_bytes_ -= hdr->size;
        }
        std::free(raw);
    }

    void mark_dirty() {
        if (sync_output_active_) {
            pending_dirty_ = true;
        } else {
            dirty_ = true;
        }
    }

    Rgb resolve_color(VTermColor col, Rgb def_fg, Rgb def_bg, bool is_fg) const {
        if (VTERM_COLOR_IS_DEFAULT_FG(&col)) return def_fg;
        if (VTERM_COLOR_IS_DEFAULT_BG(&col)) return def_bg;
        if (VTERM_COLOR_IS_INDEXED(&col)) {
            vterm_screen_convert_color_to_rgb(screen_, &col);
        }
        if (VTERM_COLOR_IS_RGB(&col)) {
            return Rgb{col.rgb.red, col.rgb.green, col.rgb.blue};
        }
        return is_fg ? def_fg : def_bg;
    }

    static void on_output(const char* s, size_t len, void* user) {
        auto* self = static_cast<LibVTermBackend*>(user);
        self->pty_responses_.append(s, len);
    }

    static int on_damage(VTermRect /*rect*/, void* user) {
        static_cast<LibVTermBackend*>(user)->mark_dirty();
        return 1;
    }

    static int on_moverect(VTermRect /*dest*/, VTermRect /*src*/, void* user) {
        static_cast<LibVTermBackend*>(user)->mark_dirty();
        return 1;
    }

    static int on_movecursor(VTermPos pos, VTermPos /*oldpos*/, int visible, void* user) {
        auto* self = static_cast<LibVTermBackend*>(user);
        self->cursor_.x = pos.col;
        self->cursor_.y = pos.row;
        self->cursor_.visible = (visible != 0);
        self->mark_dirty();
        return 1;
    }

    static int on_settermprop(VTermProp prop, VTermValue* val, void* user) {
        auto* self = static_cast<LibVTermBackend*>(user);
        switch (prop) {
            case VTERM_PROP_CURSORVISIBLE:
                self->cursor_.visible = (val->boolean != 0);
                self->mark_dirty();
                break;
            case VTERM_PROP_ALTSCREEN:
                self->alt_screen_ = (val->boolean != 0);
                if (self->alt_screen_) {
                    self->scrollback_offset_ = 0;
                }
                self->mark_dirty();
                break;
            case VTERM_PROP_CURSORSHAPE:
                switch (val->number) {
                    case VTERM_PROP_CURSORSHAPE_UNDERLINE:
                        self->cursor_.shape = VtCursorShape::Underline;
                        break;
                    case VTERM_PROP_CURSORSHAPE_BAR_LEFT:
                        self->cursor_.shape = VtCursorShape::Bar;
                        break;
                    case VTERM_PROP_CURSORSHAPE_BLOCK:
                    default:
                        self->cursor_.shape = VtCursorShape::Block;
                        break;
                }
                self->mark_dirty();
                break;
            default:
                break;
        }
        return 1;
    }

    static int on_resize(int rows, int cols, void* user) {
        auto* self = static_cast<LibVTermBackend*>(user);
        self->rows_ = rows;
        self->cols_ = cols;
        self->mark_dirty();
        return 1;
    }

    static int on_sb_pushline4(int cols, const VTermScreenCell* cells, bool continuation, void* user) {
        auto* self = static_cast<LibVTermBackend*>(user);
        if (self->max_scrollback_ == 0) return 0;
        if (self->scrollback_.size() >= self->max_scrollback_) {
            self->scrollback_.pop_front();
        }
        ScrollbackLine line;
        line.continuation = continuation;
        line.cells.assign(cells, cells + cols);
        self->scrollback_.push_back(std::move(line));
        return 1;
    }

    static int on_sb_popline(int cols, VTermScreenCell* cells, void* user) {
        auto* self = static_cast<LibVTermBackend*>(user);
        if (self->scrollback_.empty()) return 0;
        const ScrollbackLine& back = self->scrollback_.back();
        const int copy_n = std::min(cols, static_cast<int>(back.cells.size()));
        for (int i = 0; i < copy_n; ++i) {
            cells[i] = back.cells[static_cast<size_t>(i)];
        }
        for (int i = copy_n; i < cols; ++i) {
            std::memset(&cells[i], 0, sizeof(VTermScreenCell));
            cells[i].width = 1;
            cells[i].fg.type = VTERM_COLOR_DEFAULT_FG;
            cells[i].bg.type = VTERM_COLOR_DEFAULT_BG;
        }
        self->scrollback_.pop_back();
        if (self->scrollback_offset_ > self->scrollback_.size()) {
            self->scrollback_offset_ = self->scrollback_.size();
        }
        return 1;
    }

    static int on_sb_clear(void* user) {
        auto* self = static_cast<LibVTermBackend*>(user);
        self->scrollback_.clear();
        self->scrollback_offset_ = 0;
        return 1;
    }

    int                     cols_               = 120;
    int                     rows_               = 36;
    size_t                  max_scrollback_     = 5000;
    size_t                  scrollback_offset_  = 0;
    size_t                  alloc_live_bytes_   = 0;
    size_t                  alloc_peak_bytes_   = 0;
    VTermAllocatorFunctions alloc_funcs_{};
    VTermScreenCallbacks    screen_cbs_{};
    VTerm*                  vt_                 = nullptr;
    VTermScreen*            screen_             = nullptr;
    VtCursorState           cursor_{};
    bool                    alt_screen_         = false;
    bool                    dirty_              = false;
    bool                    pending_dirty_      = false;
    bool                    sync_output_active_ = false;
    size_t                  sync_match_pos_     = 0;
    std::string             pty_responses_;
    std::deque<ScrollbackLine> scrollback_;
};

} // namespace wh::tui
