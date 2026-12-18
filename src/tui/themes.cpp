#include "tui/themes.hpp"

#include <cctype>

namespace wh::tui {

Theme theme_dark_plus() {
    Theme t;
    t.name         = "dark+";
    t.bg           = rgb_hex(0x1E1E1E); // Authentic VS Code Dark+ editor
    t.bg_panel     = rgb_hex(0x1E1E1E);
    t.bg_sidebar   = rgb_hex(0x252526); // Authentic VS Code Dark+ sidebar
    t.bg_header    = rgb_hex(0x3C3C3C); // Authentic VS Code Dark+ title bar
    t.bg_statusbar = rgb_hex(0x007ACC); // Authentic VS Code Dark+ status bar
    t.bg_input     = rgb_hex(0x2D2D30);
    t.bg_selection = rgb_hex(0x264F78);
    t.bg_diff_add  = rgb_hex(0x1E3A2A);
    t.bg_diff_del  = rgb_hex(0x4B1D1F);
    t.fg           = rgb_hex(0xD4D4D4);
    t.fg_dim       = rgb_hex(0x858585);
    t.fg_bright    = rgb_hex(0xFFFFFF);
    t.border       = rgb_hex(0x3E3E42);
    t.border_focus = rgb_hex(0x007ACC);
    t.accent       = rgb_hex(0x007ACC);
    t.green        = rgb_hex(0x4EC9B0);
    t.yellow       = rgb_hex(0xDCDCAA);
    t.orange       = rgb_hex(0xCE9178);
    t.red          = rgb_hex(0xF14C4C);
    t.cyan         = rgb_hex(0x4FC1FF);
    t.purple       = rgb_hex(0xC586C0);
    return t;
}

Theme theme_monokai() {
    Theme t;
    t.name         = "monokai";
    t.bg           = rgb_hex(0x272822);
    t.bg_panel     = rgb_hex(0x272822);
    t.bg_sidebar   = rgb_hex(0x1E1F1C);
    t.bg_header    = rgb_hex(0x3E3D32);
    t.bg_statusbar = rgb_hex(0x75715E);
    t.bg_input     = rgb_hex(0x34352F);
    t.bg_selection = rgb_hex(0x49483E);
    t.bg_diff_add  = rgb_hex(0x263B22);
    t.bg_diff_del  = rgb_hex(0x4B2229);
    t.fg           = rgb_hex(0xF8F8F2);
    t.fg_dim       = rgb_hex(0x75715E);
    t.fg_bright    = rgb_hex(0xFFFFFF);
    t.border       = rgb_hex(0x49483E);
    t.border_focus = rgb_hex(0xA6E22E);
    t.accent       = rgb_hex(0xF92672);
    t.green        = rgb_hex(0xA6E22E);
    t.yellow       = rgb_hex(0xE6DB74);
    t.orange       = rgb_hex(0xFD971F);
    t.red          = rgb_hex(0xF92672);
    t.cyan         = rgb_hex(0x66D9EF);
    t.purple       = rgb_hex(0xAE81FF);
    return t;
}

Theme theme_solarized() {
    Theme t;
    t.name         = "solarized";
    t.bg           = rgb_hex(0x002B36);
    t.bg_panel     = rgb_hex(0x002B36);
    t.bg_sidebar   = rgb_hex(0x073642);
    t.bg_header    = rgb_hex(0x073642);
    t.bg_statusbar = rgb_hex(0x268BD2);
    t.bg_input     = rgb_hex(0x094150);
    t.bg_selection = rgb_hex(0x0D4B5A);
    t.bg_diff_add  = rgb_hex(0x0F3E2D);
    t.bg_diff_del  = rgb_hex(0x4A1F24);
    t.fg           = rgb_hex(0x93A1A1);
    t.fg_dim       = rgb_hex(0x586E75);
    t.fg_bright    = rgb_hex(0xFDF6E3);
    t.border       = rgb_hex(0x094656);
    t.border_focus = rgb_hex(0x268BD2);
    t.accent       = rgb_hex(0x268BD2);
    t.green        = rgb_hex(0x859900);
    t.yellow       = rgb_hex(0xB58900);
    t.orange       = rgb_hex(0xCB4B16);
    t.red          = rgb_hex(0xDC322F);
    t.cyan         = rgb_hex(0x2AA198);
    t.purple       = rgb_hex(0x6C71C4);
    return t;
}

Theme theme_high_contrast() {
    Theme t;
    t.name         = "high-contrast";
    t.bg           = rgb_hex(0x000000);
    t.bg_panel     = rgb_hex(0x000000);
    t.bg_sidebar   = rgb_hex(0x000000);
    t.bg_header    = rgb_hex(0x000000);
    t.bg_statusbar = rgb_hex(0x005FB8);
    t.bg_input     = rgb_hex(0x0A0A0A);
    t.bg_selection = rgb_hex(0x004488);
    t.bg_diff_add  = rgb_hex(0x003311);
    t.bg_diff_del  = rgb_hex(0x440000);
    t.fg           = rgb_hex(0xFFFFFF);
    t.fg_dim       = rgb_hex(0xB0B0B0);
    t.fg_bright    = rgb_hex(0xFFFFFF);
    t.border       = rgb_hex(0x6FC3DF);
    t.border_focus = rgb_hex(0xF38518);
    t.accent       = rgb_hex(0x1AEBFF);
    t.green        = rgb_hex(0x00FF66);
    t.yellow       = rgb_hex(0xFFFF00);
    t.orange       = rgb_hex(0xFF9900);
    t.red          = rgb_hex(0xFF3333);
    t.cyan         = rgb_hex(0x00FFFF);
    t.purple       = rgb_hex(0xFF66FF);
    return t;
}

std::vector<std::string> list_theme_names() {
    return {"dark+", "monokai", "solarized", "high-contrast"};
}

Theme get_theme(const std::string& name) {
    std::string low;
    low.reserve(name.size());
    for (unsigned char c : name) {
        low.push_back(static_cast<char>(std::tolower(c)));
    }
    if (low == "monokai") return theme_monokai();
    if (low == "solarized" || low == "solarized-dark" || low == "solarized_dark") {
        return theme_solarized();
    }
    if (low == "high-contrast" || low == "high_contrast" || low == "hc" || low == "high contrast") {
        return theme_high_contrast();
    }
    return theme_dark_plus();
}

std::string next_theme_name(const std::string& current) {
    auto names = list_theme_names();
    for (size_t i = 0; i < names.size(); ++i) {
        if (names[i] == current) {
            return names[(i + 1) % names.size()];
        }
    }
    return names.front();
}

} // namespace wh::tui
