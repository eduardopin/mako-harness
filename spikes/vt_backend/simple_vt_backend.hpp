#pragma once
// Compact zero-dependency C++20 reference VT100/CSI VtBackend implementation.
// Serves two purposes in the F1C spike:
//  1. Zero-download unit test & fallback baseline so spikes/vt_backend/bench_vt.cpp
//     always compiles and passes without external archives.
//  2. Apples-to-apples baseline comparator for throughput, render_to() latency,
//     RAM/pane, and static binary size delta vs libvterm.a.
//
// Intentional scope limits (documented in scorecard):
//  - Handles core CSI/SGR/OSC/DEC modes (1049, 25, 2026, DECSCUSR, DSR 6n, DA1),
//    UTF-8 wide CJK/emoji, combining marks, and basic ZWJ clustering.
//  - Does NOT implement full VT220/xterm scroll-region (DECSTBM), DCS/APC, or
//    full text reflow on resize (crops/preserves rows).

#include "tui/vt_backend.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace wh::tui {

class SimpleVtBackend final : public VtBackend {
public:
    explicit SimpleVtBackend(int cols = 120, int rows = 36, size_t max_scrollback = 5000)
        : cols_(std::max(1, cols))
        , rows_(std::max(1, rows))
        , max_scrollback_(max_scrollback) {
        primary_.assign(static_cast<size_t>(rows_), Row(static_cast<size_t>(cols_)));
        alt_.assign(static_cast<size_t>(rows_), Row(static_cast<size_t>(cols_)));
    }

    void feed(std::string_view bytes) override {
        for (unsigned char b : bytes) {
            process_byte(b);
        }
    }

    void resize(int cols, int rows) override {
        int nc = std::max(1, cols);
        int nr = std::max(1, rows);
        if (nc == cols_ && nr == rows_) return;

        auto resize_grid = [&](std::vector<Row>& grid, bool push_sb) {
            if (push_sb && nr < rows_) {
                int overflow = rows_ - nr;
                int push_n = std::min(overflow, std::max(0, cursor_.y - nr + 1));
                for (int i = 0; i < push_n; ++i) {
                    push_scrollback(grid[static_cast<size_t>(i)]);
                }
                if (push_n > 0) {
                    grid.erase(grid.begin(), grid.begin() + push_n);
                    cursor_.y = std::max(0, cursor_.y - push_n);
                }
            } else if (push_sb && nr > rows_) {
                int pull_n = std::min(nr - rows_, static_cast<int>(scrollback_.size()));
                for (int i = 0; i < pull_n; ++i) {
                    Row r = std::move(scrollback_.back());
                    scrollback_.pop_back();
                    r.resize(static_cast<size_t>(nc));
                    grid.insert(grid.begin(), std::move(r));
                    cursor_.y++;
                }
            }
            grid.resize(static_cast<size_t>(nr));
            for (auto& row : grid) {
                row.resize(static_cast<size_t>(nc));
            }
        };

        resize_grid(primary_, !alt_screen_);
        resize_grid(alt_, false);
        cols_ = nc;
        rows_ = nr;
        cursor_.x = std::clamp(cursor_.x, 0, cols_ - 1);
        cursor_.y = std::clamp(cursor_.y, 0, rows_ - 1);
        pending_wrap_ = false;
        mark_dirty();
    }

