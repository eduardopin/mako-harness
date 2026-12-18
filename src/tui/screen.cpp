#include "tui/screen.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>

#ifndef _WIN32
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>
#else
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#ifndef DISABLE_NEWLINE_AUTO_RETURN
#define DISABLE_NEWLINE_AUTO_RETURN 0x0008
#endif
#ifndef ENABLE_VIRTUAL_TERMINAL_INPUT
#define ENABLE_VIRTUAL_TERMINAL_INPUT 0x0200
#endif
#ifndef ENABLE_EXTENDED_FLAGS
#define ENABLE_EXTENDED_FLAGS 0x0080
#endif
#ifndef ENABLE_QUICK_EDIT_MODE
#define ENABLE_QUICK_EDIT_MODE 0x0040
#endif
#endif

namespace wh::tui {

namespace {

constexpr uint16_t kSgrAttrMask =
    ATTR_BOLD | ATTR_DIM | ATTR_ITALIC | ATTR_UNDERLINE |
    ATTR_UNDERCURL | ATTR_BLINK | ATTR_REVERSE | ATTR_STRIKE;

inline bool is_regional_indicator(uint32_t cp) noexcept {
    return cp >= 0x1F1E6u && cp <= 0x1F1FFu;
}

inline bool is_skin_tone_modifier(uint32_t cp) noexcept {
    return cp >= 0x1F3FBu && cp <= 0x1F3FFu;
}

inline bool is_combining_or_extend(uint32_t cp) noexcept {
    if (cp < 0x0300u) return false;
    return (cp >= 0x0300u && cp <= 0x036Fu) ||
           (cp >= 0x1AB0u && cp <= 0x1AFFu) ||
           (cp >= 0x1DC0u && cp <= 0x1DFFu) ||
           (cp >= 0x20D0u && cp <= 0x20FFu) ||
           (cp >= 0xFE00u && cp <= 0xFE0Fu) ||
           (cp >= 0xFE20u && cp <= 0xFE2Fu) ||
           cp == 0x200Bu || cp == 0x200Cu ||
           is_skin_tone_modifier(cp);
}

// Consumes one extended grapheme cluster starting at `pos`.
// Returns byte length consumed (0 if pos >= s.size()).
size_t utf8_next_grapheme(std::string_view s, size_t pos,
                          uint32_t& first_cp, int& display_width, bool& is_multi) noexcept {
    if (pos >= s.size()) {
        first_cp = 0;
        display_width = 0;
        is_multi = false;
        return 0;
    }

    // Ultra-fast ASCII path: if current and next byte are ASCII, cannot be a cluster.
    unsigned char c0 = static_cast<unsigned char>(s[pos]);
    if (c0 < 0x80u) {
        first_cp = c0;
        display_width = (c0 >= 0x20u && c0 != 0x7Fu) ? 1 : 0;
        if (pos + 1 >= s.size() || static_cast<unsigned char>(s[pos + 1]) < 0x80u) {
            is_multi = false;
            return 1;
        }
    }

    size_t adv0 = utf8_next_codepoint(s, pos, first_cp);
    if (adv0 == 0) {
        display_width = 0;
        is_multi = false;
        return 0;
    }

    size_t end = pos + adv0;
    int w = utf8_codepoint_width(first_cp);
    is_multi = false;

    // Flag emoji: pair of Regional Indicator Symbols
    if (is_regional_indicator(first_cp) && end < s.size()) {
        uint32_t next_cp = 0;
        size_t nadv = utf8_next_codepoint(s, end, next_cp);
        if (nadv > 0 && is_regional_indicator(next_cp)) {
            end += nadv;
            is_multi = true;
            w = 2;
        }
    }

    while (end < s.size()) {
        // Fast break when next byte is plain ASCII
        if (static_cast<unsigned char>(s[end]) < 0x80u) break;

        uint32_t next_cp = 0;
        size_t nadv = utf8_next_codepoint(s, end, next_cp);
        if (nadv == 0) break;

        if (next_cp == 0x200Du) {
            // ZWJ: attach ZWJ + following emoji/codepoint into the same cluster
            end += nadv;
            is_multi = true;
            if (end < s.size()) {
                uint32_t joined_cp = 0;
                size_t jadv = utf8_next_codepoint(s, end, joined_cp);
                if (jadv > 0) {
                    end += jadv;
                    w = 2;
                }
            }
            continue;
        }

        if (next_cp == 0xFE0Fu) {
            // VS16 emoji presentation selector
            end += nadv;
            is_multi = true;
            if (w == 1 && first_cp >= 0x2000u) w = 2;
            continue;
        }

        if (next_cp == 0x20E3u) {
            // Combining enclosing keycap (e.g. 1\xEF\xB8\x8F\xE2\x83\xA3)
            end += nadv;
            is_multi = true;
            w = 2;
            continue;
        }

        if (is_combining_or_extend(next_cp)) {
            end += nadv;
            is_multi = true;
            if (is_skin_tone_modifier(next_cp)) w = 2;
            continue;
        }

        break;
    }

    display_width = w;
    return end - pos;
}

inline char* append_lit(char* p, const char* lit, size_t n) noexcept {
    std::memcpy(p, lit, n);
    return p + n;
}

inline char* append_u32(char* p, uint32_t v) noexcept {
    auto res = std::to_chars(p, p + 12, v);
    return res.ptr;
}

inline bool parse_uint_sv(std::string_view sv, uint32_t& out) noexcept {
    if (sv.empty()) return false;
    uint32_t val = 0;
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return false;
    out = val;
    return true;
}

inline bool parse_int_sv(std::string_view sv, int& out) noexcept {
    if (sv.empty()) return false;
    int val = 0;
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return false;
    out = val;
    return true;
}

inline Key map_ctrl_letter(uint32_t cp, std::string& out_text) {
    uint32_t lower = (cp >= 'A' && cp <= 'Z') ? (cp + 32u) : cp;
    switch (lower) {
        case 'a': return Key::CtrlA;
        case 'b': return Key::CtrlB;
        case 'c': return Key::CtrlC;
        case 'd': return Key::CtrlD;
        case 'e': return Key::CtrlE;
        case 'f': return Key::CtrlF;
        case 'g': out_text.assign(1, '\x07'); return Key::Char;
        case 'h': return Key::Backspace;
        case 'i': return Key::Tab;
        case 'j': return Key::CtrlJ;
        case 'k': return Key::CtrlK;
        case 'l': return Key::CtrlL;
        case 'm': return Key::Enter;
        case 'n': return Key::CtrlN;
        case 'p': return Key::CtrlP;
        case 'q': return Key::CtrlQ;
        case 'r': return Key::CtrlR;
        case 's': return Key::CtrlS;
        case 't': return Key::CtrlT;
        case 'u': return Key::CtrlU;
        case 'v': return Key::CtrlV;
        case 'w': return Key::CtrlW;
        case 'y': out_text.assign(1, '\x19'); return Key::Char;
        case 'z': return Key::CtrlZ;
        case '\\': out_text.assign(1, '\x1c'); return Key::Char;
        default: return Key::None;
    }
}

} // namespace

// ---------------------------------------------------------------------------
// UTF-8 decoding and terminal column display width helpers
// ---------------------------------------------------------------------------

size_t utf8_next_codepoint(std::string_view s, size_t pos, uint32_t& cp) {
    if (pos >= s.size()) {
        cp = 0;
        return 0;
    }
    unsigned char c0 = static_cast<unsigned char>(s[pos]);
    if (c0 < 0x80u) {
        cp = c0;
        return 1;
    }
    if ((c0 & 0xE0u) == 0xC0u && pos + 1 < s.size()) {
        unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
        if ((c1 & 0xC0u) == 0x80u) {
            cp = ((c0 & 0x1Fu) << 6) | (c1 & 0x3Fu);
            return 2;
        }
    }
    if ((c0 & 0xF0u) == 0xE0u && pos + 2 < s.size()) {
        unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char c2 = static_cast<unsigned char>(s[pos + 2]);
        if ((c1 & 0xC0u) == 0x80u && (c2 & 0xC0u) == 0x80u) {
            cp = ((c0 & 0x0Fu) << 12) | ((c1 & 0x3Fu) << 6) | (c2 & 0x3Fu);
            return 3;
        }
    }
    if ((c0 & 0xF8u) == 0xF0u && pos + 3 < s.size()) {
        unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char c2 = static_cast<unsigned char>(s[pos + 2]);
        unsigned char c3 = static_cast<unsigned char>(s[pos + 3]);
        if ((c1 & 0xC0u) == 0x80u && (c2 & 0xC0u) == 0x80u && (c3 & 0xC0u) == 0x80u) {
            cp = ((c0 & 0x07u) << 18) | ((c1 & 0x3Fu) << 12) | ((c2 & 0x3Fu) << 6) | (c3 & 0x3Fu);
            return 4;
        }
    }
    cp = 0xFFFDu;
    return 1;
}

size_t utf8_next_codepoint(const std::string& s, size_t pos, uint32_t& cp) {
    return utf8_next_codepoint(std::string_view(s), pos, cp);
}

void utf8_append_codepoint(std::string& out, uint32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        char b[2] = {
            static_cast<char>(0xC0u | (cp >> 6)),
            static_cast<char>(0x80u | (cp & 0x3Fu))
        };
        out.append(b, 2);
    } else if (cp < 0x10000u) {
        char b[3] = {
            static_cast<char>(0xE0u | (cp >> 12)),
            static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)),
            static_cast<char>(0x80u | (cp & 0x3Fu))
        };
        out.append(b, 3);
    } else if (cp <= 0x10FFFFu) {
        char b[4] = {
            static_cast<char>(0xF0u | (cp >> 18)),
            static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)),
            static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)),
            static_cast<char>(0x80u | (cp & 0x3Fu))
        };
        out.append(b, 4);
    } else {
        out.append("\xEF\xBF\xBD", 3);
    }
}

int utf8_codepoint_width(uint32_t cp) {
    if (cp == 0) return 0;
    if (cp < 0x20u || (cp >= 0x7Fu && cp < 0xA0u)) return 0;
    // Combining diacritical marks, variation selectors, joiners, skin tones
    if ((cp >= 0x0300u && cp <= 0x036Fu) ||
        (cp >= 0x1AB0u && cp <= 0x1AFFu) ||
        (cp >= 0x1DC0u && cp <= 0x1DFFu) ||
        (cp >= 0x20D0u && cp <= 0x20FFu) ||
        (cp >= 0xFE00u && cp <= 0xFE0Fu) ||
        (cp >= 0xFE20u && cp <= 0xFE2Fu) ||
        (cp >= 0x1F3FBu && cp <= 0x1F3FFu) ||
        cp == 0x200Bu || cp == 0x200Cu || cp == 0x200Du) {
        return 0;
    }
    // Box drawing (0x2500-0x257F) & Block elements / Sparklines (0x2580-0x259F) are width 1
    if (cp >= 0x2500u && cp <= 0x259Fu) return 1;
    // East Asian Wide / Fullwidth / Emoji (including BMP Emoji_Presentation=Yes like ⚡ U+26A1)
    if ((cp >= 0x1100u && cp <= 0x115Fu) ||
        cp == 0x231Au || cp == 0x231Bu ||
        cp == 0x2329u || cp == 0x232Au ||
        (cp >= 0x23E9u && cp <= 0x23F3u) ||
        (cp >= 0x23F8u && cp <= 0x23FAu) ||
        cp == 0x25FDu || cp == 0x25FEu ||
        cp == 0x2614u || cp == 0x2615u ||
        (cp >= 0x2648u && cp <= 0x2653u) ||
        cp == 0x267Fu || cp == 0x2693u ||
        cp == 0x26A1u || cp == 0x26AAu || cp == 0x26ABu ||
        cp == 0x26BDu || cp == 0x26BEu ||
        cp == 0x26C4u || cp == 0x26C5u ||
        cp == 0x26CEu || cp == 0x26D4u || cp == 0x26EAu ||
        cp == 0x26F2u || cp == 0x26F3u || cp == 0x26F5u || cp == 0x26FAu || cp == 0x26FDu ||
        cp == 0x2705u || cp == 0x270Au || cp == 0x270Bu ||
        cp == 0x2728u || cp == 0x274Cu || cp == 0x274Eu ||
        (cp >= 0x2753u && cp <= 0x2755u) || cp == 0x2757u ||
        (cp >= 0x2795u && cp <= 0x2797u) || cp == 0x27B0u || cp == 0x27BFu ||
        cp == 0x2B1Bu || cp == 0x2B1Cu || cp == 0x2B50u || cp == 0x2B55u ||
        (cp >= 0x2E80u && cp <= 0x303Eu) ||
        (cp >= 0x3040u && cp <= 0xA4CFu) ||
        (cp >= 0xAC00u && cp <= 0xD7A3u) ||
        (cp >= 0xF900u && cp <= 0xFAFFu) ||
        (cp >= 0xFE10u && cp <= 0xFE19u) ||
        (cp >= 0xFE30u && cp <= 0xFE6Fu) ||
        (cp >= 0xFF00u && cp <= 0xFF60u) ||
        (cp >= 0xFFE0u && cp <= 0xFFE6u) ||
        (cp >= 0x1F300u && cp <= 0x1FAFFu) ||
        (cp >= 0x20000u && cp <= 0x2FFFDu) ||
        (cp >= 0x30000u && cp <= 0x3FFFDu)) {
        return 2;
    }
    return 1;
}

