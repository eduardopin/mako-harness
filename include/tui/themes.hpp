#pragma once
// 24-bit TrueColor Visual Studio-style themes for warp-tui.
// Zero external dependencies, pure C++20.

#include <cstdint>
#include <string>
#include <vector>

namespace wh::tui {

struct Rgb {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;

    constexpr bool operator==(const Rgb& o) const = default;
    constexpr bool operator!=(const Rgb& o) const = default;
};

constexpr Rgb rgb_hex(uint32_t hex) {
    return Rgb{
        static_cast<uint8_t>((hex >> 16) & 0xFFu),
        static_cast<uint8_t>((hex >> 8)  & 0xFFu),
        static_cast<uint8_t>( hex        & 0xFFu)
    };
}

struct Theme {
    std::string name;

    // Backgrounds
    Rgb bg;
    Rgb bg_panel;
    Rgb bg_sidebar;
    Rgb bg_header;
    Rgb bg_statusbar;
    Rgb bg_input;
    Rgb bg_selection;
    Rgb bg_diff_add;
    Rgb bg_diff_del;

    // Foregrounds
    Rgb fg;
    Rgb fg_dim;
    Rgb fg_bright;

    // Borders & accents
    Rgb border;
    Rgb border_focus;
    Rgb accent;

    // Semantic colors
    Rgb green;
    Rgb yellow;
    Rgb orange;
    Rgb red;
    Rgb cyan;
    Rgb purple;
};

Theme theme_dark_plus();
Theme theme_monokai();
Theme theme_solarized();
Theme theme_high_contrast();

std::vector<std::string> list_theme_names();
Theme get_theme(const std::string& name);
std::string next_theme_name(const std::string& current);

} // namespace wh::tui

namespace wh {
using tui::Rgb;
using tui::rgb_hex;
using tui::Theme;
using tui::get_theme;
using tui::list_theme_names;
using tui::next_theme_name;
} // namespace wh