    void render_to(Screen& dst, int dst_x, int dst_y, int dst_w, int dst_h,
                   Rgb def_fg, Rgb def_bg) const override {
        if (dst_w <= 0 || dst_h <= 0) return;
        const int clip_x1 = std::min(dst.width(), dst_x + dst_w);
        const int clip_y1 = std::min(dst.height(), dst_y + dst_h);
        const int render_rows = std::min(rows_, clip_y1 - dst_y);
        const int render_cols = std::min(cols_, clip_x1 - dst_x);

        const auto& grid = alt_screen_ ? alt_ : primary_;
        const size_t sb_count = alt_screen_ ? 0 : scrollback_.size();
        const size_t view_off = alt_screen_ ? 0 : std::min(scrollback_offset_, sb_count);

        for (int r = 0; r < render_rows; ++r) {
            const int sy = dst_y + r;
            if (sy < 0) continue;

            const Row* row_ptr = nullptr;
            if (!alt_screen_ && static_cast<size_t>(r) < view_off) {
                row_ptr = &scrollback_[sb_count - view_off + static_cast<size_t>(r)];
            } else {
                int lr = r - static_cast<int>(view_off);
                if (lr >= 0 && lr < static_cast<int>(grid.size())) {
                    row_ptr = &grid[static_cast<size_t>(lr)];
                }
            }

            int c = 0;
            while (c < render_cols) {
                if (!row_ptr || c >= static_cast<int>(row_ptr->size())) {
                    dst.put(dst_x + c, sy, " ", def_fg, def_bg);
                    ++c;
                    continue;
                }
                const VtCell& cell = (*row_ptr)[static_cast<size_t>(c)];
                if (cell.continuation) {
                    ++c;
                    continue;
                }
                Rgb fg = cell.has_fg ? cell.fg : def_fg;
                Rgb bg = cell.has_bg ? cell.bg : def_bg;
                if (cell.reverse) {
                    std::swap(fg, bg);
                }
                int w = (cell.width == 2) ? 2 : 1;
                screen_put_vt_cell(dst, dst_x + c, sy, clip_x1, cell.utf8, w,
                                   fg, bg, cell.bold, cell.dim, cell.italic, cell.underline);
                c += w;
            }
            for (int pad = render_cols; pad < (clip_x1 - dst_x); ++pad) {
                dst.put(dst_x + pad, sy, " ", def_fg, def_bg);
            }
        }
        for (int r = render_rows; r < (clip_y1 - dst_y); ++r) {
            const int sy = dst_y + r;
            if (sy < 0) continue;
            for (int c = 0; c < (clip_x1 - dst_x); ++c) {
                dst.put(dst_x + c, sy, " ", def_fg, def_bg);
            }
        }
    }

