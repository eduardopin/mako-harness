#pragma once
// Production static neovim/libvterm 0.3.3 VtBackend implementation for MAKO Harness v4.
// Implements wh::tui::VtBackend with:
//  - Zero external runtime dependencies (statically linked vendored C99 libvterm)
//  - Native SGR 2 dim/faint support (via vendored libvterm patch)
//  - Fast-path Screen::put_codepoint() blitting for 24-byte POD Cell rendering
//  - DEC 2026 Synchronized Output atomic dirty gating (\x1b[?2026h ... \x1b[?2026l)
//  - Trailing-blank trimmed scrollback ring buffer (3-4x lower scrollback RAM)
//  - Full resize reflow, alt-screen isolation, cursor visibility/shape, DSR/DA1 responses
//
// Note: Does NOT leak <vterm.h> into downstream C++ translation units.

#include "tui/vt_backend.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace wh::tui {

class LibVTermBackend final : public VtBackend {
public:
    explicit LibVTermBackend(int cols = 120, int rows = 36, size_t max_scrollback = 2000);
    ~LibVTermBackend() override;

    LibVTermBackend(const LibVTermBackend&) = delete;
    LibVTermBackend& operator=(const LibVTermBackend&) = delete;
    LibVTermBackend(LibVTermBackend&&) = delete;
    LibVTermBackend& operator=(LibVTermBackend&&) = delete;

    // VtBackend interface
    void feed(std::string_view bytes) override;
    void resize(int cols, int rows) override;
    void render_to(Screen& dst, int dst_x, int dst_y, int dst_w, int dst_h,
                   Rgb def_fg, Rgb def_bg) const override;
    bool consume_dirty() override;
    std::string drain_pty_responses() override;
    VtCursorState cursor_state() const override;
    bool alt_screen_active() const override;
    size_t scrollback_lines() const override;
    const char* backend_name() const override;
    int cols() const override;
    int rows() const override;
    bool sync_output_active() const override;
    void set_scrollback_offset(size_t lines_up) override;
    size_t scrollback_offset() const override;

    // Memory & scrollback trimming telemetry
    size_t libvterm_live_bytes() const;
    size_t libvterm_peak_bytes() const;
    size_t scrollback_bytes() const;
    size_t scrollback_untrimmed_bytes() const;
    size_t scrollback_stored_cells() const;
    size_t total_estimated_bytes() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Default VtBackend factory for production MAKO PTY panes.
std::unique_ptr<VtBackend> create_default_vt_backend(int cols, int rows,
                                                     size_t max_scrollback = 2000);

} // namespace wh::tui

namespace wh {
using tui::LibVTermBackend;
using tui::create_default_vt_backend;
} // namespace wh