int utf8_display_width(const std::string& s) {
    int total = 0;
    size_t i = 0;
    std::string_view sv(s);
    while (i < sv.size()) {
        uint32_t cp = 0;
        int w = 0;
        bool multi = false;
        size_t adv = utf8_next_grapheme(sv, i, cp, w, multi);
        if (adv == 0) break;
        total += w;
        i += adv;
    }
    return total;
}

std::string utf8_truncate(const std::string& s, int max_cols) {
    if (max_cols <= 0) return {};
    std::string out;
    out.reserve(std::min(s.size(), static_cast<size_t>(max_cols) * 4));
    int cols = 0;
    size_t i = 0;
    std::string_view sv(s);
    while (i < sv.size()) {
        uint32_t cp = 0;
        int w = 0;
        bool multi = false;
        size_t adv = utf8_next_grapheme(sv, i, cp, w, multi);
        if (adv == 0) break;
        if (cols + w > max_cols) break;
        out.append(sv.data() + i, adv);
        cols += w;
        i += adv;
    }
    return out;
}

// ---------------------------------------------------------------------------
// GraphemePool & HyperlinkTable
// ---------------------------------------------------------------------------

void GraphemePool::rehash(size_t new_cap) {
    buckets_.assign(new_cap, kEmpty);
    const size_t mask = new_cap - 1u;
    for (uint32_t i = 0; i < static_cast<uint32_t>(entries_.size()); ++i) {
        size_t slot = static_cast<size_t>(entries_[i].hash) & mask;
        while (buckets_[slot] != kEmpty) {
            slot = (slot + 1u) & mask;
        }
        buckets_[slot] = i;
    }
}

uint32_t GraphemePool::intern(std::string_view utf8, uint32_t& out_hash) {
    const uint32_t h = fnv1a_32(utf8);
    out_hash = h;

    if (buckets_.empty()) {
        rehash(64u);
    } else if ((entries_.size() + 1u) * 2u >= buckets_.size()) {
        rehash(buckets_.size() * 2u);
    }

    const size_t mask = buckets_.size() - 1u;
    size_t slot = static_cast<size_t>(h) & mask;
    while (buckets_[slot] != kEmpty) {
        const uint32_t idx = buckets_[slot];
        const Entry& e = entries_[idx];
        if (e.hash == h && e.len == utf8.size() &&
            std::memcmp(arena_.data() + e.offset, utf8.data(), e.len) == 0) {
            return idx;
        }
        slot = (slot + 1u) & mask;
    }

    const uint32_t new_idx = static_cast<uint32_t>(entries_.size());
    const uint32_t offset  = static_cast<uint32_t>(arena_.size());
    arena_.append(utf8.data(), utf8.size());
    entries_.push_back(Entry{offset, static_cast<uint32_t>(utf8.size()), h});
    buckets_[slot] = new_idx;
    return new_idx;
}

uint16_t HyperlinkTable::intern(std::string_view uri, uint32_t* out_hash) {
    if (uri.empty()) {
        if (out_hash) *out_hash = 0u;
        return 0u;
    }
    const uint32_t h = fnv1a_32(uri);
    if (out_hash) *out_hash = h;

    for (size_t i = 0; i < entries_.size(); ++i) {
        const Entry& e = entries_[i];
        if (e.hash == h && e.len == uri.size() &&
            std::memcmp(arena_.data() + e.offset, uri.data(), e.len) == 0) {
            return static_cast<uint16_t>(i + 1u);
        }
    }
    if (entries_.size() >= 65534u) return 0u;

    const uint32_t offset = static_cast<uint32_t>(arena_.size());
    arena_.append(uri.data(), uri.size());
    entries_.push_back(Entry{offset, static_cast<uint32_t>(uri.size()), h});
    return static_cast<uint16_t>(entries_.size());
}

// ---------------------------------------------------------------------------
// Screen
// ---------------------------------------------------------------------------

Screen::Screen(int w, int h) { resize(w, h); }

void Screen::resize(int w, int h) {
    int cw = std::clamp(w, 1, kMaxScreenCols);
    int ch = std::clamp(h, 1, kMaxScreenRows);
    const uint64_t prod = static_cast<uint64_t>(cw) * static_cast<uint64_t>(ch);
    if (prod > static_cast<uint64_t>(kMaxScreenCells)) {
        ch = std::max(1, static_cast<int>(kMaxScreenCells / static_cast<size_t>(cw)));
    }
    w_ = cw;
    h_ = ch;
    const size_t n = static_cast<size_t>(w_) * static_cast<size_t>(h_);
    back_.assign(n, Cell{});
    front_.assign(n, Cell{});
    back_pool_.reset();
    front_pool_.reset();
    back_links_.reset();
    front_links_.reset();
    force_full_redraw_ = true;
    swapped_ = false;
    last_ime_x_ = -1;
    last_ime_y_ = -1;
    last_ime_visible_ = false;
}

void Screen::sync_back_from_front() {
    if (!swapped_) return;
    back_ = front_;
    back_pool_ = front_pool_;
    back_links_ = front_links_;
    swapped_ = false;
}

void Screen::clear(Rgb bg, Rgb fg) {
    swapped_ = false;
    back_pool_.reset();
    back_links_.reset();
    Cell blank;
    blank.glyph   = 0x20u;
    blank.fg      = Cell::pack_rgb(fg);
    blank.bg      = Cell::pack_rgb(bg);
    blank.ul      = 0u;
    blank.attrs   = ATTR_NONE;
    blank.link_id = 0u;
    blank.extra   = 0u;
    std::fill(back_.begin(), back_.end(), blank);
}

void Screen::clear_orphan_wide(int x, int y) {
    const Cell& existing = back_[idx(x, y)];
    if (existing.is_wide_lead() && x + 1 < w_) {
        Cell& right = back_[idx(x + 1, y)];
        if (right.is_continuation()) {
            right.glyph   = 0x20u;
            right.ul      = 0u;
            right.attrs   = ATTR_NONE;
            right.link_id = 0u;
            right.extra   = 0u;
        }
    } else if (existing.is_continuation() && x > 0) {
        Cell& left = back_[idx(x - 1, y)];
        if (left.is_wide_lead()) {
            left.glyph   = 0x20u;
            left.ul      = 0u;
            left.attrs   = ATTR_NONE;
            left.link_id = 0u;
            left.extra   = 0u;
        }
    }
}

void Screen::put_utf8_internal(int x, int y, std::string_view utf8,
                               uint32_t fg_p, uint32_t bg_p,
                               uint16_t base_attrs, uint32_t ul,
                               uint16_t link_id, uint32_t link_hash) {
    if (x < 0 || y < 0 || x >= w_ || y >= h_) return;
    if (swapped_) sync_back_from_front();

    Cell& c = back_[idx(x, y)];
    if (c.attrs & (ATTR_WIDE_LEAD | ATTR_WIDE_CONT)) {
        clear_orphan_wide(x, y);
    }

    uint16_t attrs = static_cast<uint16_t>(base_attrs & ~(ATTR_WIDE_LEAD | ATTR_WIDE_CONT | ATTR_GRAPHEME));
    if (link_id != 0) attrs |= ATTR_HYPERLINK;

    if (utf8.empty()) {
        c.glyph   = 0x20u;
        c.fg      = fg_p;
        c.bg      = bg_p;
        c.ul      = ul;
        c.attrs   = attrs;
        c.link_id = link_id;
        c.extra   = link_hash;
        return;
    }

    // Fast path for single ASCII byte
    if (utf8.size() == 1 && static_cast<unsigned char>(utf8[0]) < 0x80u) {
        c.glyph   = static_cast<unsigned char>(utf8[0]);
        c.fg      = fg_p;
        c.bg      = bg_p;
        c.ul      = ul;
        c.attrs   = attrs;
        c.link_id = link_id;
        c.extra   = link_hash;
        return;
    }

    uint32_t cp0 = 0;
    size_t adv0 = utf8_next_codepoint(utf8, 0, cp0);
    int cw = 1;
    uint32_t glyph = cp0;
    uint32_t extra = link_hash;

    if (adv0 == utf8.size()) {
        // Single Unicode codepoint
        cw = std::max(1, utf8_codepoint_width(cp0));
    } else {
        // Multi-codepoint grapheme cluster (ZWJ emoji, combining diacritics, VS16, etc.)
        uint32_t g_cp = 0;
        bool multi = false;
        utf8_next_grapheme(utf8, 0, g_cp, cw, multi);
        cw = std::max(1, cw);
        uint32_t ghash = 0;
        glyph = back_pool_.intern(utf8, ghash);
        attrs |= ATTR_GRAPHEME;
        extra = (link_hash == 0u) ? ghash : (ghash ^ (link_hash * 2654435761u));
    }

    if (cw == 2 && x + 1 < w_) {
        attrs |= ATTR_WIDE_LEAD;
    }

    c.glyph   = glyph;
    c.fg      = fg_p;
    c.bg      = bg_p;
    c.ul      = ul;
    c.attrs   = attrs;
    c.link_id = link_id;
    c.extra   = extra;

    if (cw == 2 && x + 1 < w_) {
        Cell& cont = back_[idx(x + 1, y)];
        if (cont.is_wide_lead() && x + 2 < w_) {
            clear_orphan_wide(x + 1, y);
        }
        cont.glyph   = 0u;
        cont.fg      = fg_p;
        cont.bg      = bg_p;
        cont.ul      = ul;
        cont.attrs   = static_cast<uint16_t>((base_attrs & kSgrAttrMask) | ATTR_WIDE_CONT |
                                             (link_id ? static_cast<uint16_t>(ATTR_HYPERLINK) : uint16_t{0}));
        cont.link_id = link_id;
        cont.extra   = link_hash;
    }
}

void Screen::put(int x, int y, const std::string& utf8, Rgb fg, Rgb bg,
                 bool bold, bool dim, bool italic, bool underline) {
    uint16_t attrs = ATTR_NONE;
    if (bold)      attrs |= ATTR_BOLD;
    if (dim)       attrs |= ATTR_DIM;
    if (italic)    attrs |= ATTR_ITALIC;
    if (underline) attrs |= ATTR_UNDERLINE;
    put_utf8_internal(x, y, utf8, Cell::pack_rgb(fg), Cell::pack_rgb(bg), attrs, 0u, 0u, 0u);
}