    bool consume_dirty() override {
        if (sync_output_active_) return false;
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
    const char* backend_name() const override { return "simple-vt-ref"; }
    int cols() const override { return cols_; }
    int rows() const override { return rows_; }
    bool sync_output_active() const override { return sync_output_active_; }

    void set_scrollback_offset(size_t lines_up) override {
        scrollback_offset_ = std::min(lines_up, scrollback_.size());
    }
    size_t scrollback_offset() const override { return scrollback_offset_; }

    size_t total_estimated_bytes() const {
        auto grid_bytes = [](const std::vector<Row>& g) {
            size_t b = g.capacity() * sizeof(Row);
            for (const auto& r : g) {
                b += r.capacity() * sizeof(VtCell);
                for (const auto& c : r) {
                    if (c.utf8.capacity() > 15) b += c.utf8.capacity();
                }
            }
            return b;
        };
        size_t sb = scrollback_.size() * sizeof(Row);
        for (const auto& r : scrollback_) {
            sb += r.capacity() * sizeof(VtCell);
        }
        return sizeof(*this) + grid_bytes(primary_) + grid_bytes(alt_) + sb + pty_responses_.capacity();
    }

private:
    struct VtCell {
        std::string utf8 = " ";
        Rgb         fg{};
        Rgb         bg{};
        bool        has_fg       = false;
        bool        has_bg       = false;
        bool        bold         = false;
        bool        dim          = false;
        bool        italic       = false;
        bool        underline    = false;
        bool        reverse      = false;
        bool        continuation = false;
        uint8_t     width        = 1;
    };

    using Row = std::vector<VtCell>;

    struct Pen {
        Rgb  fg{};
        Rgb  bg{};
        bool has_fg    = false;
        bool has_bg    = false;
        bool bold      = false;
        bool dim       = false;
        bool italic    = false;
        bool underline = false;
        bool reverse   = false;
    };

    enum class State : uint8_t { Ground, Escape, Csi, Osc, OscEsc };

    std::vector<Row>& active_grid() { return alt_screen_ ? alt_ : primary_; }

    void mark_dirty() {
        if (sync_output_active_) {
            pending_dirty_ = true;
        } else {
            dirty_ = true;
        }
    }

    void push_scrollback(Row row) {
        if (alt_screen_ || max_scrollback_ == 0) return;
        if (scrollback_.size() >= max_scrollback_) {
            scrollback_.pop_front();
        }
        scrollback_.push_back(std::move(row));
    }

    void scroll_up_one() {
        auto& g = active_grid();
        if (!g.empty()) {
            push_scrollback(std::move(g.front()));
            g.erase(g.begin());
            g.emplace_back(static_cast<size_t>(cols_));
        }
        mark_dirty();
    }

    static Rgb ansi16_color(int idx) {
        static constexpr std::array<Rgb, 16> kPal = {{
            {0, 0, 0},       {205, 49, 49},   {13, 188, 121},  {229, 229, 16},
            {36, 114, 200},  {188, 63, 188},  {17, 168, 205},  {229, 229, 229},
            {102, 102, 102}, {241, 76, 76},   {35, 209, 139},  {245, 245, 67},
            {59, 142, 234},  {214, 112, 214}, {41, 184, 219},  {255, 255, 255},
        }};
        return kPal[static_cast<size_t>(std::clamp(idx, 0, 15))];
    }

    static Rgb ansi256_color(int idx) {
        idx = std::clamp(idx, 0, 255);
        if (idx < 16) return ansi16_color(idx);
        if (idx < 232) {
            int n = idx - 16;
            int r = (n / 36) % 6;
            int g = (n / 6) % 6;
            int b = n % 6;
            auto lvl = [](int v) -> uint8_t { return v == 0 ? 0 : static_cast<uint8_t>(55 + v * 40); };
            return Rgb{lvl(r), lvl(g), lvl(b)};
        }
        uint8_t gray = static_cast<uint8_t>(8 + (idx - 232) * 10);
        return Rgb{gray, gray, gray};
    }

    void process_byte(unsigned char b) {
        // Handle multi-byte UTF-8 continuation in Ground state
        if (state_ == State::Ground && utf8_expected_ > 0) {
            if ((b & 0xC0u) == 0x80u) {
                utf8_cp_ = (utf8_cp_ << 6) | (b & 0x3Fu);
                --utf8_expected_;
                if (utf8_expected_ == 0) {
                    put_codepoint(utf8_cp_);
                }
                return;
            } else {
                // Invalid continuation: emit replacement and reprocess byte
                utf8_expected_ = 0;
                put_codepoint(0xFFFDu);
            }
        }

        switch (state_) {
            case State::Ground:
                if (b == 0x1Bu) {
                    state_ = State::Escape;
                    return;
                }
                if (b < 0x20u) {
                    handle_control(b);
                    return;
                }
                if (b < 0x80u) {
                    if (b != 0x7Fu) put_codepoint(b);
                    return;
                }
                if ((b & 0xE0u) == 0xC0u) {
                    utf8_cp_ = b & 0x1Fu;
                    utf8_expected_ = 1;
                } else if ((b & 0xF0u) == 0xE0u) {
                    utf8_cp_ = b & 0x0Fu;
                    utf8_expected_ = 2;
                } else if ((b & 0xF8u) == 0xF0u) {
                    utf8_cp_ = b & 0x07u;
                    utf8_expected_ = 3;
                } else {
                    put_codepoint(0xFFFDu);
                }
                return;

            case State::Escape:
                if (b == '[') {
                    csi_buf_.clear();
                    state_ = State::Csi;
                } else if (b == ']') {
                    state_ = State::Osc;
                } else if (b == '7') {
                    saved_cursor_ = cursor_;
                    state_ = State::Ground;
                } else if (b == '8') {
                    cursor_ = saved_cursor_;
                    pending_wrap_ = false;
                    state_ = State::Ground;
                } else if (b == 'c') {
                    // RIS full reset
                    pen_ = Pen{};
                    cursor_ = VtCursorState{};
                    alt_screen_ = false;
                    primary_.assign(static_cast<size_t>(rows_), Row(static_cast<size_t>(cols_)));
                    state_ = State::Ground;
                    mark_dirty();
                } else {
                    state_ = State::Ground;
                }
                return;

            case State::Csi:
                if (b >= 0x40u && b <= 0x7Eu) {
                    dispatch_csi(static_cast<char>(b));
                    state_ = State::Ground;
                } else if (csi_buf_.size() < 128) {
                    csi_buf_.push_back(static_cast<char>(b));
                }
                return;

            case State::Osc:
                if (b == 0x07u) {
                    state_ = State::Ground;
                } else if (b == 0x1Bu) {
                    state_ = State::OscEsc;
                }
                return;

            case State::OscEsc:
                state_ = (b == '\\') ? State::Ground : State::Osc;
                return;
        }
    }

    void handle_control(unsigned char b) {
        last_was_zwj_ = false;
        switch (b) {
            case '\r':
                cursor_.x = 0;
                pending_wrap_ = false;
                break;
            case '\n':
            case '\v':
            case '\f':
                pending_wrap_ = false;
                if (cursor_.y + 1 < rows_) {
                    ++cursor_.y;
                } else {
                    scroll_up_one();
                }
                mark_dirty();
                break;
            case '\b':
                pending_wrap_ = false;
                if (cursor_.x > 0) --cursor_.x;
                break;
            case '\t': {
                pending_wrap_ = false;
                int next_tab = ((cursor_.x / 8) + 1) * 8;
                cursor_.x = std::min(cols_ - 1, next_tab);
                break;
            }
            default:
                break;
        }
    }

    void put_codepoint(uint32_t cp) {
        int cw = utf8_codepoint_width(cp);
        auto& g = active_grid();

        // Combining mark, variation selector, or ZWJ attaches to the last written cell
        if (cw == 0 || last_was_zwj_) {
            if (last_cell_y_ >= 0 && last_cell_y_ < rows_ &&
                last_cell_x_ >= 0 && last_cell_x_ < cols_) {
                append_utf8_codepoint(g[static_cast<size_t>(last_cell_y_)][static_cast<size_t>(last_cell_x_)].utf8, cp);
                mark_dirty();
            }
            last_was_zwj_ = (cp == 0x200Du);
            return;
        }
        last_was_zwj_ = false;

        if (pending_wrap_ || (cw == 2 && cursor_.x + 1 >= cols_)) {
            cursor_.x = 0;
            pending_wrap_ = false;
            if (cursor_.y + 1 < rows_) {
                ++cursor_.y;
            } else {
                scroll_up_one();
            }
        }

        VtCell cell;
        cell.utf8.clear();
        append_utf8_codepoint(cell.utf8, cp);
        cell.fg        = pen_.fg;
        cell.bg        = pen_.bg;
        cell.has_fg    = pen_.has_fg;
        cell.has_bg    = pen_.has_bg;
        cell.bold      = pen_.bold;
        cell.dim       = pen_.dim;
        cell.italic    = pen_.italic;
        cell.underline = pen_.underline;
        cell.reverse   = pen_.reverse;
        cell.width     = static_cast<uint8_t>(cw);

        g[static_cast<size_t>(cursor_.y)][static_cast<size_t>(cursor_.x)] = std::move(cell);
        last_cell_x_ = cursor_.x;
        last_cell_y_ = cursor_.y;

        if (cw == 2 && cursor_.x + 1 < cols_) {
            VtCell cont;
            cont.utf8.clear();
            cont.fg           = pen_.fg;
            cont.bg           = pen_.bg;
            cont.has_fg       = pen_.has_fg;
            cont.has_bg       = pen_.has_bg;
            cont.continuation = true;
            cont.width        = 0;
            g[static_cast<size_t>(cursor_.y)][static_cast<size_t>(cursor_.x + 1)] = std::move(cont);
        }

        if (cursor_.x + cw >= cols_) {
            cursor_.x = cols_ - 1;
            pending_wrap_ = true;
        } else {
            cursor_.x += cw;
        }
        mark_dirty();
    }

    static std::vector<int> parse_params(std::string_view sv) {
        std::vector<int> out;
        int cur = 0;
        bool has_digit = false;
        for (char c : sv) {
            if (c >= '0' && c <= '9') {
                cur = cur * 10 + (c - '0');
                has_digit = true;
            } else if (c == ';' || c == ':') {
                out.push_back(has_digit ? cur : 0);
                cur = 0;
                has_digit = false;
            }
        }
        if (has_digit || !sv.empty()) {
            out.push_back(has_digit ? cur : 0);
        }
        return out;
    }

    void dispatch_csi(char final_ch) {
        last_was_zwj_ = false;
        std::string_view body = csi_buf_;

        // DEC private modes: \x1b[?...h / \x1b[?...l
        if (!body.empty() && body[0] == '?') {
            auto params = parse_params(body.substr(1));
            if (final_ch == 'h' || final_ch == 'l') {
                bool enable = (final_ch == 'h');
                for (int mode : params) {
                    if (mode == 25) {
                        cursor_.visible = enable;
                        mark_dirty();
                    } else if (mode == 1049 || mode == 47 || mode == 1047) {
                        if (enable && !alt_screen_) {
                            saved_primary_cursor_ = cursor_;
                            alt_screen_ = true;
                            alt_.assign(static_cast<size_t>(rows_), Row(static_cast<size_t>(cols_)));
                            cursor_.x = 0;
                            cursor_.y = 0;
                            pending_wrap_ = false;
                            mark_dirty();
                        } else if (!enable && alt_screen_) {
                            alt_screen_ = false;
                            cursor_ = saved_primary_cursor_;
                            pending_wrap_ = false;
                            mark_dirty();
                        }
                    } else if (mode == 2026) {
                        if (enable) {
                            sync_output_active_ = true;
                        } else {
                            sync_output_active_ = false;
                            if (pending_dirty_) {
                                dirty_ = true;
                                pending_dirty_ = false;
                            }
                        }
                    }
                }
            }
            return;
        }

        // DECSCUSR cursor shape: \x1b[N q
        if (final_ch == 'q' && !body.empty() && body.back() == ' ') {
            auto params = parse_params(body.substr(0, body.size() - 1));
            int shape = params.empty() ? 0 : params[0];
            switch (shape) {
                case 3: case 4: cursor_.shape = VtCursorShape::Underline; break;
                case 5: case 6: cursor_.shape = VtCursorShape::Bar; break;
                default:        cursor_.shape = VtCursorShape::Block; break;
            }
            mark_dirty();
            return;
        }

        auto params = parse_params(body);
        auto p = [&](size_t idx, int def) -> int {
            return (idx < params.size() && params[idx] > 0) ? params[idx] : def;
        };

        switch (final_ch) {
            case 'H':
            case 'f':
                cursor_.y = std::clamp(p(0, 1) - 1, 0, rows_ - 1);
                cursor_.x = std::clamp(p(1, 1) - 1, 0, cols_ - 1);
                pending_wrap_ = false;
                break;
            case 'A': cursor_.y = std::max(0, cursor_.y - p(0, 1)); pending_wrap_ = false; break;
            case 'B': cursor_.y = std::min(rows_ - 1, cursor_.y + p(0, 1)); pending_wrap_ = false; break;
            case 'C': cursor_.x = std::min(cols_ - 1, cursor_.x + p(0, 1)); pending_wrap_ = false; break;
            case 'D': cursor_.x = std::max(0, cursor_.x - p(0, 1)); pending_wrap_ = false; break;
            case 'G': cursor_.x = std::clamp(p(0, 1) - 1, 0, cols_ - 1); pending_wrap_ = false; break;
            case 'd': cursor_.y = std::clamp(p(0, 1) - 1, 0, rows_ - 1); pending_wrap_ = false; break;
            case 'J': {
                int mode = params.empty() ? 0 : params[0];
                auto& g = active_grid();
                if (mode == 2 || mode == 3) {
                    for (auto& row : g) row.assign(static_cast<size_t>(cols_), VtCell{});
                    if (mode == 3) scrollback_.clear();
                } else if (mode == 0) {
                    for (int c = cursor_.x; c < cols_; ++c) g[static_cast<size_t>(cursor_.y)][static_cast<size_t>(c)] = VtCell{};
                    for (int r = cursor_.y + 1; r < rows_; ++r) g[static_cast<size_t>(r)].assign(static_cast<size_t>(cols_), VtCell{});
                } else if (mode == 1) {
                    for (int r = 0; r < cursor_.y; ++r) g[static_cast<size_t>(r)].assign(static_cast<size_t>(cols_), VtCell{});
                    for (int c = 0; c <= cursor_.x; ++c) g[static_cast<size_t>(cursor_.y)][static_cast<size_t>(c)] = VtCell{};
                }
                mark_dirty();
                break;
            }
            case 'K': {
                int mode = params.empty() ? 0 : params[0];
                auto& row = active_grid()[static_cast<size_t>(cursor_.y)];
                if (mode == 0) {
                    for (int c = cursor_.x; c < cols_; ++c) row[static_cast<size_t>(c)] = VtCell{};
                } else if (mode == 1) {
                    for (int c = 0; c <= cursor_.x; ++c) row[static_cast<size_t>(c)] = VtCell{};
                } else if (mode == 2) {
                    row.assign(static_cast<size_t>(cols_), VtCell{});
                }
                mark_dirty();
                break;
            }
            case 'm':
                apply_sgr(params);
                break;
            case 'n':
                if (!params.empty() && params[0] == 6) {
                    char buf[32];
                    int n = std::snprintf(buf, sizeof(buf), "\x1b[%d;%dR", cursor_.y + 1, cursor_.x + 1);
                    if (n > 0) pty_responses_.append(buf, static_cast<size_t>(n));
                } else if (!params.empty() && params[0] == 5) {
                    pty_responses_ += "\x1b[0n";
                }
                break;
            case 'c':
                if (body.empty() || body == "0") {
                    pty_responses_ += "\x1b[?62;22c";
                }
                break;
            default:
                break;
        }
    }

    void apply_sgr(const std::vector<int>& params) {
        if (params.empty()) {
            pen_ = Pen{};
            return;
        }
        for (size_t i = 0; i < params.size(); ++i) {
            int code = params[i];
            if (code == 0) { pen_ = Pen{}; }
            else if (code == 1) { pen_.bold = true; }
            else if (code == 2) { pen_.dim = true; }
            else if (code == 3) { pen_.italic = true; }
            else if (code == 4) { pen_.underline = true; }
            else if (code == 7) { pen_.reverse = true; }
            else if (code == 22) { pen_.bold = false; pen_.dim = false; }
            else if (code == 23) { pen_.italic = false; }
            else if (code == 24) { pen_.underline = false; }
            else if (code == 27) { pen_.reverse = false; }
            else if (code >= 30 && code <= 37) { pen_.fg = ansi16_color(code - 30); pen_.has_fg = true; }
            else if (code == 39) { pen_.has_fg = false; }
            else if (code >= 40 && code <= 47) { pen_.bg = ansi16_color(code - 40); pen_.has_bg = true; }
            else if (code == 49) { pen_.has_bg = false; }
            else if (code >= 90 && code <= 97) { pen_.fg = ansi16_color(code - 90 + 8); pen_.has_fg = true; }
            else if (code >= 100 && code <= 107) { pen_.bg = ansi16_color(code - 100 + 8); pen_.has_bg = true; }
            else if (code == 38 || code == 48) {
                bool is_fg = (code == 38);
                if (i + 1 < params.size() && params[i + 1] == 5 && i + 2 < params.size()) {
                    Rgb c = ansi256_color(params[i + 2]);
                    if (is_fg) { pen_.fg = c; pen_.has_fg = true; }
                    else       { pen_.bg = c; pen_.has_bg = true; }
                    i += 2;
                } else if (i + 1 < params.size() && params[i + 1] == 2 && i + 4 < params.size()) {
                    Rgb c{
                        static_cast<uint8_t>(std::clamp(params[i + 2], 0, 255)),
                        static_cast<uint8_t>(std::clamp(params[i + 3], 0, 255)),
                        static_cast<uint8_t>(std::clamp(params[i + 4], 0, 255))
                    };
                    if (is_fg) { pen_.fg = c; pen_.has_fg = true; }
                    else       { pen_.bg = c; pen_.has_bg = true; }
                    i += 4;
                }
            }
        }
    }

    int              cols_               = 120;
    int              rows_               = 36;
    size_t           max_scrollback_     = 5000;
    size_t           scrollback_offset_  = 0;
    State            state_              = State::Ground;
    uint32_t         utf8_cp_            = 0;
    int              utf8_expected_      = 0;
    std::string      csi_buf_;
    Pen              pen_{};
    VtCursorState    cursor_{};
    VtCursorState    saved_cursor_{};
    VtCursorState    saved_primary_cursor_{};
    bool             alt_screen_         = false;
    bool             pending_wrap_       = false;
    bool             dirty_              = false;
    bool             pending_dirty_      = false;
    bool             sync_output_active_ = false;
    bool             last_was_zwj_       = false;
    int              last_cell_x_        = -1;
    int              last_cell_y_        = -1;
    std::vector<Row> primary_;
    std::vector<Row> alt_;
    std::deque<Row>  scrollback_;
    std::string      pty_responses_;
};

} // namespace wh::tui
