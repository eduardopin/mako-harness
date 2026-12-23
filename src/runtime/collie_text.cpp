#include "harness/collie_spaces_adapter.hpp"

#include <algorithm>
#include <cmath>

namespace wh {

namespace collie_detail {

namespace {

// Decode one UTF-8 codepoint starting at s[pos], advancing pos.
// Returns U+FFFD on invalid byte sequences.
uint32_t next_utf8_cp(const std::string& s, size_t& pos) {
    unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80u) {
        ++pos;
        return b0;
    }
    if ((b0 & 0xE0u) == 0xC0u && pos + 1 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        if ((b1 & 0xC0u) == 0x80u) {
            pos += 2;
            return ((uint32_t(b0 & 0x1Fu) << 6) | uint32_t(b1 & 0x3Fu));
        }
    } else if ((b0 & 0xF0u) == 0xE0u && pos + 2 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            pos += 3;
            return ((uint32_t(b0 & 0x0Fu) << 12) | (uint32_t(b1 & 0x3Fu) << 6) | uint32_t(b2 & 0x3Fu));
        }
    } else if ((b0 & 0xF8u) == 0xF0u && pos + 3 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
            pos += 4;
            return ((uint32_t(b0 & 0x07u) << 18) | (uint32_t(b1 & 0x3Fu) << 12) |
                    (uint32_t(b2 & 0x3Fu) << 6) | uint32_t(b3 & 0x3Fu));
        }
    }
    ++pos;
    return 0xFFFDu;
}

bool is_forbidden_invisible_cp(uint32_t cp) {
    if (cp == 0x7Fu) return true;
    if (cp >= 0x80u && cp <= 0x9Fu) return true;          // C1 controls
    if (cp == 0x061Cu) return true;                       // Arabic letter mark
    if (cp >= 0x200Bu && cp <= 0x200Fu) return true;      // ZWSP..RLM
    if (cp >= 0x202Au && cp <= 0x202Eu) return true;      // Bidi overrides
    if (cp == 0x2060u) return true;                       // Word joiner
    if (cp >= 0x2066u && cp <= 0x2069u) return true;      // Bidi isolates
    if (cp == 0xFEFFu) return true;                       // BOM
    if (cp >= 0xE0000u && cp <= 0xE007Fu) return true;    // Unicode tags
    return false;
}

} // namespace

std::string utf8_truncate(const std::string& s, size_t max_bytes, bool with_ellipsis) {
    if (s.size() <= max_bytes) return s;
    if (max_bytes == 0) return "";
    size_t cut = max_bytes;
    std::string suffix;
    if (with_ellipsis && max_bytes >= 3) {
        cut = max_bytes - 3;
        suffix = "\xE2\x80\xA6"; // U+2026 '…' (3 bytes UTF-8 per WIRE.md §6)
    }
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return s.substr(0, cut) + suffix;
}

std::string utf8_truncate_chars(const std::string& s, size_t max_chars, bool with_ellipsis) {
    if (max_chars == 0) return "";
    size_t total_cp = 0;
    size_t pos = 0;
    while (pos < s.size()) {
        (void)next_utf8_cp(s, pos);
        ++total_cp;
    }
    if (total_cp <= max_chars) return s;

    const size_t keep = (with_ellipsis && max_chars >= 1) ? (max_chars - 1) : max_chars;
    pos = 0;
    size_t taken = 0;
    while (pos < s.size() && taken < keep) {
        (void)next_utf8_cp(s, pos);
        ++taken;
    }
    return s.substr(0, pos) + (with_ellipsis ? "\xE2\x80\xA6" : "");
}

std::string sanitize_multiline(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    size_t pos = 0;
    while (pos < s.size()) {
        size_t start = pos;
        uint32_t cp = next_utf8_cp(s, pos);
        if (cp < 0x20u) {
            if (cp == '\n' || cp == '\t') {
                out.push_back(static_cast<char>(cp));
            }
            continue;
        }
        if (is_forbidden_invisible_cp(cp)) continue;
        out.append(s, start, pos - start);
    }
    return out;
}

std::string sanitize_singleline(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prev_space = false;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t start = pos;
        uint32_t cp = next_utf8_cp(s, pos);
        if (cp == '\r' || cp == '\n' || cp == '\t' || cp == ' ') {
            if (!out.empty() && !prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
            continue;
        }
        if (cp < 0x20u || is_forbidden_invisible_cp(cp)) continue;
        out.append(s, start, pos - start);
        prev_space = false;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

int clamp_pct(float v) {
    if (!std::isfinite(v)) return 0;
    long r = std::lround(static_cast<double>(v));
    if (r < 0) return 0;
    if (r > 100) return 100;
    return static_cast<int>(r);
}

bool has_markdown_syntax(const std::string& text) {
    if (text.find("```") != std::string::npos) return true;
    if (text.find("**") != std::string::npos)  return true;
    if (text.find('[') != std::string::npos)   return true;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t line_start = pos;
        while (line_start < text.size() && text[line_start] == ' ') ++line_start;
        if (line_start < text.size()) {
            if (text[line_start] == '#') {
                size_t h = line_start;
                while (h < text.size() && text[h] == '#' && (h - line_start) < 6) ++h;
                if (h < text.size() && text[h] == ' ') return true;
            }
            if (text[line_start] == '-' && line_start + 1 < text.size() && text[line_start + 1] == ' ') {
                return true;
            }
        }
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return false;
}

} // namespace collie_detail

} // namespace wh