void Screen::put_codepoint(int x, int y, uint32_t cp, Rgb fg, Rgb bg,
                           uint16_t attrs, uint32_t ul, uint16_t link_id) {
    put_codepoint_packed(x, y, cp, Cell::pack_rgb(fg), Cell::pack_rgb(bg), attrs, ul, link_id);
}

void Screen::put_codepoint_packed(int x, int y, uint32_t cp, uint32_t fg_packed, uint32_t bg_packed,
                                  uint16_t attrs, uint32_t ul, uint16_t link_id) {
    if (x < 0 || y < 0 || x >= w_ || y >= h_) return;
    if (swapped_) sync_back_from_front();

    Cell& c = back_[idx(x, y)];
    if (c.attrs & (ATTR_WIDE_LEAD | ATTR_WIDE_CONT)) {
        clear_orphan_wide(x, y);
    }

    uint16_t clean_attrs = static_cast<uint16_t>(attrs & ~(ATTR_WIDE_CONT | ATTR_GRAPHEME));
    if (link_id != 0) clean_attrs |= ATTR_HYPERLINK;

    const int cw = utf8_codepoint_width(cp);
    if (cw == 2 && x + 1 < w_) {
        clean_attrs |= ATTR_WIDE_LEAD;
    }

    c.glyph   = cp;
    c.fg      = fg_packed;
    c.bg      = bg_packed;
    c.ul      = ul;
    c.attrs   = clean_attrs;
    c.link_id = link_id;
    c.extra   = (link_id != 0) ? fnv1a_32(back_links_.get(link_id)) : 0u;

    if (cw == 2 && x + 1 < w_) {
        Cell& cont = back_[idx(x + 1, y)];
        if (cont.is_wide_lead() && x + 2 < w_) {
            clear_orphan_wide(x + 1, y);
        }
        cont.glyph   = 0u;
        cont.fg      = fg_packed;
        cont.bg      = bg_packed;
        cont.ul      = ul;
        cont.attrs   = static_cast<uint16_t>((clean_attrs & kSgrAttrMask) | ATTR_WIDE_CONT |
                                             (link_id ? static_cast<uint16_t>(ATTR_HYPERLINK) : uint16_t{0}));
        cont.link_id = link_id;
        cont.extra   = c.extra;
    }
}

void Screen::put_cell(int x, int y, const Cell& cell) {
    if (x < 0 || y < 0 || x >= w_ || y >= h_) return;
    if (swapped_) sync_back_from_front();
    back_[idx(x, y)] = cell;
}

void Screen::put_hyperlink(int x, int y, const std::string& utf8, const std::string& uri,
                           Rgb fg, Rgb bg, bool bold, bool dim, bool italic, bool underline) {
    if (x < 0 || y < 0 || x >= w_ || y >= h_) return;
    if (swapped_) sync_back_from_front();

    uint16_t attrs = ATTR_NONE;
    if (bold)      attrs |= ATTR_BOLD;
    if (dim)       attrs |= ATTR_DIM;
    if (italic)    attrs |= ATTR_ITALIC;
    if (underline) attrs |= ATTR_UNDERLINE;

    uint32_t link_hash = 0u;
    uint16_t link_id = back_links_.intern(uri, &link_hash);
    put_utf8_internal(x, y, utf8, Cell::pack_rgb(fg), Cell::pack_rgb(bg),
                      attrs, 0u, link_id, link_hash);
}

int Screen::draw_text(int x, int y, int max_w, const std::string& text,
                      Rgb fg, Rgb bg, bool bold, bool dim,
                      bool italic, bool underline) {
    if (y < 0 || y >= h_ || max_w <= 0 || x >= w_) return 0;
    if (swapped_) sync_back_from_front();

    const uint32_t fg_p = Cell::pack_rgb(fg);
    const uint32_t bg_p = Cell::pack_rgb(bg);
    uint16_t base_attrs = ATTR_NONE;
    if (bold)      base_attrs |= ATTR_BOLD;
    if (dim)       base_attrs |= ATTR_DIM;
    if (italic)    base_attrs |= ATTR_ITALIC;
    if (underline) base_attrs |= ATTR_UNDERLINE;

    Cell* row = back_.data() + static_cast<size_t>(y) * static_cast<size_t>(w_);
    const std::string_view sv(text);
    int col = 0;
    size_t i = 0;

    while (i < sv.size() && col < max_w && (x + col) < w_) {
        const char ch = sv[i];
        if (ch == '\n' || ch == '\r') break;
        if (ch == '\t') {
            int spaces = std::min(2, max_w - col);
            for (int s = 0; s < spaces && (x + col) < w_; ++s) {
                const int cx = x + col;
                if (cx >= 0) {
                    Cell& c = row[cx];
                    if (c.attrs & (ATTR_WIDE_LEAD | ATTR_WIDE_CONT)) clear_orphan_wide(cx, y);
                    c.glyph   = 0x20u;
                    c.fg      = fg_p;
                    c.bg      = bg_p;
                    c.ul      = 0u;
                    c.attrs   = base_attrs;
                    c.link_id = 0u;
                    c.extra   = 0u;
                }
                ++col;
            }
            ++i;
            continue;
        }

        // Ultra-fast ASCII path when current and next byte are plain ASCII
        const unsigned char b0 = static_cast<unsigned char>(ch);
        if (b0 < 0x80u && (i + 1 >= sv.size() || static_cast<unsigned char>(sv[i + 1]) < 0x80u)) {
            if (b0 >= 0x20u && b0 != 0x7Fu) {
                const int cx = x + col;
                if (cx >= 0) {
                    Cell& c = row[cx];
                    if (c.attrs & (ATTR_WIDE_LEAD | ATTR_WIDE_CONT)) clear_orphan_wide(cx, y);
                    c.glyph   = b0;
                    c.fg      = fg_p;
                    c.bg      = bg_p;
                    c.ul      = 0u;
                    c.attrs   = base_attrs;
                    c.link_id = 0u;
                    c.extra   = 0u;
                }
                ++col;
            }
            ++i;
            continue;
        }

        uint32_t cp = 0;
        int cw = 0;
        bool is_multi = false;
        size_t adv = utf8_next_grapheme(sv, i, cp, cw, is_multi);
        if (adv == 0) break;
        if (cw == 0) {
            i += adv;
            continue;
        }
        if (col + cw > max_w || (x + col + cw) > w_) {
            break;
        }

        const int cx = x + col;
        if (cx >= 0) {
            Cell& c = row[cx];
            if (c.attrs & (ATTR_WIDE_LEAD | ATTR_WIDE_CONT)) clear_orphan_wide(cx, y);

            uint16_t attrs = base_attrs;
            uint32_t glyph = cp;
            uint32_t extra = 0u;
            if (is_multi) {
                glyph = back_pool_.intern(sv.substr(i, adv), extra);
                attrs |= ATTR_GRAPHEME;
            }
            if (cw == 2 && (cx + 1) < w_) {
                attrs |= ATTR_WIDE_LEAD;
            }

            c.glyph   = glyph;
            c.fg      = fg_p;
            c.bg      = bg_p;
            c.ul      = 0u;
            c.attrs   = attrs;
            c.link_id = 0u;
            c.extra   = extra;

            if (cw == 2 && (cx + 1) < w_) {
                Cell& cont = row[cx + 1];
                if (cont.is_wide_lead() && (cx + 2) < w_) clear_orphan_wide(cx + 1, y);
                cont.glyph   = 0u;
                cont.fg      = fg_p;
                cont.bg      = bg_p;
                cont.ul      = 0u;
                cont.attrs   = static_cast<uint16_t>(base_attrs | ATTR_WIDE_CONT);
                cont.link_id = 0u;
                cont.extra   = 0u;
            }
        }
        col += cw;
        i += adv;
    }
    return col;
}

int Screen::draw_hyperlink(int x, int y, int max_w, const std::string& text, const std::string& uri,
                           Rgb fg, Rgb bg, bool bold, bool dim, bool italic, bool underline) {
    if (y < 0 || y >= h_ || max_w <= 0 || x >= w_) return 0;
    if (swapped_) sync_back_from_front();

    uint32_t link_hash = 0u;
    uint16_t link_id = back_links_.intern(uri, &link_hash);
    const uint32_t fg_p = Cell::pack_rgb(fg);
    const uint32_t bg_p = Cell::pack_rgb(bg);
    uint16_t base_attrs = ATTR_NONE;
    if (bold)      base_attrs |= ATTR_BOLD;
    if (dim)       base_attrs |= ATTR_DIM;
    if (italic)    base_attrs |= ATTR_ITALIC;
    if (underline) base_attrs |= ATTR_UNDERLINE;
    if (link_id)   base_attrs |= ATTR_HYPERLINK;

    const std::string_view sv(text);
    int col = 0;
    size_t i = 0;
    while (i < sv.size() && col < max_w && (x + col) < w_) {
        if (sv[i] == '\n' || sv[i] == '\r') break;
        uint32_t cp = 0;
        int cw = 0;
        bool is_multi = false;
        size_t adv = utf8_next_grapheme(sv, i, cp, cw, is_multi);
        if (adv == 0) break;
        if (cw == 0) {
            i += adv;
            continue;
        }
        if (col + cw > max_w || (x + col + cw) > w_) break;
        if (x + col >= 0) {
            put_utf8_internal(x + col, y, sv.substr(i, adv), fg_p, bg_p,
                              base_attrs, 0u, link_id, link_hash);
        }
        col += cw;
        i += adv;
    }
    return col;
}

void Screen::fill_rect(int x, int y, int w, int h, Rgb bg, Rgb fg,
                       const std::string& fill_utf8) {
    if (w <= 0 || h <= 0) return;
    if (swapped_) sync_back_from_front();

    const int x0 = std::max(0, x);
    const int y0 = std::max(0, y);
    const int x1 = std::min(w_, x + w);
    const int y1 = std::min(h_, y + h);
    if (x0 >= x1 || y0 >= y1) return;

    // Fast path for single codepoint width-1 fill (99.9% of calls, e.g. " ")
    uint32_t cp = 0x20u;
    bool fast_single = fill_utf8.empty();
    if (!fast_single) {
        size_t adv = utf8_next_codepoint(fill_utf8, 0, cp);
        if (adv == fill_utf8.size() && utf8_codepoint_width(cp) == 1) {
            fast_single = true;
        }
    }

    if (fast_single) {
        Cell tpl;
        tpl.glyph   = cp;
        tpl.fg      = Cell::pack_rgb(fg);
        tpl.bg      = Cell::pack_rgb(bg);
        tpl.ul      = 0u;
        tpl.attrs   = ATTR_NONE;
        tpl.link_id = 0u;
        tpl.extra   = 0u;
        for (int row = y0; row < y1; ++row) {
            Cell* dst = back_.data() + static_cast<size_t>(row) * static_cast<size_t>(w_);
            if (x0 > 0 && dst[x0].is_continuation()) clear_orphan_wide(x0, row);
            if (x1 < w_ && dst[x1 - 1].is_wide_lead()) clear_orphan_wide(x1 - 1, row);
            std::fill(dst + x0, dst + x1, tpl);
        }
        return;
    }

    const uint32_t fg_p = Cell::pack_rgb(fg);
    const uint32_t bg_p = Cell::pack_rgb(bg);
    for (int row = y0; row < y1; ++row) {
        for (int col = x0; col < x1; ++col) {
            put_utf8_internal(col, row, fill_utf8, fg_p, bg_p, ATTR_NONE, 0u, 0u, 0u);
        }
    }
}

void Screen::draw_hline(int x, int y, int w, const std::string& ch, Rgb fg, Rgb bg) {
    if (y < 0 || y >= h_ || w <= 0) return;
    if (swapped_) sync_back_from_front();
    const int x0 = std::max(0, x);
    const int x1 = std::min(w_, x + w);
    const uint32_t fg_p = Cell::pack_rgb(fg);
    const uint32_t bg_p = Cell::pack_rgb(bg);
    for (int col = x0; col < x1; ++col) {
        put_utf8_internal(col, y, ch, fg_p, bg_p, ATTR_NONE, 0u, 0u, 0u);
    }
}

void Screen::draw_vline(int x, int y, int h, const std::string& ch, Rgb fg, Rgb bg) {
    if (x < 0 || x >= w_ || h <= 0) return;
    if (swapped_) sync_back_from_front();
    const int y0 = std::max(0, y);
    const int y1 = std::min(h_, y + h);
    const uint32_t fg_p = Cell::pack_rgb(fg);
    const uint32_t bg_p = Cell::pack_rgb(bg);
    for (int row = y0; row < y1; ++row) {
        put_utf8_internal(x, row, ch, fg_p, bg_p, ATTR_NONE, 0u, 0u, 0u);
    }
}

void Screen::draw_box(int x, int y, int w, int h, const std::string& title,
                      Rgb border_fg, Rgb title_fg, Rgb bg, bool title_bold) {
    if (w < 2 || h < 2) return;
    fill_rect(x, y, w, h, bg, title_fg);
    put(x,         y,         "┌", border_fg, bg);
    put(x + w - 1, y,         "┐", border_fg, bg);
    put(x,         y + h - 1, "└", border_fg, bg);
    put(x + w - 1, y + h - 1, "┘", border_fg, bg);
    draw_hline(x + 1, y,         w - 2, "─", border_fg, bg);
    draw_hline(x + 1, y + h - 1, w - 2, "─", border_fg, bg);
    draw_vline(x,         y + 1, h - 2, "│", border_fg, bg);
    draw_vline(x + w - 1, y + 1, h - 2, "│", border_fg, bg);

    if (!title.empty() && w >= 6) {
        std::string padded = " " + utf8_truncate(title, w - 5) + " ";
        draw_text(x + 2, y, w - 3, padded, title_fg, bg, title_bold, false);
    }
}

std::string Screen::cell_utf8(int x, int y) const {
    if (w_ <= 0 || h_ <= 0) return {};
    const auto& buf  = swapped_ ? front_ : back_;
    const auto& pool = swapped_ ? front_pool_ : back_pool_;
    const Cell& c = buf[idx(std::clamp(x, 0, w_ - 1), std::clamp(y, 0, h_ - 1))];
    if (c.is_continuation()) return {};
    if (c.is_grapheme()) return std::string(pool.get(c.glyph));
    std::string s;
    utf8_append_codepoint(s, c.glyph);
    return s;
}

void Screen::highlight_cell(int x, int y, Rgb fg, Rgb bg) {
    if (x < 0 || y < 0 || x >= w_ || y >= h_) return;
    if (swapped_) sync_back_from_front();
    Cell& c = back_[idx(x, y)];
    c.fg = Cell::pack_rgb(fg);
    c.bg = Cell::pack_rgb(bg);
}

std::string Screen::extract_selection_text(int x0, int y0, int x1, int y1,
                                           int bx, int by, int bw, int bh) const {
    if (w_ <= 0 || h_ <= 0 || bw <= 0 || bh <= 0) return {};
    const int min_x = std::clamp(bx, 0, w_ - 1);
    const int max_x = std::clamp(bx + bw - 1, 0, w_ - 1);
    const int min_y = std::clamp(by, 0, h_ - 1);
    const int max_y = std::clamp(by + bh - 1, 0, h_ - 1);

    int sx = std::clamp(x0, min_x, max_x);
    int sy = std::clamp(y0, min_y, max_y);
    int ex = std::clamp(x1, min_x, max_x);
    int ey = std::clamp(y1, min_y, max_y);
    if (sy > ey || (sy == ey && sx > ex)) {
        std::swap(sx, ex);
        std::swap(sy, ey);
    }

    std::string out;
    for (int y = sy; y <= ey; ++y) {
        const int row_x0 = (y == sy) ? sx : min_x;
        const int row_x1 = (y == ey) ? ex : max_x;
        std::string line;
        for (int x = row_x0; x <= row_x1; ++x) {
            std::string ch = cell_utf8(x, y);
            if (!ch.empty()) line += ch;
        }
        while (!line.empty() && line.back() == ' ') {
            line.pop_back();
        }
        if (y > sy) out.push_back('\n');
        out += line;
    }
    // Trim leading/trailing blank lines if selection dragged past empty padding
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) {
        out.pop_back();
    }
    return out;
}

std::string Screen::cell_hyperlink(int x, int y) const {
    if (w_ <= 0 || h_ <= 0) return {};
    const auto& buf   = swapped_ ? front_ : back_;
    const auto& links = swapped_ ? front_links_ : back_links_;
    const Cell& c = buf[idx(std::clamp(x, 0, w_ - 1), std::clamp(y, 0, h_ - 1))];
    if (!c.has_hyperlink()) return {};
    return std::string(links.get(c.link_id));
}

std::string Screen::flush_diff() {
    if (w_ <= 0 || h_ <= 0) return {};

    // Fast O(1) exit when nothing was modified since previous flush
    if (swapped_ && !force_full_redraw_ && !ime_dirty()) {
        return {};
    }
    if (swapped_) {
        sync_back_from_front();
    }

    std::string out;
    bool emitted_any = false;

    auto ensure_started = [&]() {
        if (!emitted_any) {
            out.reserve(force_full_redraw_
                            ? static_cast<size_t>(w_) * static_cast<size_t>(h_) * 12u + 64u
                            : 1024u);
            if (sync_output_) {
                out.append("\x1b[?2026h", 8);
            }
            // Disable DECAWM auto-wrap during frame paint so writing to the bottom-right corner
            // (or any wide glyph near the right margin) can NEVER scroll the alternate screen up!
            out.append("\x1b[?7l", 5);
            emitted_any = true;
        }
    };

    int cur_x = -1;
    int cur_y = -1;
    bool has_style = false;
    uint32_t last_fg = 0u;
    uint32_t last_bg = 0u;
    uint32_t last_ul = 0u;
    uint16_t last_sgr_attrs = 0u;
    uint16_t active_link_id = 0u;

    const size_t row_bytes = static_cast<size_t>(w_) * sizeof(Cell);

    for (int y = 0; y < h_; ++y) {
        const Cell* back_row  = back_.data()  + static_cast<size_t>(y) * static_cast<size_t>(w_);
        const Cell* front_row = front_.data() + static_cast<size_t>(y) * static_cast<size_t>(w_);

        // Row-level O(w) memcmp fast skip (0 implicit padding guaranteed by static_assert)
        if (!force_full_redraw_ && std::memcmp(back_row, front_row, row_bytes) == 0) {
            continue;
        }

        for (int x = 0; x < w_; ++x) {
            const Cell& b = back_row[x];
            if (!force_full_redraw_ && b == front_row[x]) {
                continue;
            }
            if (b.is_continuation()) {
                continue;
            }

            ensure_started();

            const uint16_t b_link = b.has_hyperlink() ? b.link_id : 0u;

            // Close active OSC 8 hyperlink before cursor jump or link change
            if (active_link_id != 0u && b_link != active_link_id) {
                out.append("\x1b]8;;\x1b\\", 7);
                active_link_id = 0u;
            }

            char seq[192];
            char* p = seq;

            // Cursor positioning (1-based CUP) only when cursor isn't already at (x, y)
            if (cur_y != y || cur_x != x) {
                p = append_lit(p, "\x1b[", 2);
                p = append_u32(p, static_cast<uint32_t>(y + 1));
                *p++ = ';';
                p = append_u32(p, static_cast<uint32_t>(x + 1));
                *p++ = 'H';
                cur_x = x;
                cur_y = y;
            }

            // Coalesced SGR attribute & color diff using std::to_chars (zero snprintf)
            const uint16_t b_sgr = static_cast<uint16_t>(b.attrs & kSgrAttrMask);
            const bool style_changed = !has_style ||
                                       b_sgr != last_sgr_attrs ||
                                       b.fg != last_fg ||
                                       b.bg != last_bg ||
                                       b.ul != last_ul;
            if (style_changed) {
                const bool need_reset = has_style &&
                                        (((last_sgr_attrs & ~b_sgr) != 0u) ||
                                         (last_ul != 0u && b.ul == 0u));

                const uint16_t emit_attrs = (!has_style || need_reset)
                                                ? b_sgr
                                                : static_cast<uint16_t>(b_sgr & ~last_sgr_attrs);
                const bool emit_ul_style = (b.ul_style() != UL_NONE) &&
                                           (!has_style || need_reset || b.ul_style() != static_cast<UnderlineStyle>((last_ul >> 24) & 0xFFu));

                // 1. Coalesce reset + all text attributes into a single CSI ... m sequence
                if (need_reset || emit_attrs != 0u || emit_ul_style) {
                    p = append_lit(p, "\x1b[", 2);
                    bool first_param = true;
                    auto push_sep = [&]() {
                        if (!first_param) *p++ = ';';
                        first_param = false;
                    };
                    if (need_reset) {
                        push_sep();
                        *p++ = '0';
                    }
                    if (emit_attrs & ATTR_BOLD)   { push_sep(); *p++ = '1'; }
                    if (emit_attrs & ATTR_DIM)    { push_sep(); *p++ = '2'; }
                    if (emit_attrs & ATTR_ITALIC) { push_sep(); *p++ = '3'; }
                    if (emit_ul_style) {
                        push_sep();
                        *p++ = '4';
                        *p++ = ':';
                        *p++ = static_cast<char>('0' + static_cast<uint8_t>(b.ul_style()));
                    } else if (emit_attrs & ATTR_UNDERCURL) {
                        push_sep();
                        p = append_lit(p, "4:3", 3);
                    } else if (emit_attrs & ATTR_UNDERLINE) {
                        push_sep();
                        *p++ = '4';
                    }
                    if (emit_attrs & ATTR_BLINK)   { push_sep(); *p++ = '5'; }
                    if (emit_attrs & ATTR_REVERSE) { push_sep(); *p++ = '7'; }
                    if (emit_attrs & ATTR_STRIKE)  { push_sep(); *p++ = '9'; }
                    *p++ = 'm';
                }

                // 2. Foreground color
                if (!has_style || need_reset || b.fg != last_fg) {
                    const ColorMode mode = Cell::color_mode(b.fg);
                    if (mode == COLOR_RGB) {
                        p = append_lit(p, "\x1b[38;2;", 7);
                        p = append_u32(p, (b.fg >> 16) & 0xFFu); *p++ = ';';
                        p = append_u32(p, (b.fg >> 8)  & 0xFFu); *p++ = ';';
                        p = append_u32(p,  b.fg        & 0xFFu); *p++ = 'm';
                    } else if (mode == COLOR_INDEXED) {
                        p = append_lit(p, "\x1b[38;5;", 7);
                        p = append_u32(p, b.fg & 0xFFu); *p++ = 'm';
                    } else {
                        p = append_lit(p, "\x1b[39m", 5);
                    }
                }

                // 3. Background color
                if (!has_style || need_reset || b.bg != last_bg) {
                    const ColorMode mode = Cell::color_mode(b.bg);
                    if (mode == COLOR_RGB) {
                        p = append_lit(p, "\x1b[48;2;", 7);
                        p = append_u32(p, (b.bg >> 16) & 0xFFu); *p++ = ';';
                        p = append_u32(p, (b.bg >> 8)  & 0xFFu); *p++ = ';';
                        p = append_u32(p,  b.bg        & 0xFFu); *p++ = 'm';
                    } else if (mode == COLOR_INDEXED) {
                        p = append_lit(p, "\x1b[48;5;", 7);
                        p = append_u32(p, b.bg & 0xFFu); *p++ = 'm';
                    } else {
                        p = append_lit(p, "\x1b[49m", 5);
                    }
                }

                // 4. Underline color (when set)
                if ((b.ul & 0x00FFFFFFu) != 0u && (!has_style || need_reset || (b.ul & 0x00FFFFFFu) != (last_ul & 0x00FFFFFFu))) {
                    p = append_lit(p, "\x1b[58;2;", 7);
                    p = append_u32(p, (b.ul >> 16) & 0xFFu); *p++ = ';';
                    p = append_u32(p, (b.ul >> 8)  & 0xFFu); *p++ = ';';
                    p = append_u32(p,  b.ul        & 0xFFu); *p++ = 'm';
                }

                has_style = true;
                last_sgr_attrs = b_sgr;
                last_fg = b.fg;
                last_bg = b.bg;
                last_ul = b.ul;
            }

            if (p != seq) {
                out.append(seq, static_cast<size_t>(p - seq));
            }

            // Open OSC 8 hyperlink if needed
            if (b_link != 0u && b_link != active_link_id) {
                std::string_view uri = back_links_.get(b_link);
                if (!uri.empty()) {
                    out.append("\x1b]8;;", 5);
                    out.append(uri.data(), uri.size());
                    out.append("\x1b\\", 2);
                    active_link_id = b_link;
                }
            }

            // Emit glyph (zero-allocation single codepoint or GraphemePool view)
            if (b.is_grapheme()) {
                std::string_view g = back_pool_.get(b.glyph);
                if (!g.empty()) {
                    out.append(g.data(), g.size());
                } else {
                    out.push_back(' ');
                }
            } else {
                utf8_append_codepoint(out, b.glyph);
            }

            int cw = 1;
            if (b.is_wide_lead() || (x + 1 < w_ && back_row[x + 1].is_continuation())) {
                cw = 2;
            }
            // Force explicit CUP positioning after any non-ASCII/wide/grapheme glyph so terminal-specific
            // Unicode width quirks can NEVER cause horizontal column drift on the rest of the row.
            if (b.is_grapheme() || b.glyph >= 0x80u || cw > 1) {
                cur_x = -1;
            } else {
                cur_x += cw;
            }
        }
    }

    if (active_link_id != 0u) {
        out.append("\x1b]8;;\x1b\\", 7);
    }

    if (emitted_any) {
        out.append("\x1b[0m", 4);
    }

    // IME cursor positioning (CURSOR_MARKER) at end of frame
    if (ime_dirty() || (emitted_any && ime_visible_)) {
        ensure_started();
        if (ime_visible_) {
            char cbuf[48];
            char* cp = cbuf;
            const int ix = std::clamp(ime_x_, 0, w_ - 1);
            const int iy = std::clamp(ime_y_, 0, h_ - 1);
            cp = append_lit(cp, "\x1b[", 2);
            cp = append_u32(cp, static_cast<uint32_t>(iy + 1));
            *cp++ = ';';
            cp = append_u32(cp, static_cast<uint32_t>(ix + 1));
            cp = append_lit(cp, "H\x1b[?25h", 7);
            out.append(cbuf, static_cast<size_t>(cp - cbuf));
        } else if (last_ime_visible_) {
            out.append("\x1b[?25l", 6);
        }
        last_ime_visible_ = ime_visible_;
        last_ime_x_ = ime_x_;
        last_ime_y_ = ime_y_;
    }

    if (emitted_any) {
        out.append("\x1b[?7h", 5);
        if (sync_output_) {
            out.append("\x1b[?2026l", 8);
        }
    }

    // O(1) double-buffer swap (zero deep copy!)
    std::swap(front_, back_);
    std::swap(front_pool_, back_pool_);
    std::swap(front_links_, back_links_);
    swapped_ = true;
    force_full_redraw_ = false;
    return out;
}

std::string Screen::render_plain_text() const {
    if (w_ <= 0 || h_ <= 0) return {};
    const auto& buf  = swapped_ ? front_ : back_;
    const auto& pool = swapped_ ? front_pool_ : back_pool_;

    std::string out;
    out.reserve(static_cast<size_t>((w_ + 1) * h_));
    for (int y = 0; y < h_; ++y) {
        const Cell* row = buf.data() + static_cast<size_t>(y) * static_cast<size_t>(w_);
        for (int x = 0; x < w_; ++x) {
            const Cell& c = row[x];
            if (c.is_continuation()) continue;
            if (c.is_grapheme()) {
                std::string_view g = pool.get(c.glyph);
                if (!g.empty()) out.append(g.data(), g.size());
                else out.push_back(' ');
            } else {
                utf8_append_codepoint(out, c.glyph);
            }
        }
        if (y + 1 < h_) out.push_back('\n');
    }
    return out;
}

// ---------------------------------------------------------------------------
// Terminal
// ---------------------------------------------------------------------------

std::atomic<bool> Terminal::winch_flag_{false};

Terminal::~Terminal() { leave_raw_mode(); }

void Terminal::install_winch_handler() {
#ifndef _WIN32
    struct sigaction sa{};
    sa.sa_handler = &Terminal::on_sigwinch;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGWINCH, &sa, nullptr);
#endif
}

std::string Terminal::format_osc52_copy(std::string_view utf8) {
    static constexpr char kB64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(8u + ((utf8.size() + 2u) / 3u) * 4u);
    out.append("\x1b]52;c;", 7);

    size_t i = 0;
    while (i + 3u <= utf8.size()) {
        uint32_t v = (static_cast<uint32_t>(static_cast<unsigned char>(utf8[i])) << 16) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(utf8[i + 1])) << 8) |
                      static_cast<uint32_t>(static_cast<unsigned char>(utf8[i + 2]));
        out.push_back(kB64[(v >> 18) & 0x3Fu]);
        out.push_back(kB64[(v >> 12) & 0x3Fu]);
        out.push_back(kB64[(v >> 6)  & 0x3Fu]);
        out.push_back(kB64[ v        & 0x3Fu]);
        i += 3u;
    }

    const size_t rem = utf8.size() - i;
    if (rem == 1u) {
        uint32_t v = static_cast<uint32_t>(static_cast<unsigned char>(utf8[i])) << 16;
        out.push_back(kB64[(v >> 18) & 0x3Fu]);
        out.push_back(kB64[(v >> 12) & 0x3Fu]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2u) {
        uint32_t v = (static_cast<uint32_t>(static_cast<unsigned char>(utf8[i])) << 16) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(utf8[i + 1])) << 8);
        out.push_back(kB64[(v >> 18) & 0x3Fu]);
        out.push_back(kB64[(v >> 12) & 0x3Fu]);
        out.push_back(kB64[(v >> 6)  & 0x3Fu]);
        out.push_back('=');
    }

    out.push_back('\x07');
    return out;
}

bool Terminal::parse_kitty_probe_response(std::string_view resp, int& out_flags) noexcept {
    out_flags = 0;
    size_t pos = 0;
    while (pos < resp.size()) {
        size_t esc = resp.find("\x1b[?", pos);
        if (esc == std::string_view::npos) return false;
        size_t i = esc + 3;
        size_t start = i;
        while (i < resp.size() && resp[i] >= '0' && resp[i] <= '9') ++i;
        if (i > start && i < resp.size() && resp[i] == 'u') {
            int flags = 0;
            if (parse_int_sv(resp.substr(start, i - start), flags)) {
                out_flags = flags;
                return true;
            }
        }
        pos = esc + 3;
    }
    return false;
}

bool Terminal::negotiate_kitty_keyboard(int timeout_ms) {
    kitty_kbd_active_ = false;
#ifdef _WIN32
    (void)timeout_ms;
    return false;
#else
    if (!raw_active_ || !isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return false;

    // Send Kitty query (\x1b[?u) followed by DA1 (\x1b[c) sentinel so non-Kitty terminals respond quickly.
    write_all("\x1b[?u\x1b[c");

    std::string reply;
    reply.reserve(64);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));

    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        int remain_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        if (remain_ms <= 0) remain_ms = 1;

        struct pollfd pfd{};
        pfd.fd = STDIN_FILENO;
        pfd.events = POLLIN;
        int rc = ::poll(&pfd, 1, remain_ms);
        if (rc <= 0 || !(pfd.revents & POLLIN)) break;

        char tmp[256];
        ssize_t n = ::read(STDIN_FILENO, tmp, sizeof(tmp));
        if (n <= 0) break;
        reply.append(tmp, static_cast<size_t>(n));

        // Stop as soon as DA1 terminator ('c') arrives
        if (reply.find('c') != std::string::npos) break;
    }

    int flags = 0;
    bool kitty_ok = parse_kitty_probe_response(reply, flags);

    // Drain any trailing bytes (e.g. delayed DA1 / Kitty response) for up to 15ms so
    // startup terminal replies never leak into stdin as bogus keystrokes.
    const auto drain_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(15);
    while (std::chrono::steady_clock::now() < drain_until) {
        struct pollfd dpfd{};
        dpfd.fd = STDIN_FILENO;
        dpfd.events = POLLIN;
        if (::poll(&dpfd, 1, 5) <= 0 || !(dpfd.revents & POLLIN)) break;
        char dtmp[256];
        ssize_t dn = ::read(STDIN_FILENO, dtmp, sizeof(dtmp));
        if (dn <= 0) break;
        if (!kitty_ok) {
            reply.append(dtmp, static_cast<size_t>(dn));
            kitty_ok = parse_kitty_probe_response(reply, flags);
        }
    }

    if (kitty_ok) {
        write_all("\x1b[>1u");
        kitty_kbd_active_ = true;
        return true;
    }
    return false;
#endif
}

void Terminal::set_mouse_hover(bool enabled) {
    if (mouse_hover_enabled_ == enabled) return;
    mouse_hover_enabled_ = enabled;
    if (raw_active_) {
        write_all(enabled ? "\x1b[?1003h" : "\x1b[?1003l");
    }
}

std::string Terminal::build_enter_sequences() const {
    std::string seq;
    seq.reserve(96);
    if (use_alt_screen_) {
        seq += "\x1b[?1049h";
    }
    // Hide cursor + SGR 1006 mouse tracking (click/wheel/drag) + Bracketed Paste Mode
    seq += "\x1b[?25l\x1b[?1000h\x1b[?1002h\x1b[?1006h\x1b[?2004h";
    if (mouse_hover_enabled_) {
        seq += "\x1b[?1003h";
    }
    if (inband_resize_enabled_) {
        seq += "\x1b[?2048h";
    }
    return seq;
}

std::string Terminal::build_leave_sequences() const {
    std::string seq;
    seq.reserve(96);
    // Always pop Kitty keyboard mode (\x1b[<u), disable DEC 2048, 1003 hover, paste, mouse, show cursor
    seq += "\x1b[<u\x1b[?2048l\x1b[?1003l\x1b[?2004l\x1b[?1006l\x1b[?1002l\x1b[?1000l\x1b[?25h";
    const bool leave_alt = raw_active_ ? alt_screen_active_ : use_alt_screen_;
    if (leave_alt) {
        seq += "\x1b[?1049l";
    }
    seq += "\x1b[0m";
    return seq;
}

bool Terminal::enter_raw_mode() {
    if (raw_active_) return true;
#ifdef _WIN32
    HANDLE hIn  = ::GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hOut = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if (hIn == INVALID_HANDLE_VALUE || hOut == INVALID_HANDLE_VALUE) return false;
    DWORD in_mode = 0, out_mode = 0;
    if (!::GetConsoleMode(hIn, &in_mode) || !::GetConsoleMode(hOut, &out_mode)) return false;

    orig_in_mode_  = static_cast<unsigned long>(in_mode);
    orig_out_mode_ = static_cast<unsigned long>(out_mode);
    orig_in_cp_    = static_cast<unsigned int>(::GetConsoleCP());
    orig_out_cp_   = static_cast<unsigned int>(::GetConsoleOutputCP());

    ::SetConsoleOutputCP(CP_UTF8);
    ::SetConsoleCP(CP_UTF8);

    DWORD new_out = out_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING |
                    DISABLE_NEWLINE_AUTO_RETURN;
    if (!::SetConsoleMode(hOut, new_out)) {
        new_out = out_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
        if (!::SetConsoleMode(hOut, new_out)) return false;
    }

    DWORD new_in = in_mode;
    new_in &= ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT | ENABLE_QUICK_EDIT_MODE);
    new_in |= (ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_WINDOW_INPUT | ENABLE_MOUSE_INPUT | ENABLE_EXTENDED_FLAGS);
    if (!::SetConsoleMode(hIn, new_in)) {
        new_in &= ~ENABLE_VIRTUAL_TERMINAL_INPUT;
        ::SetConsoleMode(hIn, new_in);
    }

    auto [w, h] = get_size();
    last_win_w_ = w;
    last_win_h_ = h;

    raw_active_ = true;
    alt_screen_active_ = use_alt_screen_;
    write_all(build_enter_sequences());
    return true;
#else
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return false;
    if (tcgetattr(STDIN_FILENO, &orig_termios_) != 0) return false;

    termios raw = orig_termios_;
    raw.c_iflag &= ~static_cast<tcflag_t>(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag &= ~static_cast<tcflag_t>(OPOST);
    raw.c_cflag |= static_cast<tcflag_t>(CS8);
    raw.c_lflag &= ~static_cast<tcflag_t>(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN]  = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) return false;

    raw_active_ = true;
    alt_screen_active_ = use_alt_screen_;
    install_winch_handler();
    write_all(build_enter_sequences());
    if (kitty_kbd_requested_) {
        negotiate_kitty_keyboard(25);
    }
    return true;
#endif
}

void Terminal::leave_raw_mode() {
    if (!raw_active_) return;
    write_all(build_leave_sequences());
#ifdef _WIN32
    HANDLE hIn  = ::GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hOut = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut != INVALID_HANDLE_VALUE) ::SetConsoleMode(hOut, static_cast<DWORD>(orig_out_mode_));
    if (hIn != INVALID_HANDLE_VALUE)  ::SetConsoleMode(hIn, static_cast<DWORD>(orig_in_mode_));
    if (orig_out_cp_ != 0) ::SetConsoleOutputCP(orig_out_cp_);
    if (orig_in_cp_ != 0)  ::SetConsoleCP(orig_in_cp_);
#else
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios_);
#endif
    raw_active_ = false;
    alt_screen_active_ = false;
    kitty_kbd_active_ = false;
}

std::pair<int, int> Terminal::get_size() const {
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO csbi{};
    HANDLE hOut = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut != INVALID_HANDLE_VALUE && ::GetConsoleScreenBufferInfo(hOut, &csbi)) {
        int cols = static_cast<int>(csbi.srWindow.Right - csbi.srWindow.Left + 1);
        int rows = static_cast<int>(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
        if (cols > 0 && rows > 0) return {cols, rows};
    }
    return {120, 36};
#else
    struct winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        return {static_cast<int>(ws.ws_col), static_cast<int>(ws.ws_row)};
    }
    return {120, 36};
#endif
}

void Terminal::write_all(const std::string& data) const {
#ifdef _WIN32
    HANDLE hOut = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut == INVALID_HANDLE_VALUE) return;
    size_t off = 0;
    while (off < data.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - off, 65536u));
        DWORD written = 0;
        if (!::WriteFile(hOut, data.data() + off, chunk, &written, nullptr) || written == 0) {
            break;
        }
        off += static_cast<size_t>(written);
    }
#else
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = ::write(STDOUT_FILENO, data.data() + off, data.size() - off);
        if (n > 0) {
            off += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
#endif
}

bool Terminal::is_incomplete_bracketed_paste(const std::string& buf) {
    if (buf.size() < 6 || buf.compare(0, 6, "\x1b[200~") != 0) return false;
    if (buf.size() >= kMaxBracketedPasteBytes + 6) return false;
    return buf.find("\x1b[201~", 6) == std::string::npos;
}

bool Terminal::poll_event(InputEvent& out, int timeout_ms) {
#ifdef _WIN32
    return poll_event_from_fd(0, out, timeout_ms);
#else
    return poll_event_from_fd(STDIN_FILENO, out, timeout_ms);
#endif
}

bool Terminal::poll_event_from_fd(int fd, InputEvent& out, int timeout_ms) {
#ifdef _WIN32
    (void)fd;
    if (!rx_buf_.empty()) {
        size_t consumed = 0;
        out = parse_input_bytes(rx_buf_.data(), rx_buf_.size(), consumed);
        if (consumed > 0) {
            rx_buf_.erase(0, consumed);
            if (out.key != Key::None) return true;
        }
    }

    auto [cur_w, cur_h] = get_size();
    if (last_win_w_ > 0 && last_win_h_ > 0 && (cur_w != last_win_w_ || cur_h != last_win_h_)) {
        last_win_w_ = cur_w;
        last_win_h_ = cur_h;
        out = InputEvent{};
        out.key = Key::Resize;
        out.width = cur_w;
        out.height = cur_h;
        return true;
    }

    HANDLE hIn = ::GetStdHandle(STD_INPUT_HANDLE);
    if (hIn == INVALID_HANDLE_VALUE) return false;

    const DWORD wait_rc = ::WaitForSingleObject(hIn, static_cast<DWORD>(std::max(0, timeout_ms)));
    if (wait_rc != WAIT_OBJECT_0) {
        return false;
    }

    auto drain_console_records = [&](bool& saw_resize) {
        DWORD avail = 0;
        if (!::GetNumberOfConsoleInputEvents(hIn, &avail) || avail == 0) return;
        INPUT_RECORD recs[128];
        DWORD to_read = std::min<DWORD>(avail, 128u);
        DWORD num_read = 0;
        if (!::ReadConsoleInputW(hIn, recs, to_read, &num_read)) return;

        wchar_t high_surrogate = 0;
        for (DWORD i = 0; i < num_read; ++i) {
            const INPUT_RECORD& r = recs[i];
            if (r.EventType == WINDOW_BUFFER_SIZE_EVENT) {
                saw_resize = true;
                continue;
            }
            if (r.EventType == KEY_EVENT && r.Event.KeyEvent.bKeyDown) {
                const wchar_t wc = r.Event.KeyEvent.uChar.UnicodeChar;
                const WORD repeat = std::max<WORD>(1, r.Event.KeyEvent.wRepeatCount);
                if (wc != 0) {
                    if (wc >= 0xD800 && wc <= 0xDBFF) {
                        high_surrogate = wc;
                        continue;
                    }
                    uint32_t cp = static_cast<uint32_t>(wc);
                    if (wc >= 0xDC00 && wc <= 0xDFFF && high_surrogate != 0) {
                        cp = 0x10000u + ((static_cast<uint32_t>(high_surrogate - 0xD800) << 10) |
                                         static_cast<uint32_t>(wc - 0xDC00));
                        high_surrogate = 0;
                    } else {
                        high_surrogate = 0;
                    }
                    for (WORD rep = 0; rep < repeat; ++rep) {
                        utf8_append_codepoint(rx_buf_, cp);
                    }
                }
            }
        }
    };

    bool saw_resize = false;
    drain_console_records(saw_resize);
    if (saw_resize) {
        auto [nw, nh] = get_size();
        last_win_w_ = nw;
        last_win_h_ = nh;
        out = InputEvent{};
        out.key = Key::Resize;
        out.width = nw;
        out.height = nh;
        return true;
    }

    // Brief wait for split VT/CSI/paste chunks
    while (is_incomplete_bracketed_paste(rx_buf_)) {
        if (::WaitForSingleObject(hIn, 120) != WAIT_OBJECT_0) {
            out = InputEvent{};
            out.key = Key::Paste;
            size_t payload_len = std::min(rx_buf_.size() - 6, kMaxBracketedPasteBytes);
            out.text.assign(rx_buf_.data() + 6, payload_len);
            rx_buf_.clear();
            return true;
        }
        bool ignored_resize = false;
        drain_console_records(ignored_resize);
    }

    if (!rx_buf_.empty()) {
        size_t consumed = 0;
        out = parse_input_bytes(rx_buf_.data(), rx_buf_.size(), consumed);
        if (consumed > 0) {
            rx_buf_.erase(0, consumed);
            return out.key != Key::None;
        }
    }
    return false;
#else
    if (winch_flag_.exchange(false)) {
        auto [w, h] = get_size();
        out = InputEvent{};
        out.key = Key::Resize;
        out.width = w;
        out.height = h;
        return true;
    }

    if (!rx_buf_.empty()) {
        size_t consumed = 0;
        out = parse_input_bytes(rx_buf_.data(), rx_buf_.size(), consumed);
        if (consumed > 0) {
            rx_buf_.erase(0, consumed);
            if (out.key != Key::None) return true;
        }
    }

    struct pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    int rc = ::poll(&pfd, 1, timeout_ms);
    if (rc <= 0) {
        if (winch_flag_.exchange(false)) {
            auto [w, h] = get_size();
            out = InputEvent{};
            out.key = Key::Resize;
            out.width = w;
            out.height = h;
            return true;
        }
        return false;
    }

    if (pfd.revents & POLLIN) {
        char tmp[4096];
        ssize_t n = ::read(fd, tmp, sizeof(tmp));
        if (n > 0) {
            rx_buf_.append(tmp, static_cast<size_t>(n));
        }
    }

    // Disambiguate split Escape/CSI/SS3 sequences (wait up to 25ms for trailing bytes
    // before committing a lone ESC or incomplete CSI/SS3 sequence).
    auto is_incomplete_esc = [](const std::string& b) -> bool {
        if (b.empty() || static_cast<unsigned char>(b[0]) != 0x1Bu) return false;
        if (b.size() == 1) return true;
        if (b[1] == 'O') return b.size() < 3;
        if (b[1] == '[') {
            if (b.size() >= 6 && b.compare(0, 6, "\x1b[200~") == 0) return false;
            if (b.size() >= 3 && b[2] == '<') {
                return b.find_first_of("Mm", 3) == std::string::npos && b.size() < 32;
            }
            for (size_t i = 2; i < b.size(); ++i) {
                unsigned char ch = static_cast<unsigned char>(b[i]);
                if (ch >= 0x40u && ch <= 0x7Eu) return false;
            }
            return b.size() < 32;
        }
        return false;
    };
    if (is_incomplete_esc(rx_buf_)) {
        struct pollfd epfd{};
        epfd.fd = fd;
        epfd.events = POLLIN;
        if (::poll(&epfd, 1, 25) > 0 && (epfd.revents & POLLIN)) {
            char tmp[256];
            ssize_t n = ::read(fd, tmp, sizeof(tmp));
            if (n > 0) {
                rx_buf_.append(tmp, static_cast<size_t>(n));
            }
        }
    }

    // Continue accumulating chunked reads while inside Bracketed Paste (\x1b[200~...\x1b[201~)
    while (is_incomplete_bracketed_paste(rx_buf_)) {
        struct pollfd cpfd{};
        cpfd.fd = fd;
        cpfd.events = POLLIN;
        int crc = ::poll(&cpfd, 1, 200);
        if (crc <= 0 || !(cpfd.revents & POLLIN)) {
            out = InputEvent{};
            out.key = Key::Paste;
            size_t payload_len = std::min(rx_buf_.size() - 6, kMaxBracketedPasteBytes);
            out.text.assign(rx_buf_.data() + 6, payload_len);
            rx_buf_.clear();
            return true;
        }
        char tmp[4096];
        size_t room = (kMaxBracketedPasteBytes + 16) > rx_buf_.size()
                          ? std::min(sizeof(tmp), (kMaxBracketedPasteBytes + 16) - rx_buf_.size())
                          : 0;
        if (room == 0) break;
        ssize_t n = ::read(fd, tmp, room);
        if (n > 0) {
            rx_buf_.append(tmp, static_cast<size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            out = InputEvent{};
            out.key = Key::Paste;
            size_t payload_len = std::min(rx_buf_.size() - 6, kMaxBracketedPasteBytes);
            out.text.assign(rx_buf_.data() + 6, payload_len);
            rx_buf_.clear();
            return true;
        }
    }

    if (!rx_buf_.empty()) {
        size_t consumed = 0;
        out = parse_input_bytes(rx_buf_.data(), rx_buf_.size(), consumed);
        if (consumed > 0) {
            rx_buf_.erase(0, consumed);
            return out.key != Key::None;
        }
    }
    return false;
#endif
}

InputEvent Terminal::parse_input_bytes(const char* buf, size_t len, size_t& consumed) {
    InputEvent ev;
    consumed = 0;
    if (!buf || len == 0) return ev;

    unsigned char c0 = static_cast<unsigned char>(buf[0]);

    // Escape sequences
    if (c0 == 0x1Bu) {
        if (len == 1) {
            ev.key = Key::Escape;
            consumed = 1;
            return ev;
        }
        unsigned char c1 = static_cast<unsigned char>(buf[1]);

        // Legacy Alt+Enter: \x1b\r or \x1b\n
        if (c1 == '\r' || c1 == '\n') {
            ev.key = Key::Enter;
            ev.modifiers = MOD_ALT;
            consumed = 2;
            return ev;
        }

        // Legacy Alt+Backspace: \x1b\x7f or \x1b\x08
        if (c1 == 0x7Fu || c1 == 0x08u) {
            ev.key = Key::Backspace;
            ev.modifiers = MOD_ALT;
            consumed = 2;
            return ev;
        }

        // Legacy Alt+1..9: \x1b1 .. \x1b9
        if (c1 >= '1' && c1 <= '9') {
            ev.key = static_cast<Key>(static_cast<uint8_t>(Key::Alt1) + (c1 - '1'));
            ev.modifiers = MOD_ALT;
            ev.text.assign(1, static_cast<char>(c1));
            consumed = 2;
            return ev;
        }

        // SS3 sequences: \x1bOA..D (Application Cursor arrows!), \x1bOP..S (F1-F4),
        // \x1bOH/\x1bOF (Home/End), \x1bOM (Keypad Enter)
        if (c1 == 'O' && len >= 3) {
            consumed = 3;
            switch (buf[2]) {
                case 'A': ev.key = Key::Up;    return ev;
                case 'B': ev.key = Key::Down;  return ev;
                case 'C': ev.key = Key::Right; return ev;
                case 'D': ev.key = Key::Left;  return ev;
                case 'H': ev.key = Key::Home;  return ev;
                case 'F': ev.key = Key::End;   return ev;
                case 'M': ev.key = Key::Enter; return ev;
                case 'P': ev.key = Key::F1;    return ev;
                case 'Q': ev.key = Key::F2;    return ev;
                case 'R': ev.key = Key::F3;    return ev;
                case 'S': ev.key = Key::F4;    return ev;
                default:  ev.key = Key::None;  return ev;
            }
        }

        // CSI sequences: \x1b[...
        if (c1 == '[') {
            // Bracketed Paste Mode: \x1b[200~ <payload> \x1b[201~
            if (len >= 6 && std::memcmp(buf, "\x1b[200~", 6) == 0) {
                const char* close_marker = "\x1b[201~";
                size_t close_pos = std::string::npos;
                for (size_t i = 6; i + 6 <= len; ++i) {
                    if (std::memcmp(buf + i, close_marker, 6) == 0) {
                        close_pos = i;
                        break;
                    }
                }
                if (close_pos != std::string::npos) {
                    ev.key = Key::Paste;
                    size_t payload_len = std::min(close_pos - 6, kMaxBracketedPasteBytes);
                    ev.text.assign(buf + 6, payload_len);
                    consumed = close_pos + 6;
                    return ev;
                }
                if (len >= kMaxBracketedPasteBytes + 6) {
                    ev.key = Key::Paste;
                    ev.text.assign(buf + 6, kMaxBracketedPasteBytes);
                    consumed = len;
                    return ev;
                }
                ev.key = Key::None;
                consumed = 0;
                return ev;
            }

            // SGR 1006 Mouse: \x1b[<Cb;Cx;CyM or \x1b[<Cb;Cx;Cym
            if (len >= 3 && buf[2] == '<') {
                size_t end = 3;
                while (end < len && buf[end] != 'M' && buf[end] != 'm') ++end;
                if (end < len && (buf[end] == 'M' || buf[end] == 'm')) {
                    std::string_view params(buf + 3, end - 3);
                    size_t s1 = params.find(';');
                    size_t s2 = (s1 != std::string_view::npos) ? params.find(';', s1 + 1) : std::string_view::npos;
                    int cb = 0, cx = 1, cy = 1;
                    if (s1 != std::string_view::npos && s2 != std::string_view::npos &&
                        parse_int_sv(params.substr(0, s1), cb) &&
                        parse_int_sv(params.substr(s1 + 1, s2 - s1 - 1), cx) &&
                        parse_int_sv(params.substr(s2 + 1), cy)) {
                        ev.mouse_x = std::max(0, cx - 1);
                        ev.mouse_y = std::max(0, cy - 1);
                        ev.mouse_button = cb & 3;
                        if (cb & 4)  ev.modifiers |= MOD_SHIFT;
                        if (cb & 8)  ev.modifiers |= MOD_ALT;
                        if (cb & 16) ev.modifiers |= MOD_CTRL;

                        if ((cb & 64) != 0) {
                            ev.key = ((cb & 3) == 0) ? Key::MouseWheelUp : Key::MouseWheelDown;
                        } else if (buf[end] == 'm') {
                            ev.key = Key::MouseRelease;
                        } else if ((cb & 32) != 0) {
                            // Motion bit (32): button 3 = hover move without button pressed (1003h)
                            ev.key = ((cb & 3) == 3) ? Key::MouseMove : Key::MouseDrag;
                        } else {
                            ev.key = Key::MouseClick;
                        }
                        consumed = end + 1;
                        return ev;
                    }
                }
                consumed = len;
                return ev;
            }

            // Scan until final CSI byte in 0x40..0x7E
            size_t end = 2;
            while (end < len && (static_cast<unsigned char>(buf[end]) < 0x40u ||
                                 static_cast<unsigned char>(buf[end]) > 0x7Eu)) {
                ++end;
            }
            if (end < len) {
                const char final_ch = buf[end];
                const std::string_view body(buf + 2, end - 2);
                consumed = end + 1;

                if (body.empty()) {
                    switch (final_ch) {
                        case 'A': ev.key = Key::Up;      return ev;
                        case 'B': ev.key = Key::Down;    return ev;
                        case 'C': ev.key = Key::Right;   return ev;
                        case 'D': ev.key = Key::Left;    return ev;
                        case 'H': ev.key = Key::Home;    return ev;
                        case 'F': ev.key = Key::End;     return ev;
                        case 'P': ev.key = Key::F1;      return ev;
                        case 'Q': ev.key = Key::F2;      return ev;
                        case 'R': ev.key = Key::F3;      return ev;
                        case 'S': ev.key = Key::F4;      return ev;
                        case 'Z': ev.key = Key::BackTab; ev.modifiers = MOD_SHIFT; return ev;
                        default:  return ev;
                    }
                }

                // DEC 2048 In-Band Resize: \x1b[48;<rows>;<cols>;<ypix>;<xpix>t
                if (final_ch == 't' && body.size() >= 5 && body.compare(0, 3, "48;") == 0) {
                    std::string_view rest = body.substr(3);
                    size_t s1 = rest.find(';');
                    if (s1 != std::string_view::npos) {
                        size_t s2 = rest.find(';', s1 + 1);
                        std::string_view rows_sv = rest.substr(0, s1);
                        std::string_view cols_sv = (s2 == std::string_view::npos)
                                                       ? rest.substr(s1 + 1)
                                                       : rest.substr(s1 + 1, s2 - s1 - 1);
                        int rows = 0, cols = 0;
                        if (parse_int_sv(rows_sv, rows) && parse_int_sv(cols_sv, cols) &&
                            rows > 0 && cols > 0 &&
                            rows <= kMaxScreenRows && cols <= kMaxScreenCols &&
                            static_cast<uint64_t>(rows) * static_cast<uint64_t>(cols) <=
                                static_cast<uint64_t>(kMaxScreenCells)) {
                            ev.key = Key::Resize;
                            ev.height = rows;
                            ev.width  = cols;
                            return ev;
                        }
                    }
                    return ev;
                }

                // Modified cursor / navigation / F1-F4 keys: \x1b[1;<mod>A/B/C/D/H/F/P/Q/R/S
                if (final_ch == 'A' || final_ch == 'B' || final_ch == 'C' ||
                    final_ch == 'D' || final_ch == 'H' || final_ch == 'F' ||
                    final_ch == 'P' || final_ch == 'Q' || final_ch == 'R' || final_ch == 'S') {
                    size_t semi = body.find(';');
                    if (semi != std::string_view::npos) {
                        uint32_t mod_param = 1;
                        std::string_view mod_sv = body.substr(semi + 1);
                        size_t colon = mod_sv.find(':');
                        if (colon != std::string_view::npos) mod_sv = mod_sv.substr(0, colon);
                        if (parse_uint_sv(mod_sv, mod_param) && mod_param > 0) {
                            ev.modifiers = static_cast<uint8_t>((mod_param - 1u) & 0x0Fu);
                        }
                    }
                    switch (final_ch) {
                        case 'A': ev.key = Key::Up;    return ev;
                        case 'B': ev.key = Key::Down;  return ev;
                        case 'C': ev.key = Key::Right; return ev;
                        case 'D': ev.key = Key::Left;  return ev;
                        case 'H': ev.key = Key::Home;  return ev;
                        case 'F': ev.key = Key::End;   return ev;
                        case 'P': ev.key = Key::F1;    return ev;
                        case 'Q': ev.key = Key::F2;    return ev;
                        case 'R': ev.key = Key::F3;    return ev;
                        case 'S': ev.key = Key::F4;    return ev;
                        default:  return ev;
                    }
                }

                // Tilde sequences (VT220 + xterm modifyOtherKeys)
                if (final_ch == '~') {
                    if (body == "1" || body == "7") { ev.key = Key::Home;     return ev; }
                    if (body == "3")                { ev.key = Key::Delete;   return ev; }
                    if (body == "4" || body == "8") { ev.key = Key::End;      return ev; }
                    if (body == "5")                { ev.key = Key::PageUp;   return ev; }
                    if (body == "6")                { ev.key = Key::PageDown; return ev; }
                    if (body == "11")               { ev.key = Key::F1;       return ev; }
                    if (body == "12")               { ev.key = Key::F2;       return ev; }
                    if (body == "13")               { ev.key = Key::F3;       return ev; }
                    if (body == "14")               { ev.key = Key::F4;       return ev; }
                    if (body == "15")               { ev.key = Key::F5;       return ev; }
                    if (body == "17")               { ev.key = Key::F6;       return ev; }
                    if (body == "18")               { ev.key = Key::F7;       return ev; }
                    if (body == "19")               { ev.key = Key::F8;       return ev; }
                    if (body == "20")               { ev.key = Key::F9;       return ev; }
                    if (body == "21")               { ev.key = Key::F10;      return ev; }
                    if (body == "23")               { ev.key = Key::F11;      return ev; }
                    if (body == "24")               { ev.key = Key::F12;      return ev; }

                    // xterm modifyOtherKeys: \x1b[27;<mod>;<codepoint>~
                    if (body.size() >= 5 && body.compare(0, 3, "27;") == 0) {
                        std::string_view rest = body.substr(3);
                        size_t sep = rest.find(';');
                        uint32_t mod_param = 1, cp = 0;
                        if (sep != std::string_view::npos &&
                            parse_uint_sv(rest.substr(0, sep), mod_param) &&
                            parse_uint_sv(rest.substr(sep + 1), cp)) {
                            const uint8_t mod_bits = (mod_param > 0)
                                                         ? static_cast<uint8_t>((mod_param - 1u) & 0x0Fu)
                                                         : 0u;
                            ev.modifiers = mod_bits;
                            if (cp == 13u) {
                                if (mod_bits == MOD_SHIFT) { ev.key = Key::ShiftEnter; return ev; }
                                if (mod_bits == MOD_CTRL)  { ev.key = Key::CtrlEnter;  return ev; }
                                ev.key = Key::Enter;
                                return ev;
                            }
                            if ((cp == 'P' || cp == 'p') &&
                                (mod_bits & (MOD_CTRL | MOD_SHIFT)) == (MOD_CTRL | MOD_SHIFT)) {
                                ev.key = Key::CtrlShiftP;
                                return ev;
                            }
                            if ((cp == 'C' || cp == 'c') &&
                                (mod_bits & (MOD_CTRL | MOD_SHIFT)) == (MOD_CTRL | MOD_SHIFT)) {
                                ev.key = Key::CtrlShiftC;
                                return ev;
                            }
                        }
                        return ev;
                    }

                    // Modified VT220 key: \x1b[<code>;<mod>~
                    size_t sep = body.find(';');
                    if (sep != std::string_view::npos) {
                        uint32_t code = 0, mod_param = 1;
                        if (parse_uint_sv(body.substr(0, sep), code) &&
                            parse_uint_sv(body.substr(sep + 1), mod_param)) {
                            ev.modifiers = (mod_param > 0)
                                               ? static_cast<uint8_t>((mod_param - 1u) & 0x0Fu)
                                               : 0u;
                            if (code == 3u)      { ev.key = Key::Delete;   return ev; }
                            if (code == 5u)      { ev.key = Key::PageUp;   return ev; }
                            if (code == 6u)      { ev.key = Key::PageDown; return ev; }
                            if (code == 1u || code == 7u) { ev.key = Key::Home; return ev; }
                            if (code == 4u || code == 8u) { ev.key = Key::End;  return ev; }
                            if (code == 11u)     { ev.key = Key::F1;       return ev; }
                            if (code == 12u)     { ev.key = Key::F2;       return ev; }
                            if (code == 13u)     { ev.key = Key::F3;       return ev; }
                            if (code == 14u)     { ev.key = Key::F4;       return ev; }
                            if (code == 15u)     { ev.key = Key::F5;       return ev; }
                            if (code == 17u)     { ev.key = Key::F6;       return ev; }
                            if (code == 18u)     { ev.key = Key::F7;       return ev; }
                            if (code == 19u)     { ev.key = Key::F8;       return ev; }
                            if (code == 20u)     { ev.key = Key::F9;       return ev; }
                            if (code == 21u)     { ev.key = Key::F10;      return ev; }
                            if (code == 23u)     { ev.key = Key::F11;      return ev; }
                            if (code == 24u)     { ev.key = Key::F12;      return ev; }
                        }
                    }
                    return ev;
                }

                // Kitty CSI-u Keyboard Protocol: \x1b[<cp>[:shifted[:base]][;<mods>[:event_type]]u
                if (final_ch == 'u') {
                    size_t semi = body.find(';');
                    std::string_view key_part = (semi == std::string_view::npos) ? body : body.substr(0, semi);
                    std::string_view mod_part = (semi == std::string_view::npos) ? std::string_view{} : body.substr(semi + 1);

                    // Extract primary codepoint and optional :shifted_key
                    size_t kcolon = key_part.find(':');
                    uint32_t cp = 0;
                    uint32_t shifted_cp = 0;
                    if (!parse_uint_sv(kcolon == std::string_view::npos ? key_part : key_part.substr(0, kcolon), cp)) {
                        return ev;
                    }
                    if (kcolon != std::string_view::npos) {
                        std::string_view rest_k = key_part.substr(kcolon + 1);
                        size_t kcolon2 = rest_k.find(':');
                        std::string_view sh_sv = (kcolon2 == std::string_view::npos) ? rest_k : rest_k.substr(0, kcolon2);
                        if (!sh_sv.empty()) {
                            parse_uint_sv(sh_sv, shifted_cp);
                        }
                    }

                    // Extract modifier parameter and optional event type (1=press, 2=repeat, 3=release)
                    uint32_t mod_param = 1u;
                    uint32_t event_type = 1u;
                    if (!mod_part.empty()) {
                        size_t mcolon = mod_part.find(':');
                        std::string_view mp = (mcolon == std::string_view::npos) ? mod_part : mod_part.substr(0, mcolon);
                        if (!mp.empty()) {
                            parse_uint_sv(mp, mod_param);
                        }
                        if (mcolon != std::string_view::npos) {
                            parse_uint_sv(mod_part.substr(mcolon + 1), event_type);
                        }
                    }
                    // Ignore key release events cleanly
                    if (event_type == 3u) {
                        ev.key = Key::None;
                        return ev;
                    }

                    const uint8_t mod_bits = (mod_param > 0u)
                                                 ? static_cast<uint8_t>((mod_param - 1u) & 0x0Fu)
                                                 : 0u;
                    ev.modifiers = mod_bits;

                    // Kitty keypad / functional PUA keys
                    if (cp == 13u || cp == 57414u) {
                        if (mod_bits == MOD_SHIFT) { ev.key = Key::ShiftEnter; return ev; }
                        if (mod_bits == MOD_CTRL)  { ev.key = Key::CtrlEnter;  return ev; }
                        ev.key = Key::Enter;
                        return ev;
                    }
                    if (cp == 57417u) { ev.key = Key::Left;     return ev; }
                    if (cp == 57418u) { ev.key = Key::Right;    return ev; }
                    if (cp == 57419u) { ev.key = Key::Up;       return ev; }
                    if (cp == 57420u) { ev.key = Key::Down;     return ev; }
                    if (cp == 57421u) { ev.key = Key::PageUp;   return ev; }
                    if (cp == 57422u) { ev.key = Key::PageDown; return ev; }
                    if (cp == 57423u) { ev.key = Key::Home;     return ev; }
                    if (cp == 57424u) { ev.key = Key::End;      return ev; }
                    if (cp == 57426u) { ev.key = Key::Delete;   return ev; }
                    if (cp >= 57364u && cp <= 57375u) {
                        ev.key = static_cast<Key>(static_cast<uint8_t>(Key::F1) + (cp - 57364u));
                        return ev;
                    }
                    if (cp == 9u) {
                        ev.key = (mod_bits & MOD_SHIFT) ? Key::BackTab : Key::Tab;
                        return ev;
                    }
                    if (cp == 27u) {
                        ev.key = Key::Escape;
                        return ev;
                    }
                    if (cp == 127u || cp == 8u) {
                        ev.key = Key::Backspace;
                        return ev;
                    }
                    if (cp >= '1' && cp <= '9' && mod_bits == MOD_ALT) {
                        ev.key = static_cast<Key>(static_cast<uint8_t>(Key::Alt1) + (cp - '1'));
                        ev.text.assign(1, static_cast<char>(cp));
                        return ev;
                    }
                    if ((cp == 'P' || cp == 'p') &&
                        (mod_bits & (MOD_CTRL | MOD_SHIFT)) == (MOD_CTRL | MOD_SHIFT)) {
                        ev.key = Key::CtrlShiftP;
                        return ev;
                    }
                    if ((cp == 'C' || cp == 'c') &&
                        (mod_bits & (MOD_CTRL | MOD_SHIFT)) == (MOD_CTRL | MOD_SHIFT)) {
                        ev.key = Key::CtrlShiftC;
                        return ev;
                    }
                    if (mod_bits == MOD_CTRL && cp < 0x80u) {
                        Key ck = map_ctrl_letter(cp, ev.text);
                        if (ck != Key::None) {
                            ev.key = ck;
                            return ev;
                        }
                    }
                    // Ignore unmapped Kitty PUA functional keys (modifiers, media keys, etc.)
                    if (cp >= 0xE000u && cp <= 0xF8FFu) {
                        ev.key = Key::None;
                        return ev;
                    }
                    if (cp >= 0x20u && cp <= 0x10FFFFu) {
                        uint32_t out_cp = cp;
                        if ((mod_bits & (MOD_CTRL | MOD_ALT)) == 0u && (mod_bits & MOD_SHIFT) != 0u) {
                            if (shifted_cp >= 0x20u && shifted_cp <= 0x10FFFFu) {
                                out_cp = shifted_cp;
                            } else if (cp >= 'a' && cp <= 'z') {
                                out_cp = cp - 'a' + 'A';
                            }
                        }
                        ev.key = Key::Char;
                        utf8_append_codepoint(ev.text, out_cp);
                        return ev;
                    }
                    return ev;
                }
                return ev;
            }
        }

        // Legacy Alt+letter (\x1b + ASCII letter) -> Char with MOD_ALT instead of Escape + literal char
        if ((c1 >= 'a' && c1 <= 'z') || (c1 >= 'A' && c1 <= 'Z')) {
            ev.key = Key::Char;
            ev.modifiers = MOD_ALT;
            ev.text.assign(1, static_cast<char>(c1));
            consumed = 2;
            return ev;
        }

        // Fallback: lone Escape
        ev.key = Key::Escape;
        consumed = 1;
        return ev;
    }

    // Control characters
    if (c0 < 0x20u) {
        consumed = 1;
        switch (c0) {
            case 0x01u: ev.key = Key::CtrlA;     return ev;
            case 0x02u: ev.key = Key::CtrlB;     return ev;
            case 0x03u: ev.key = Key::CtrlC;     return ev;
            case 0x04u: ev.key = Key::CtrlD;     return ev;
            case 0x05u: ev.key = Key::CtrlE;     return ev;
            case 0x06u: ev.key = Key::CtrlF;     return ev;
            case 0x07u: ev.key = Key::Char; ev.text.assign(1, static_cast<char>(c0)); return ev;
            case 0x08u: ev.key = Key::Backspace; return ev;
            case 0x09u: ev.key = Key::Tab;       return ev;
            case 0x0Au: ev.key = Key::CtrlJ;     return ev;
            case 0x0Bu: ev.key = Key::CtrlK;     return ev;
            case 0x0Cu: ev.key = Key::CtrlL;     return ev;
            case 0x0Du: ev.key = Key::Enter;     return ev;
            case 0x0Eu: ev.key = Key::CtrlN;     return ev;
            case 0x10u: ev.key = Key::CtrlP;     return ev;
            case 0x11u: ev.key = Key::CtrlQ;     return ev;
            case 0x12u: ev.key = Key::CtrlR;     return ev;
            case 0x13u: ev.key = Key::CtrlS;     return ev;
            case 0x14u: ev.key = Key::CtrlT;     return ev;
            case 0x15u: ev.key = Key::CtrlU;     return ev;
            case 0x16u: ev.key = Key::CtrlV;     return ev;
            case 0x17u: ev.key = Key::CtrlW;     return ev;
            case 0x19u: ev.key = Key::Char; ev.text.assign(1, static_cast<char>(c0)); return ev;
            case 0x1Au: ev.key = Key::CtrlZ;     return ev;
            case 0x1Cu: ev.key = Key::Char; ev.text.assign(1, static_cast<char>(c0)); return ev;
            default:    ev.key = Key::None;      return ev;
        }
    }

    if (c0 == 0x7Fu) {
        ev.key = Key::Backspace;
        consumed = 1;
        return ev;
    }

    // Printable ASCII or multi-byte UTF-8 sequence
    size_t seq_len = 1;
    if ((c0 & 0xE0u) == 0xC0u) seq_len = 2;
    else if ((c0 & 0xF0u) == 0xE0u) seq_len = 3;
    else if ((c0 & 0xF8u) == 0xF0u) seq_len = 4;
    if (seq_len > len) seq_len = len;

    ev.key = Key::Char;
    ev.text.assign(buf, seq_len);
    consumed = seq_len;
    return ev;
}

void Terminal::on_sigwinch(int) {
    winch_flag_.store(true, std::memory_order_relaxed);
}

} // namespace wh::tui
