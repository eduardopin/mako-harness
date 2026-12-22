#include "tui/widgets.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <string_view>

namespace wh::tui {

std::string format_pacman_track(uint32_t frame, int track_len) {
    int n = std::max(2, track_len);
    int pos = static_cast<int>(frame % static_cast<uint32_t>(n));
    const char* mouth = ((frame & 1u) == 0u) ? "ᗧ" : "c";
    std::string out;
    out.reserve(static_cast<size_t>(n) * 4);
    for (int i = 0; i < n; ++i) {
        if (i > 0) out.push_back(' ');
        if (i < pos) {
            out.push_back(' ');
        } else if (i == pos) {
            out += mouth;
        } else {
            out += "·";
        }
    }
    return out;
}

namespace {

std::string format_live_phase_label(const LiveActivityState& live) {
    if (live.phase.empty()) return "PROCESSANDO...";
    std::string up = live.phase;
    for (char& ch : up) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    if (up == "TOOL" && !live.active_tool.empty()) {
        return "TOOL: " + live.active_tool;
    }
    if (!live.phase_detail.empty()) return up + " " + live.phase_detail;
    if (up.size() < 3 || up.compare(up.size() - 3, 3, "...") != 0) {
        up += "...";
    }
    return up;
}

// ---------------------------------------------------------------------------
// P1 Linear-Time O(N) Markdown & Code Syntax Highlighter for Chat Stream
// ---------------------------------------------------------------------------

enum class CodeLang : uint8_t {
    Generic = 0,
    Cpp,
    Python,
    TypeScript,
    Rust,
    Go,
    Bash,
    Json
};

struct StyledSpan {
    std::string text;
    Rgb  fg;
    Rgb  bg;
    bool bold   = false;
    bool dim    = false;
    bool italic = false;
};

struct StyledChatLine {
    std::vector<StyledSpan> spans;
    Rgb  line_bg;
    bool fill_bg = false;
};

void push_merged_span(std::vector<StyledSpan>& spans, std::string_view sv,
                      Rgb fg, Rgb bg, bool bold = false, bool dim = false, bool italic = false) {
    if (sv.empty()) return;
    if (!spans.empty()) {
        auto& back = spans.back();
        if (back.fg == fg && back.bg == bg && back.bold == bold && back.dim == dim && back.italic == italic) {
            back.text.append(sv.data(), sv.size());
            return;
        }
    }
    spans.push_back(StyledSpan{std::string(sv), fg, bg, bold, dim, italic});
}

// Strictly ASCII-sorted constexpr keyword/type tables (O(log K) lookup, 0 heap allocs)
constexpr std::array<std::string_view, 48> kCppKeywords = {
    "alignas", "auto", "bool", "break", "case", "catch", "class", "const",
    "constexpr", "continue", "default", "delete", "do", "else", "enum", "explicit",
    "extern", "false", "for", "friend", "if", "inline", "namespace", "new",
    "noexcept", "nullptr", "operator", "override", "private", "protected", "public", "return",
    "sizeof", "static", "static_assert", "struct", "switch", "template", "this", "throw",
    "true", "try", "typedef", "typename", "using", "virtual", "void", "while"
};
static_assert(std::is_sorted(kCppKeywords.begin(), kCppKeywords.end()));

constexpr std::array<std::string_view, 27> kCppTypes = {
    "char", "double", "float", "int", "int16_t", "int32_t", "int64_t", "int8_t",
    "long", "map", "optional", "ptrdiff_t", "set", "shared_ptr", "short", "size_t",
    "span", "ssize_t", "std", "string", "string_view", "uint16_t", "uint32_t", "uint64_t",
    "uint8_t", "unique_ptr", "vector"
};
static_assert(std::is_sorted(kCppTypes.begin(), kCppTypes.end()));

constexpr std::array<std::string_view, 35> kPyKeywords = {
    "False", "None", "True", "and", "as", "assert", "async", "await",
    "break", "class", "continue", "def", "del", "elif", "else", "except",
    "finally", "for", "from", "global", "if", "import", "in", "is",
    "lambda", "nonlocal", "not", "or", "pass", "raise", "return", "try",
    "while", "with", "yield"
};
static_assert(std::is_sorted(kPyKeywords.begin(), kPyKeywords.end()));

constexpr std::array<std::string_view, 16> kPyTypes = {
    "Any", "Dict", "List", "Optional", "Self", "Tuple", "bool", "bytes",
    "dict", "float", "int", "list", "object", "set", "str", "tuple"
};
static_assert(std::is_sorted(kPyTypes.begin(), kPyTypes.end()));

constexpr std::array<std::string_view, 44> kTsKeywords = {
    "as", "async", "await", "break", "case", "catch", "class", "const",
    "continue", "default", "else", "enum", "export", "extends", "false", "finally",
    "for", "from", "function", "if", "implements", "import", "in", "interface",
    "let", "new", "null", "of", "private", "protected", "public", "readonly",
    "return", "static", "switch", "this", "throw", "true", "try", "type",
    "typeof", "undefined", "var", "while"
};
static_assert(std::is_sorted(kTsKeywords.begin(), kTsKeywords.end()));

constexpr std::array<std::string_view, 13> kTsTypes = {
    "Array", "Map", "Promise", "Record", "Set", "any", "boolean", "never",
    "number", "object", "string", "unknown", "void"
};
static_assert(std::is_sorted(kTsTypes.begin(), kTsTypes.end()));

constexpr std::array<std::string_view, 36> kRustKeywords = {
    "Self", "as", "async", "await", "break", "const", "continue", "crate",
    "dyn", "else", "enum", "extern", "false", "fn", "for", "if",
    "impl", "in", "let", "loop", "match", "mod", "move", "mut",
    "pub", "ref", "return", "self", "static", "struct", "super", "trait",
    "true", "type", "unsafe", "use"
};
static_assert(std::is_sorted(kRustKeywords.begin(), kRustKeywords.end()));

constexpr std::array<std::string_view, 24> kRustTypes = {
    "Arc", "Box", "Option", "Rc", "Result", "String", "Vec", "bool",
    "char", "f32", "f64", "i128", "i16", "i32", "i64", "i8",
    "isize", "str", "u128", "u16", "u32", "u64", "u8", "usize"
};
static_assert(std::is_sorted(kRustTypes.begin(), kRustTypes.end()));

constexpr std::array<std::string_view, 28> kGoKeywords = {
    "break", "case", "chan", "const", "continue", "default", "defer", "else",
    "fallthrough", "false", "for", "func", "go", "goto", "if", "import",
    "interface", "map", "nil", "package", "range", "return", "select", "struct",
    "switch", "true", "type", "var"
};
static_assert(std::is_sorted(kGoKeywords.begin(), kGoKeywords.end()));

constexpr std::array<std::string_view, 20> kGoTypes = {
    "any", "bool", "byte", "error", "float32", "float64", "int", "int16",
    "int32", "int64", "int8", "rune", "string", "uint", "uint16", "uint32",
    "uint64", "uint8", "uintptr", "void"
};
static_assert(std::is_sorted(kGoTypes.begin(), kGoTypes.end()));

constexpr std::array<std::string_view, 22> kBashKeywords = {
    "case", "do", "done", "elif", "else", "esac", "export", "fi",
    "for", "function", "if", "in", "local", "readonly", "return", "set",
    "then", "trap", "unset", "until", "while", "{"
};
static_assert(std::is_sorted(kBashKeywords.begin(), kBashKeywords.end()));

constexpr std::array<std::string_view, 3> kJsonKeywords = {"false", "null", "true"};
static_assert(std::is_sorted(kJsonKeywords.begin(), kJsonKeywords.end()));

template <size_t N>
bool in_sorted(const std::array<std::string_view, N>& arr, std::string_view tok) {
    return std::binary_search(arr.begin(), arr.end(), tok);
}

CodeLang classify_code_lang(std::string_view raw_tag, std::string& display_label) {
    size_t b = 0;
    while (b < raw_tag.size() && std::isspace(static_cast<unsigned char>(raw_tag[b]))) ++b;
    size_t e = b;
    while (e < raw_tag.size() && !std::isspace(static_cast<unsigned char>(raw_tag[e]))) ++e;
    std::string low;
    low.reserve(e - b);
    for (size_t i = b; i < e; ++i) {
        low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(raw_tag[i]))));
    }
    display_label = low.empty() ? "code" : low;
    if (low == "cpp" || low == "c++" || low == "cc" || low == "cxx" || low == "hpp" || low == "h" || low == "c") {
        return CodeLang::Cpp;
    }
    if (low == "python" || low == "py" || low == "py3") return CodeLang::Python;
    if (low == "ts" || low == "tsx" || low == "typescript" || low == "js" || low == "jsx" || low == "javascript") {
        return CodeLang::TypeScript;
    }
    if (low == "rust" || low == "rs") return CodeLang::Rust;
    if (low == "go" || low == "golang") return CodeLang::Go;
    if (low == "bash" || low == "sh" || low == "shell" || low == "zsh") return CodeLang::Bash;
    if (low == "json" || low == "jsonc") return CodeLang::Json;
    return CodeLang::Generic;
}

bool is_ident_start(unsigned char c) {
    return std::isalpha(c) || c == '_';
}

bool is_ident_char(unsigned char c) {
    return std::isalnum(c) || c == '_';
}

bool is_lang_keyword(CodeLang lang, std::string_view tok) {
    switch (lang) {
        case CodeLang::Cpp:        return in_sorted(kCppKeywords, tok);
        case CodeLang::Python:     return in_sorted(kPyKeywords, tok);
        case CodeLang::TypeScript: return in_sorted(kTsKeywords, tok);
        case CodeLang::Rust:       return in_sorted(kRustKeywords, tok);
        case CodeLang::Go:         return in_sorted(kGoKeywords, tok);
        case CodeLang::Bash:       return in_sorted(kBashKeywords, tok);
        case CodeLang::Json:       return in_sorted(kJsonKeywords, tok);
        case CodeLang::Generic:
            return in_sorted(kCppKeywords, tok) || in_sorted(kPyKeywords, tok);
    }
    return false;
}

bool is_lang_type(CodeLang lang, std::string_view tok) {
    switch (lang) {
        case CodeLang::Cpp:
            if (in_sorted(kCppTypes, tok)) return true;
            if (tok.size() > 2 && tok.ends_with("_t")) return true;
            break;
        case CodeLang::Python:
            if (in_sorted(kPyTypes, tok)) return true;
            break;
        case CodeLang::TypeScript:
            if (in_sorted(kTsTypes, tok)) return true;
            break;
        case CodeLang::Rust:
            if (in_sorted(kRustTypes, tok)) return true;
            break;
        case CodeLang::Go:
            if (in_sorted(kGoTypes, tok)) return true;
            break;
        case CodeLang::Bash:
        case CodeLang::Json:
            return false;
        case CodeLang::Generic:
            if (in_sorted(kCppTypes, tok)) return true;
            break;
    }
    // PascalCase user-defined type heuristic (e.g. Screen, WorkbenchState, not ALL_CAPS)
    if (tok.size() >= 2 && std::isupper(static_cast<unsigned char>(tok[0]))) {
        bool has_lower = false;
        for (size_t i = 1; i < tok.size(); ++i) {
            if (std::islower(static_cast<unsigned char>(tok[i]))) { has_lower = true; break; }
        }
        if (has_lower) return true;
    }
    return false;
}

void highlight_code_line(std::string_view line, CodeLang lang, const Theme& t,
                         std::vector<StyledSpan>& out) {
    const Rgb bg = t.bg_panel;
    const size_t n = line.size();
    size_t i = 0;

    // Leading indentation
    while (i < n && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i > 0) {
        push_merged_span(out, line.substr(0, i), t.fg_bright, bg);
    }

    // C++ preprocessor directive (#include, #define, #pragma, etc.)
    if (lang == CodeLang::Cpp && i < n && line[i] == '#') {
        size_t j = i + 1;
        while (j < n && (line[j] == ' ' || line[j] == '\t')) ++j;
        while (j < n && is_ident_char(static_cast<unsigned char>(line[j]))) ++j;
        push_merged_span(out, line.substr(i, j - i), t.purple, bg, true);
        i = j;
        // Highlight <header.hpp> right after #include
        size_t ws = i;
        while (ws < n && (line[ws] == ' ' || line[ws] == '\t')) ++ws;
        if (ws < n && line[ws] == '<') {
            size_t close = line.find('>', ws + 1);
            if (close != std::string_view::npos) {
                push_merged_span(out, line.substr(i, ws - i), t.fg_bright, bg);
                push_merged_span(out, line.substr(ws, close - ws + 1), t.green, bg);
                i = close + 1;
            }
        }
    }

    while (i < n) {
        const unsigned char ch = static_cast<unsigned char>(line[i]);

        // Line comments: // for C-family & JSONC; # for Python/Bash/Generic
        if ((lang == CodeLang::Cpp || lang == CodeLang::TypeScript ||
             lang == CodeLang::Rust || lang == CodeLang::Go ||
             lang == CodeLang::Json || lang == CodeLang::Generic) &&
            ch == '/' && i + 1 < n && line[i + 1] == '/') {
            push_merged_span(out, line.substr(i), t.fg_dim, bg, false, true, true);
            break;
        }
        if ((lang == CodeLang::Python || lang == CodeLang::Bash || lang == CodeLang::Generic) && ch == '#') {
            push_merged_span(out, line.substr(i), t.fg_dim, bg, false, true, true);
            break;
        }

        // Strings: "...", '...', or `...` (TS/Go/Bash)
        if (ch == '"' || ch == '\'' ||
            (ch == '`' && (lang == CodeLang::TypeScript || lang == CodeLang::Go || lang == CodeLang::Bash))) {
            const char quote = static_cast<char>(ch);
            size_t j = i + 1;
            while (j < n) {
                if (line[j] == '\\' && j + 1 < n) {
                    j += 2;
                    continue;
                }
                if (line[j] == quote) {
                    ++j;
                    break;
                }
                ++j;
            }
            Rgb str_fg = t.green;
            if (lang == CodeLang::Json && quote == '"') {
                size_t k = j;
                while (k < n && (line[k] == ' ' || line[k] == '\t')) ++k;
                if (k < n && line[k] == ':') str_fg = t.cyan; // JSON property key
            }
            push_merged_span(out, line.substr(i, j - i), str_fg, bg);
            i = j;
            continue;
        }

        // Bash variables ($VAR, ${VAR}, $1, $?)
        if (lang == CodeLang::Bash && ch == '$' && i + 1 < n) {
            size_t j = i + 1;
            if (line[j] == '{') {
                ++j;
                while (j < n && line[j] != '}') ++j;
                if (j < n) ++j;
            } else if (is_ident_start(static_cast<unsigned char>(line[j]))) {
                while (j < n && is_ident_char(static_cast<unsigned char>(line[j]))) ++j;
            } else {
                ++j;
            }
            push_merged_span(out, line.substr(i, j - i), t.cyan, bg);
            i = j;
            continue;
        }

        // Bash flags (--flag, -f) preceded by whitespace
        if (lang == CodeLang::Bash && ch == '-' && i > 0 &&
            (line[i - 1] == ' ' || line[i - 1] == '\t') && i + 1 < n &&
            (std::isalnum(static_cast<unsigned char>(line[i + 1])) || line[i + 1] == '-')) {
            size_t j = i + 1;
            while (j < n && (std::isalnum(static_cast<unsigned char>(line[j])) ||
                             line[j] == '-' || line[j] == '_')) {
                ++j;
            }
            push_merged_span(out, line.substr(i, j - i), t.yellow, bg);
            i = j;
            continue;
        }

        // Numeric literals
        if (std::isdigit(ch) && (i == 0 || !is_ident_char(static_cast<unsigned char>(line[i - 1])))) {
            size_t j = i + 1;
            if (ch == '0' && j < n && (line[j] == 'x' || line[j] == 'X' || line[j] == 'b' || line[j] == 'B')) {
                ++j;
                while (j < n && (std::isxdigit(static_cast<unsigned char>(line[j])) || line[j] == '_' || line[j] == '\'')) {
                    ++j;
                }
            } else {
                while (j < n && (std::isdigit(static_cast<unsigned char>(line[j])) ||
                                 line[j] == '.' || line[j] == '_' || line[j] == '\'')) {
                    ++j;
                }
                if (j < n && (line[j] == 'e' || line[j] == 'E')) {
                    ++j;
                    if (j < n && (line[j] == '+' || line[j] == '-')) ++j;
                    while (j < n && std::isdigit(static_cast<unsigned char>(line[j]))) ++j;
                }
            }
            while (j < n && (line[j] == 'u' || line[j] == 'U' || line[j] == 'l' ||
                             line[j] == 'L' || line[j] == 'f' || line[j] == 'F')) {
                ++j;
            }
            push_merged_span(out, line.substr(i, j - i), t.orange, bg);
            i = j;
            continue;
        }

        // Identifiers (keywords / types / plain)
        if (is_ident_start(ch)) {
            size_t j = i + 1;
            while (j < n && is_ident_char(static_cast<unsigned char>(line[j]))) ++j;
            std::string_view tok = line.substr(i, j - i);
            if (is_lang_keyword(lang, tok)) {
                push_merged_span(out, tok, t.purple, bg, true);
            } else if (is_lang_type(lang, tok)) {
                push_merged_span(out, tok, t.cyan, bg, false);
            } else {
                push_merged_span(out, tok, t.fg_bright, bg, false);
            }
            i = j;
            continue;
        }

        // Plain UTF-8 character / operator / punctuation
        uint32_t cp = 0;
        size_t adv = utf8_next_codepoint(line, i, cp);
        if (adv == 0) adv = 1;
        push_merged_span(out, line.substr(i, adv), t.fg_bright, bg);
        i += adv;
    }
}

void parse_inline_markdown(std::string_view line, const Theme& t,
                           Rgb base_fg, Rgb base_bg, bool base_bold, bool base_dim,
                           std::vector<StyledSpan>& out) {
    const size_t n = line.size();
    size_t i = 0;
    while (i < n) {
        // Inline code: `...`
        if (line[i] == '`') {
            size_t close = line.find('`', i + 1);
            if (close != std::string_view::npos && close > i + 1) {
                push_merged_span(out, line.substr(i + 1, close - i - 1), t.yellow, t.bg_panel, false, false, false);
                i = close + 1;
                continue;
            }
        }
        // Bold span: **...**
        if (line[i] == '*' && i + 1 < n && line[i + 1] == '*') {
            size_t close = line.find("**", i + 2);
            if (close != std::string_view::npos && close > i + 2) {
                push_merged_span(out, line.substr(i + 2, close - i - 2), t.fg_bright, base_bg, true, false, false);
                i = close + 2;
                continue;
            }
        }

        // Advance to next potential markdown marker in O(1) per byte
        size_t j = i + 1;
        while (j < n && line[j] != '`' && line[j] != '*') ++j;
        push_merged_span(out, line.substr(i, j - i), base_fg, base_bg, base_bold, base_dim, false);
        i = j;
    }
}

void append_wrapped_spans(std::vector<StyledChatLine>& out,
                          const std::vector<StyledSpan>& spans,
                          const StyledSpan& cont_prefix,
                          int max_w, Rgb line_bg, bool fill_bg) {
    if (max_w <= 0) return;

    StyledChatLine cur;
    cur.line_bg = line_bg;
    cur.fill_bg = fill_bg;
    int col = 0;

    const int cont_w = cont_prefix.text.empty() ? 0 : utf8_display_width(cont_prefix.text);

    auto start_continuation = [&]() {
        out.push_back(std::move(cur));
        cur = StyledChatLine{};
        cur.line_bg = line_bg;
        cur.fill_bg = fill_bg;
        col = 0;
        if (!cont_prefix.text.empty() && cont_w < max_w) {
            cur.spans.push_back(cont_prefix);
            col = cont_w;
        }
    };

    if (spans.empty()) {
        out.push_back(std::move(cur));
        return;
    }

    for (const auto& sp : spans) {
        const std::string_view sv(sp.text);
        size_t pos = 0;
        while (pos < sv.size()) {
            size_t seg_start = pos;
            size_t last_space_pos = std::string_view::npos;
            int    last_space_col = col;
            size_t p = pos;
            int    c = col;

            while (p < sv.size()) {
                uint32_t cp = 0;
                size_t adv = utf8_next_codepoint(sv, p, cp);
                if (adv == 0) break;
                int cw = (cp == '\t') ? 2 : std::max(0, utf8_codepoint_width(cp));
                if (c + cw > max_w) break;
                if (cp == ' ') {
                    last_space_pos = p;
                    last_space_col = c;
                }
                c += cw;
                p += adv;
            }

            if (p == seg_start) {
                if (col > (cont_w < max_w ? cont_w : 0)) {
                    start_continuation();
                    continue;
                }
                // Force at least one codepoint when max_w is narrower than glyph
                uint32_t cp = 0;
                size_t adv = utf8_next_codepoint(sv, pos, cp);
                p = pos + std::max<size_t>(1u, adv);
                c = max_w;
            } else if (p < sv.size() && last_space_pos != std::string_view::npos && last_space_pos > seg_start) {
                p = last_space_pos;
                c = last_space_col;
            }

            push_merged_span(cur.spans, sv.substr(seg_start, p - seg_start),
                             sp.fg, sp.bg, sp.bold, sp.dim, sp.italic);
            col = c;
            pos = p;
            if (pos < sv.size()) {
                while (pos < sv.size() && sv[pos] == ' ') ++pos;
                start_continuation();
            }
        }
    }
    out.push_back(std::move(cur));
}

bool parse_code_fence_line(std::string_view line, std::string_view& out_lang) {
    size_t p = 0;
    while (p < line.size() && p < 3 && line[p] == ' ') ++p;
    if (p + 3 <= line.size() && line[p] == '`' && line[p + 1] == '`' && line[p + 2] == '`') {
        size_t q = p + 3;
        while (q < line.size() && line[q] == '`') ++q;
        out_lang = line.substr(q);
        return true;
    }
    return false;
}

bool is_horizontal_rule_line(std::string_view line) {
    size_t p = 0;
    while (p < line.size() && line[p] == ' ') ++p;
    if (p >= line.size()) return false;
    char ch = line[p];
    if (ch != '-' && ch != '*' && ch != '_') return false;
    int count = 0;
    for (size_t i = p; i < line.size(); ++i) {
        if (line[i] == ch) ++count;
        else if (line[i] != ' ' && line[i] != '\t') return false;
    }
    return count >= 3;
}

void append_markdown_content(std::vector<StyledChatLine>& out,
                             const Theme& t,
                             std::string_view content,
                             std::string_view first_prefix,
                             Rgb first_prefix_fg,
                             bool first_prefix_bold,
                             Rgb base_fg,
                             bool base_bold,
                             bool base_dim,
                             int iw) {
    bool in_fence = false;
    CodeLang fence_lang = CodeLang::Generic;
    bool prefix_emitted = first_prefix.empty();

    const StyledSpan code_gutter{"│ ", t.border, t.bg_panel, false, false, false};
    const StyledSpan empty_cont{"", base_fg, t.bg, false, false, false};

    size_t pos = 0;
    const size_t n = content.size();
    bool first_iter = true;

    while (pos <= n) {
        size_t nl = content.find('\n', pos);
        size_t end = (nl == std::string_view::npos) ? n : nl;
        std::string_view raw = content.substr(pos, end - pos);
        if (!raw.empty() && raw.back() == '\r') raw.remove_suffix(1);

        std::string_view fence_tag;
        if (parse_code_fence_line(raw, fence_tag)) {
            if (!in_fence) {
                if (!prefix_emitted) {
                    // Emit compact role badge before leading code block
                    StyledChatLine pfx_line;
                    pfx_line.line_bg = t.bg;
                    push_merged_span(pfx_line.spans, first_prefix, first_prefix_fg, t.bg, first_prefix_bold, base_dim);
                    out.push_back(std::move(pfx_line));
                    prefix_emitted = true;
                }
                std::string label;
                fence_lang = classify_code_lang(fence_tag, label);
                in_fence = true;

                StyledChatLine hdr;
                hdr.line_bg = t.bg_panel;
                hdr.fill_bg = true;
                std::string left_bar = "┌─ ";
                std::string mid_lbl  = label + " ";
                int used = utf8_display_width(left_bar) + utf8_display_width(mid_lbl);
                int rule_cols = std::max(0, iw - used);
                std::string rule;
                rule.reserve(static_cast<size_t>(rule_cols) * 3u);
                for (int r = 0; r < rule_cols; ++r) rule += "─";
                push_merged_span(hdr.spans, left_bar, t.border, t.bg_panel);
                push_merged_span(hdr.spans, mid_lbl, t.cyan, t.bg_panel, true);
                push_merged_span(hdr.spans, rule, t.border, t.bg_panel);
                out.push_back(std::move(hdr));
            } else {
                in_fence = false;
                StyledChatLine ftr;
                ftr.line_bg = t.bg_panel;
                ftr.fill_bg = true;
                std::string bar = "└";
                int rule_cols = std::max(0, iw - 1);
                bar.reserve(static_cast<size_t>(rule_cols) * 3u + 4u);
                for (int r = 0; r < rule_cols; ++r) bar += "─";
                push_merged_span(ftr.spans, bar, t.border, t.bg_panel);
                out.push_back(std::move(ftr));
            }
        } else if (in_fence) {
            std::vector<StyledSpan> code_spans;
            code_spans.push_back(code_gutter);
            highlight_code_line(raw, fence_lang, t, code_spans);
            append_wrapped_spans(out, code_spans, code_gutter, iw, t.bg_panel, true);
        } else if (raw.empty()) {
            if (!prefix_emitted && first_iter) {
                StyledChatLine pfx_line;
                pfx_line.line_bg = t.bg;
                push_merged_span(pfx_line.spans, first_prefix, first_prefix_fg, t.bg, first_prefix_bold, base_dim);
                out.push_back(std::move(pfx_line));
                prefix_emitted = true;
            } else {
                out.push_back(StyledChatLine{{}, t.bg, false});
            }
        } else if (is_horizontal_rule_line(raw)) {
            StyledChatLine hr;
            hr.line_bg = t.bg;
            int rule_w = std::min(iw, 40);
            std::string bar;
            bar.reserve(static_cast<size_t>(rule_w) * 3u);
            for (int r = 0; r < rule_w; ++r) bar += "─";
            push_merged_span(hr.spans, bar, t.border, t.bg, false, true);
            out.push_back(std::move(hr));
        } else {
            std::vector<StyledSpan> row_spans;
            StyledSpan cont = empty_cont;
            if (!prefix_emitted) {
                push_merged_span(row_spans, first_prefix, first_prefix_fg, t.bg, first_prefix_bold, base_dim);
                prefix_emitted = true;
            }

            // Check ATX Heading: ^(#{1,6}) (text)
            size_t h_cnt = 0;
            while (h_cnt < raw.size() && h_cnt < 6 && raw[h_cnt] == '#') ++h_cnt;
            if (h_cnt > 0 && h_cnt < raw.size() && raw[h_cnt] == ' ') {
                std::string_view heading = raw.substr(h_cnt + 1);
                while (!heading.empty() && heading.front() == ' ') heading.remove_prefix(1);
                Rgb h_fg = (h_cnt == 1) ? t.accent : ((h_cnt == 2) ? t.cyan : t.yellow);
                parse_inline_markdown(heading, t, h_fg, t.bg, true, false, row_spans);
                append_wrapped_spans(out, row_spans, cont, iw, t.bg, false);
            } else {
                // Check bullet item: ^[ ]*[-*] (text)
                size_t ind = 0;
                while (ind < raw.size() && raw[ind] == ' ') ++ind;
                if (ind + 2 <= raw.size() && (raw[ind] == '-' || raw[ind] == '*') && raw[ind + 1] == ' ') {
                    if (ind > 0) {
                        push_merged_span(row_spans, raw.substr(0, ind), base_fg, t.bg, false, base_dim);
                    }
                    push_merged_span(row_spans, "• ", t.cyan, t.bg, true, false);
                    std::string_view body = raw.substr(ind + 2);
                    parse_inline_markdown(body, t, base_fg, t.bg, false, base_dim, row_spans);
                    cont = StyledSpan{std::string(std::min<size_t>(ind + 2, 8u), ' '), base_fg, t.bg, false, base_dim, false};
                    append_wrapped_spans(out, row_spans, cont, iw, t.bg, false);
                } else {
                    parse_inline_markdown(raw, t, base_fg, t.bg, base_bold, base_dim, row_spans);
                    append_wrapped_spans(out, row_spans, cont, iw, t.bg, false);
                }
            }
        }

        first_iter = false;
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
}

// Column kept free at the right of the chat text for the scrollbar. It is reserved even while the
// text still fits, so the text does not re-wrap at the moment the bar appears.
int chat_text_width(int iw) { return (iw >= 12) ? iw - 1 : iw; }

ChatScrollbar draw_styled_chat_lines(Screen& scr, const Theme& t,
                            const std::vector<StyledChatLine>& lines,
                            int chat_scroll, int ix, int iy, int pane_w, int ih,
                            bool scrollbar_active) {
    const int iw = chat_text_width(pane_w);
    const int total = static_cast<int>(lines.size());
    const int max_scroll = std::max(0, total - ih);
    const int sc = std::clamp(chat_scroll, 0, max_scroll);
    const int start_line = std::max(0, total - ih - sc);
    const int x_end = ix + iw;

    for (int row = 0; row < ih && (start_line + row) < total; ++row) {
        const auto& sl = lines[static_cast<size_t>(start_line + row)];
        if (sl.fill_bg) {
            scr.fill_rect(ix, iy + row, iw, 1, sl.line_bg, t.fg);
        }
        int cx = ix;
        for (const auto& sp : sl.spans) {
            if (cx >= x_end) break;
            if (!sp.text.empty()) {
                cx += scr.draw_text(cx, iy + row, x_end - cx, sp.text, sp.fg, sp.bg, sp.bold, sp.dim, sp.italic);
            }
        }
    }

    if (iw == pane_w) return {}; // pane too narrow to spare a column
    const ChatScrollbar bar = compute_chat_scrollbar(total, sc, Rect{x_end, iy, 1, ih});
    if (!bar.empty()) {
        scr.draw_vline(bar.track.x, bar.track.y, bar.track.h, "░", t.border, t.bg);
        scr.draw_vline(bar.track.x, bar.thumb_y, bar.thumb_h, "█", scrollbar_active ? t.accent : t.fg_dim, t.bg);
    }
    return bar;
}

void build_message_stream_lines(const Theme& t, const std::vector<Message>& messages,
                                const LiveActivityState* live, int iw,
                                std::vector<StyledChatLine>& lines) {
    lines.reserve(messages.size() * 4u + 8u);
    for (const auto& m : messages) {
        if (m.role == Role::User) {
            append_markdown_content(lines, t, m.content,
                                    "> ", t.fg_bright, true,
                                    t.fg_bright, true, false, iw);
        } else if (m.role == Role::Assistant) {
            // Tool-call-only rounds carry no text: a lone "◆" would be noise.
            if (m.content.find_first_not_of(" \t\r\n") == std::string::npos) continue;
            append_markdown_content(lines, t, m.content,
                                    "◆ ", t.cyan, true,
                                    t.fg, false, false, iw);
        } else if (m.role == Role::Tool) {
            std::string body = m.pruned ? "[artifact] " : "⚙ ";
            const Rgb fg = m.pruned ? t.yellow : t.purple;
            if (!m.tool_name.empty()) {
                std::string head = body + m.tool_name;
                if (!m.tool_summary.empty()) head += " · " + m.tool_summary;
                if (utf8_display_width(head) > iw) head = utf8_truncate(head, std::max(1, iw - 1)) + "…";
                StyledChatLine hl;
                hl.line_bg = t.bg;
                push_merged_span(hl.spans, head, fg, t.bg, true, false);
                lines.push_back(std::move(hl));
                body.clear();
            }
            body += m.content;
            auto wrapped = body.empty() ? std::vector<std::string>{} : wrap_text(body, std::max(1, iw));
            for (const auto& wl : wrapped) {
                StyledChatLine sl;
                sl.line_bg = t.bg;
                push_merged_span(sl.spans, wl, fg, t.bg, false, true);
                lines.push_back(std::move(sl));
            }
        } else {
            const bool is_skill_notice   = (m.content.rfind("[skills] ", 0) == 0);
            const bool is_squad_notice   = (m.content.rfind("[squad] ", 0) == 0);
            const bool is_agent_notice   = (m.content.rfind("[agente:", 0) == 0 || m.content.rfind("[subagent:", 0) == 0);
            const bool is_diff_ok_notice = (m.content.rfind("[diff-ok] ", 0) == 0);
            const bool is_ctx_clean      = (m.content.rfind("[ctx-clean] ", 0) == 0 ||
                                            m.content.rfind("[HiCache-N2] ", 0) == 0 ||
                                            m.content.rfind("[N2-handoff] ", 0) == 0);
            const bool is_mission_notice = (m.content.rfind("[missao] ", 0) == 0);
            std::string prefix = "[sys] ";
            Rgb fg = t.fg_dim;
            bool bold_line = false;
            if (is_skill_notice) {
                prefix = "⚡ ";
                fg = t.cyan;
            } else if (is_squad_notice) {
                prefix = "🚀 ";
                fg = t.cyan;
                bold_line = true;
            } else if (is_agent_notice) {
                if (m.content.find("architect") != std::string::npos)      prefix = "🧭 ";
                else if (m.content.find("verifier") != std::string::npos)  prefix = "🛡️ ";
                else if (m.content.find("builder") != std::string::npos)   prefix = "⚒️ ";
                else                                                       prefix = "🤖 ";
                fg = t.cyan;
            } else if (is_diff_ok_notice) {
                prefix = "✓ ";
                fg = t.green;
            } else if (is_ctx_clean) {
                prefix = "🧹 ";
                fg = t.green;
            } else if (is_mission_notice) {
                prefix = "🏆 ";
                fg = t.yellow;
                bold_line = true;
            }
            auto wrapped = wrap_text(prefix + m.content, std::max(1, iw));
            for (const auto& wl : wrapped) {
                StyledChatLine sl;
                sl.line_bg = t.bg;
                push_merged_span(sl.spans, wl, fg, t.bg, bold_line, !bold_line);
                lines.push_back(std::move(sl));
            }
        }
        lines.push_back(StyledChatLine{{}, t.bg, false});
    }

    if (live && live->active) {
        if (!live->streaming_reasoning.empty()) {
            auto rwrapped = wrap_text(live->streaming_reasoning, std::max(1, iw - 3));
            size_t start_r = (rwrapped.size() > 2) ? (rwrapped.size() - 2) : 0;
            for (size_t ri = start_r; ri < rwrapped.size(); ++ri) {
                std::string pfx = (ri == start_r) ? "💭 " : "   ";
                StyledChatLine sl;
                sl.line_bg = t.bg;
                push_merged_span(sl.spans, pfx + rwrapped[ri], t.fg_dim, t.bg, false, true);
                lines.push_back(std::move(sl));
            }
        }
        if (!live->streaming_content.empty()) {
            std::string streaming_with_cursor = live->streaming_content + "▌";
            append_markdown_content(lines, t, streaming_with_cursor,
                                    "◆ ", t.cyan, true,
                                    t.fg_bright, false, false, iw);
        }
    }
}

ChatScrollbar render_stream_with_live(Screen& scr, const Theme& t, const std::vector<Message>& messages,
                             const LiveActivityState& live, int chat_scroll,
                             int ix, int iy, int iw, int ih, bool scrollbar_active) {
    if (iw <= 0 || ih <= 0) return {};
    if (!live.active && messages.empty()) return {};

    std::vector<StyledChatLine> lines;
    build_message_stream_lines(t, messages, &live, chat_text_width(iw), lines);
    return draw_styled_chat_lines(scr, t, lines, chat_scroll, ix, iy, iw, ih, scrollbar_active);
}

void render_pacman_activity_bar(Screen& scr, const Theme& t, const LiveActivityState& live,
                                int ix, int y, int iw) {
    if (iw <= 0) return;
    scr.fill_rect(ix, y, iw, 1, t.bg_panel, t.fg);

    int track_len = (iw >= 64) ? 6 : ((iw >= 44) ? 4 : 3);
    std::string track = format_pacman_track(live.anim_frame, track_len);
    std::string phase = format_live_phase_label(live);

    int x = ix;
    int x_end = ix + iw;

    auto draw_seg = [&](const std::string& s, Rgb fg, bool bold, bool dim) {
        if (x >= x_end || s.empty()) return;
        x += scr.draw_text(x, y, x_end - x, s, fg, t.bg_panel, bold, dim);
    };

    draw_seg(iw >= 36 ? "  [" : "[", t.fg_dim, false, true);
    draw_seg(track, t.yellow, true, false);
    draw_seg("] ", t.fg_dim, false, true);
    draw_seg(phase, t.cyan, true, false);

    if (live.live_tok_s > 0.05f) {
        char sbuf[32];
        std::snprintf(sbuf, sizeof(sbuf), " · %.1f tok/s", live.live_tok_s);
        draw_seg(sbuf, t.green, true, false);
    }
    if (live.live_tokens > 0 && live.phase_detail.empty()) {
        draw_seg(" · " + format_tokens_compact(live.live_tokens) + " tok", t.fg_bright, false, false);
    }
    const double shown_sec = (live.round_sec > 0.05) ? live.round_sec : live.elapsed_sec;
    if (shown_sec > 0.05) {
        char ebuf[48];
        std::snprintf(ebuf, sizeof(ebuf), " · %.1fs", shown_sec);
        draw_seg(ebuf, t.fg_dim, false, true);
        if (live.elapsed_sec >= shown_sec + 1.0) { // later rounds: keep the whole-turn time visible
            std::snprintf(ebuf, sizeof(ebuf), " (turno %.0fs)", live.elapsed_sec);
            draw_seg(ebuf, t.fg_dim, false, true);
        }
    }
    if (x_end - x >= 16) {
        draw_seg("  (Esc cancelar)", t.fg_dim, false, true);
    }
}

} // namespace

void apply_live_slot_stats(LiveActivityState& live, const LiveSlotStats& slot) {
    live.phase_detail.clear();
    if (!live.active || !slot.active) return;
    if (slot.parse_mode == "tool_json" && slot.generated > 0) {
        char kb[24];
        std::snprintf(kb, sizeof(kb), "%.1f KB", static_cast<double>(slot.tool_buf_bytes) / 1024.0);
        live.phase        = "escrevendo tool";
        live.phase_detail = "(" + format_tokens_compact(slot.generated) + " tok · " + kb + ")";
        if (slot.decode_tok_s > 0.05f) live.live_tok_s = slot.decode_tok_s;
    } else if (slot.generated == 0 && slot.pos > 0 && live.live_tokens == 0) {
        live.phase        = "prefill";
        live.phase_detail = "(" + format_tokens_compact(slot.cached_tokens) + "/" +
                            format_tokens_compact(slot.pos) + " cache)";
    }
}

int ChatScrollbar::scroll_for_thumb_y(int y) const {
    const int travel = track.h - thumb_h;
    if (empty() || travel <= 0) return 0;
    const int64_t pos = std::clamp(y - track.y, 0, travel);
    const int64_t top_line = (pos * max_scroll + travel / 2) / travel;
    return max_scroll - static_cast<int>(top_line);
}

ChatScrollbar compute_chat_scrollbar(int total_lines, int chat_scroll, const Rect& track) {
    if (track.empty() || track.h < 3 || total_lines <= track.h) return {};
    ChatScrollbar b;
    b.track      = track;
    b.max_scroll = total_lines - track.h;
    const int min_thumb = (track.h >= 8) ? 2 : 1; // easier to grab on a long chat
    b.thumb_h = static_cast<int>(std::clamp<int64_t>(
        static_cast<int64_t>(track.h) * track.h / total_lines, min_thumb, track.h - 1));
    const int64_t travel   = track.h - b.thumb_h;
    const int64_t top_line = b.max_scroll - std::clamp(chat_scroll, 0, b.max_scroll);
    b.thumb_y = track.y + static_cast<int>((top_line * travel + b.max_scroll / 2) / b.max_scroll);
    return b;
}

ChatScrollbar render_message_stream(Screen& scr, const Theme& t, const std::vector<Message>& messages,
                                  int chat_scroll, int ix, int iy, int iw, int ih,
                                  bool scrollbar_active) {
    if (iw <= 0 || ih <= 0 || messages.empty()) return {};
    std::vector<StyledChatLine> lines;
    build_message_stream_lines(t, messages, nullptr, chat_text_width(iw), lines);
    return draw_styled_chat_lines(scr, t, lines, chat_scroll, ix, iy, iw, ih, scrollbar_active);
}

void render_welcome_card(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L) {
    const Rect& cr = L.welcome_card_rect;
    if (cr.w < 16 || cr.h < 7) return;
    const Theme& t = st.theme;

    scr.draw_box(cr.x, cr.y, cr.w, cr.h, "QUICK START", t.accent, t.cyan, t.bg_panel, true);

    int pad = (cr.w - 4 >= 14) ? 2 : 1;
    int ix  = cr.x + pad;
    int iw  = std::max(1, cr.w - pad * 2);
    int y   = cr.y + 1;
    int y_end = cr.y + cr.h - 1;
    bool compact_v = (cr.h < 11);

    // Header: mako · Project: <repo_name>  [<branch>]
    if (y < y_end) {
        std::string hdr = "mako · Project: " + (st.repo_name.empty() ? "workspace" : st.repo_name) +
                          "  [" + (st.branch.empty() ? "main" : st.branch) + "]";
        scr.draw_text(ix, y++, iw, hdr, t.fg_bright, t.bg_panel, true);
    }
    if (!compact_v && y < y_end) {
        scr.draw_hline(cr.x + 1, y++, cr.w - 2, "─", t.border, t.bg_panel);
    }

    std::string r1[4], r2[3];
    int gap1 = 1, gap2 = 1;
    welcome_button_labels(iw, r1, gap1, r2, gap2);

    // Row 1 (Open a pane in this project)
    if (y < y_end) {
        scr.draw_text(ix, y++, iw, "Open a pane in this project:", t.cyan, t.bg_panel, true);
    }
    if (y < y_end) {
        const Rgb r1_fgs[4] = {t.yellow, t.cyan, t.purple, t.fg_dim};
        for (int i = 0; i < 4; ++i) {
            if (r1[i].empty()) continue;
            const Rect& br = L.welcome_btn_rects[i];
            if (br.empty()) continue;
            scr.fill_rect(br.x, br.y, br.w, 1, t.bg_selection, r1_fgs[i]);
            scr.draw_text(br.x, br.y, br.w, r1[i], r1_fgs[i], t.bg_selection, true);
        }
        ++y;
    }

    if (!compact_v && y < y_end) ++y; // breathing room

    // Row 2 (Quick actions)
    if (y < y_end) {
        scr.draw_text(ix, y++, iw, "Quick actions:", t.cyan, t.bg_panel, true);
    }
    if (y < y_end) {
        const Rgb r2_fgs[3] = {t.green, t.yellow, t.purple};
        for (int i = 0; i < 3; ++i) {
            const Rect& br = L.welcome_btn_rects[4 + i];
            if (br.empty()) continue;
            scr.fill_rect(br.x, br.y, br.w, 1, t.bg_selection, r2_fgs[i]);
            scr.draw_text(br.x, br.y, br.w, r2[i], r2_fgs[i], t.bg_selection, true);
        }
        ++y;
    }

    if (y < y_end) {
        scr.draw_hline(cr.x + 1, y++, cr.w - 2, "─", t.border, t.bg_panel);
    }

    // Short friendly hints
    static const char* const kHints[3] = {
        "• Type below to chat or run commands in a terminal.",
        "• Drop files or images here, or press Ctrl+V to paste.",
        "• Ctrl+E: New · F4: Accounts/DGX · Ctrl+Y: Memory · Ctrl+F: AgenFK · ?: Help"
    };
    for (int hi = 0; hi < 3 && y < y_end; ++hi, ++y) {
        scr.draw_text(ix, y, iw, kHints[hi], (hi == 2) ? t.cyan : t.fg_dim, t.bg_panel, hi == 2);
    }
}

ChatScrollbar render_center_chat_diff(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L) {
    const Rect& r = L.center_primary;
    if (r.w < 6 || r.h < 3) return {};
    const Theme& t = st.theme;
    bool focused = (st.focused_pane == 1);
    Rgb bfg = focused ? t.border_focus : t.border;
    Rgb tfg = focused ? t.fg_bright : t.cyan;

    bool is_term_pane = (st.model_label.find("Terminal") != std::string::npos);
    std::string chat_title;
    if (!st.pending_diffs.empty()) {
        int di = std::clamp(st.active_diff_idx, 0, static_cast<int>(st.pending_diffs.size()) - 1);
        chat_title = "DIFF · " + st.pending_diffs[static_cast<size_t>(di)].path;
    } else if (is_term_pane) {
        chat_title = "TERMINAL · " + (st.repo_name.empty() ? "~" : st.repo_name);
    } else if (!st.model_label.empty()) {
        chat_title = "CHAT · " + st.model_label;
    } else {
        chat_title = "CHAT";
    }
    if (focused) {
        std::string short_dir = (!st.workspace_dir.empty() && st.workspace_dir != ".")
                                    ? shorten_workspace_dir(st.workspace_dir)
                                    : "";
        int need_crumb = utf8_display_width(short_dir) +
                         (st.git_remote_label.empty() ? 0 : (3 + utf8_display_width(st.git_remote_label)));
        std::string with_dot = "● " + chat_title;
        if (utf8_display_width(with_dot) + need_crumb + 9 < r.w) {
            chat_title = std::move(with_dot);
        }
    }
    scr.draw_box(r.x, r.y, r.w, r.h, chat_title, bfg, tfg, t.bg, true);

    // Optional workspace_dir + git_remote_label breadcrumb on right side of chat box top border
    {
        std::string short_dir = (!st.workspace_dir.empty() && st.workspace_dir != ".")
                                    ? shorten_workspace_dir(st.workspace_dir)
                                    : "";
        std::string crumb;
        if (!short_dir.empty()) crumb = short_dir;
        if (!st.git_remote_label.empty()) {
            if (!crumb.empty()) crumb += " · ";
            crumb += st.git_remote_label;
        }
        if (!crumb.empty()) {
            int title_end = r.x + 4 + utf8_display_width(chat_title);
            int avail_c = (r.x + r.w - 1) - title_end - 1;
            if (avail_c >= 8) {
                if (utf8_display_width(crumb) + 2 > avail_c && !short_dir.empty() && !st.git_remote_label.empty()) {
                    // Trim workspace_dir first so git_remote_label remains legible
                    int rem_w = utf8_display_width(st.git_remote_label);
                    int dir_budget = avail_c - 2 - 3 - rem_w; // 2 spaces + " · "
                    if (dir_budget >= 6) {
                        crumb = utf8_truncate(short_dir, dir_budget - 1) + "… · " + st.git_remote_label;
                    }
                }
                std::string shown = " " + crumb + " ";
                if (utf8_display_width(shown) > avail_c) {
                    shown = " " + utf8_truncate(crumb, std::max(1, avail_c - 3)) + "… ";
                }
                int cw_c = utf8_display_width(shown);
                int cx_c = r.x + r.w - 1 - cw_c;
                if (cx_c > title_end) {
                    scr.draw_text(cx_c, r.y, cw_c, shown, t.cyan, t.bg, false, true);
                }
            }
        }
    }

    int ix = r.x + 1;
    int iw = r.w - 2;
    int iy = r.y + 1;
    int ih = r.h - 2;
    if (iw <= 0 || ih <= 0) return {};

    auto draw_supervisor_banner = [&](int by) {
        if (st.supervisor_alert.empty() || iw <= 0) return;
        scr.fill_rect(ix, by, iw, 1, t.bg_diff_del, t.yellow);
        scr.draw_text(ix + 1, by, std::max(0, iw - 2), st.supervisor_alert, t.yellow, t.bg_diff_del, true);
    };

    if (st.messages.empty() && st.pending_diffs.empty() && !st.live.active) {
        render_welcome_card(scr, st, L);
        if (!st.supervisor_alert.empty()) {
            draw_supervisor_banner(iy + ih - 1);
        }
        return {};
    }

    int alert_h = (!st.supervisor_alert.empty() && ih >= 2) ? 1 : 0;
    int eff_ih  = ih - alert_h;

    const FileDiff* active_diff = nullptr;
    const DiffHunk* active_hunk = nullptr;
    int diff_idx = 0;
    int hunk_idx = 0;
    if (!st.pending_diffs.empty()) {
        diff_idx = std::clamp(st.active_diff_idx, 0, static_cast<int>(st.pending_diffs.size()) - 1);
        active_diff = &st.pending_diffs[static_cast<size_t>(diff_idx)];
        if (!active_diff->hunks.empty()) {
            hunk_idx = std::clamp(st.active_hunk_idx, 0, static_cast<int>(active_diff->hunks.size()) - 1);
            active_hunk = &active_diff->hunks[static_cast<size_t>(hunk_idx)];
        }
    }

    int diff_box_h = 0;
    if (active_diff && eff_ih >= 7) {
        int hunk_lines = active_hunk ? static_cast<int>(active_hunk->lines.size()) : 0;
        int want = std::min(hunk_lines, 6) + 3;
        diff_box_h = std::min(want, std::max(5, eff_ih / 2 + 1));
    }

    int chat_h = std::max(0, eff_ih - diff_box_h);
    int live_bar_h = (st.live.active && chat_h >= 1) ? 1 : 0;
    int stream_h   = std::max(0, chat_h - live_bar_h);

    ChatScrollbar bar;
    const bool bar_active = st.dragging_scrollbar == WorkbenchState::ScrollbarDrag::Primary;
    if (st.live.active) {
        bar = render_stream_with_live(scr, t, st.messages, st.live, st.chat_scroll, ix, iy, iw, stream_h, bar_active);
        if (live_bar_h > 0) {
            render_pacman_activity_bar(scr, t, st.live, ix, iy + stream_h, iw);
        }
    } else {
        bar = render_message_stream(scr, t, st.messages, st.chat_scroll, ix, iy, iw, chat_h, bar_active);
    }

    if (active_diff && diff_box_h >= 4) {
        int dy = iy + chat_h;
        scr.fill_rect(ix, dy, iw, diff_box_h, t.bg_panel, t.fg);

        std::string dec_str;
        Rgb dec_fg = t.yellow;
        if (active_hunk) {
            if (active_hunk->decision == HunkDecision::Accepted)      { dec_str = "ACCEPTED"; dec_fg = t.green; }
            else if (active_hunk->decision == HunkDecision::Rejected) { dec_str = "REJECTED"; dec_fg = t.red; }
            else                                                      { dec_str = "PENDING";  dec_fg = t.yellow; }
        }
        std::string hdr = "[Diff: " + active_diff->path + "  +" +
                          std::to_string(active_diff->added) + " -" +
                          std::to_string(active_diff->removed) + "]";
        int cx = ix;
        cx += scr.draw_text(cx, dy, iw, hdr, t.fg_bright, t.bg_header, true);
        if (!dec_str.empty() && cx + 2 < ix + iw) {
            std::string tag = " (" + std::to_string(hunk_idx + 1) + "/" +
                              std::to_string(active_diff->hunks.size()) + " " + dec_str + ")";
            cx += scr.draw_text(cx, dy, ix + iw - cx, tag, dec_fg, t.bg_header, true);
        }
        if (cx < ix + iw) {
            scr.fill_rect(cx, dy, ix + iw - cx, 1, t.bg_header, t.fg_bright);
        }

        int row = 1;
        if (active_hunk && row < diff_box_h - 1) {
            std::string hhdr = active_hunk->header.empty()
                ? ("@@ -" + std::to_string(active_hunk->old_start) + "," +
                   std::to_string(active_hunk->old_count) + " +" +
                   std::to_string(active_hunk->new_start) + "," +
                   std::to_string(active_hunk->new_count) + " @@")
                : active_hunk->header;
            scr.draw_text(ix, dy + row, iw, " " + hhdr, t.cyan, t.bg_panel, false, true);
            ++row;

            for (size_t li = 0; li < active_hunk->lines.size() && row < diff_box_h - 1; ++li, ++row) {
                const std::string& dl = active_hunk->lines[li];
                Rgb lfg = t.fg_dim;
                Rgb lbg = t.bg_panel;
                if (!dl.empty() && dl[0] == '+') {
                    lfg = t.green;
                    lbg = t.bg_diff_add;
                } else if (!dl.empty() && dl[0] == '-') {
                    lfg = t.red;
                    lbg = t.bg_diff_del;
                }
                scr.fill_rect(ix, dy + row, iw, 1, lbg, lfg);
                scr.draw_text(ix, dy + row, iw, dl, lfg, lbg, false, false);
            }
        }

        int ay = dy + diff_box_h - 1;
        scr.fill_rect(ix, ay, iw, 1, t.bg_input, t.fg);
        int ax = ix + 1;
        const bool all_accepted = active_diff->applied ||
            (!active_diff->hunks.empty() &&
             std::all_of(active_diff->hunks.begin(), active_diff->hunks.end(), [](const DiffHunk& h) {
                 return h.decision == HunkDecision::Accepted;
             }));
        if (all_accepted) {
            ax += scr.draw_text(ax, ay, ix + iw - ax, "✓ Applied  ", t.green, t.bg_input, true);
            ax += scr.draw_text(ax, ay, ix + iw - ax, "[A/Esc]", t.cyan, t.bg_input, true);
            ax += scr.draw_text(ax, ay, ix + iw - ax, " Close  ", t.fg, t.bg_input);
            ax += scr.draw_text(ax, ay, ix + iw - ax, "[z]", t.yellow, t.bg_input, true);
            scr.draw_text(ax, ay, ix + iw - ax, " Restore", t.fg, t.bg_input);
        } else if (r.w < 54) {
            ax += scr.draw_text(ax, ay, ix + iw - ax, "[a]", t.green,  t.bg_input, true);
            ax += scr.draw_text(ax, ay, ix + iw - ax, "Ok ", t.fg, t.bg_input);
            ax += scr.draw_text(ax, ay, ix + iw - ax, "[r]", t.red,    t.bg_input, true);
            ax += scr.draw_text(ax, ay, ix + iw - ax, "No ", t.fg, t.bg_input);
            ax += scr.draw_text(ax, ay, ix + iw - ax, "[A]", t.cyan,   t.bg_input, true);
            ax += scr.draw_text(ax, ay, ix + iw - ax, "All ", t.fg, t.bg_input);
            ax += scr.draw_text(ax, ay, ix + iw - ax, "[z]", t.yellow, t.bg_input, true);
            scr.draw_text(ax, ay, ix + iw - ax, "Undo", t.fg, t.bg_input);
        } else {
            ax += scr.draw_text(ax, ay, ix + iw - ax, "[a]", t.green,  t.bg_input, true);
            ax += scr.draw_text(ax, ay, ix + iw - ax, " Accept  ", t.fg, t.bg_input);
            ax += scr.draw_text(ax, ay, ix + iw - ax, "[r]", t.red,    t.bg_input, true);
            ax += scr.draw_text(ax, ay, ix + iw - ax, " Reject  ", t.fg, t.bg_input);
            ax += scr.draw_text(ax, ay, ix + iw - ax, "[A]", t.cyan,   t.bg_input, true);
            ax += scr.draw_text(ax, ay, ix + iw - ax, " Accept All  ", t.fg, t.bg_input);
            ax += scr.draw_text(ax, ay, ix + iw - ax, "[z]", t.yellow, t.bg_input, true);
            ax += scr.draw_text(ax, ay, ix + iw - ax, " Restore  ", t.fg, t.bg_input);
            ax += scr.draw_text(ax, ay, ix + iw - ax, "[Esc]", t.fg_dim, t.bg_input, true);
            scr.draw_text(ax, ay, ix + iw - ax, " Close", t.fg_dim, t.bg_input);
        }
    }

    if (alert_h > 0) {
        draw_supervisor_banner(iy + ih - 1);
    }
    return bar;
}

ChatScrollbar render_secondary_pane(Screen& scr, const WorkbenchState& st, const Rect& r) {
    if (r.w < 6 || r.h < 3) return {};
    const Theme& t = st.theme;
    std::string title = st.secondary_pane_title.empty()
                            ? "SPLIT PANE (SECONDARY)"
                            : ("SPLIT: " + st.secondary_pane_title);
    scr.draw_box(r.x, r.y, r.w, r.h, title, t.border, t.purple, t.bg, true);

    int ix = r.x + 1;
    int iw = r.w - 2;
    int iy = r.y + 1;
    int ih = r.h - 2;
    if (iw <= 0 || ih <= 0) return {};

    if (st.secondary_messages.empty()) {
        scr.draw_text(ix, iy, iw, "(no messages in secondary pane)", t.fg_dim, t.bg, false, true);
        return {};
    }
    return render_message_stream(scr, t, st.secondary_messages, st.secondary_chat_scroll, ix, iy, iw, ih,
                                 st.dragging_scrollbar == WorkbenchState::ScrollbarDrag::Secondary);
}

void render_bottom_drawer(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L) {
    const Rect& r = L.center_bottom;
    if (r.empty()) return;
    const Theme& t = st.theme;
    bool focused = (st.focused_pane == 3);

    bool is_term_pane = (st.model_label.find("Terminal") != std::string::npos);

    auto draw_composer_area = [&](int x, int y, int w, int h) {
        if (w <= 0 || h <= 0) return;
        scr.fill_rect(x, y, w, h, t.bg_input, t.fg_bright);
        const char* pfx = is_term_pane ? "$ " : "> ";
        Rgb pfx_fg = is_term_pane ? t.yellow : (focused ? t.cyan : t.fg_dim);

        if (st.input_buffer.empty()) {
            int cx = x;
            cx += scr.draw_text(cx, y, w, pfx, pfx_fg, t.bg_input, true);
            if (cx < x + w) {
                scr.put(cx, y, focused ? "█" : "_", focused ? t.cyan : t.fg_dim, t.bg_input);
                ++cx;
            }
            int pavail = std::max(0, x + w - cx);
            if (pavail >= 12) {
                const char* ph = is_term_pane ? " Type a command (cd, ls, git status...)"
                                              : " Ask a question (!ls !cd !rm · /skill · /mcp · /mode)";
                if (utf8_display_width(ph) > pavail) ph = is_term_pane ? " Type a command" : " Ask a question";
                scr.draw_text(cx, y, pavail, ph, t.fg_dim, t.bg_input, false, true);
            }
            return;
        }

        // Split input_buffer into logical lines in a single O(N) pass
        struct LineSlice { size_t start; size_t len; };
        std::vector<LineSlice> slices;
        slices.reserve(8);
        size_t pos = 0;
        const size_t n = st.input_buffer.size();
        while (pos <= n) {
            size_t nl = st.input_buffer.find('\n', pos);
            size_t end = (nl == std::string::npos) ? n : nl;
            slices.push_back({pos, end - pos});
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }

        const size_t clamped_cur = std::min(st.input_cursor, n);
        const ComposerCursorPos cp = compute_composer_cursor_pos(st.input_buffer, clamped_cur);
        const int total_lines = static_cast<int>(slices.size());

        int first_line = st.composer.scroll_line;
        if (cp.line < first_line) first_line = cp.line;
        if (cp.line >= first_line + h) first_line = cp.line - h + 1;
        first_line = std::clamp(first_line, 0, std::max(0, total_lines - h));

        for (int row = 0; row < h && (first_line + row) < total_lines; ++row) {
            const int li = first_line + row;
            const int ry = y + row;
            int cx = x;
            if (li == 0) {
                cx += scr.draw_text(cx, ry, w, pfx, pfx_fg, t.bg_input, true);
            } else {
                cx += scr.draw_text(cx, ry, w, "┆ ", t.fg_dim, t.bg_input, false, true);
            }
            const int avail = std::max(0, x + w - cx - 1);
            const std::string_view lsv(st.input_buffer.data() + slices[static_cast<size_t>(li)].start,
                                       slices[static_cast<size_t>(li)].len);

            if (li != cp.line) {
                if (avail > 0 && !lsv.empty()) {
                    scr.draw_text(cx, ry, avail + 1, std::string(lsv), t.fg_bright, t.bg_input);
                }
                continue;
            }

            // Cursor line: horizontal scroll so cursor stays inside [0, avail]
            const size_t cur_in_line = std::min<size_t>(static_cast<size_t>(cp.col_bytes), lsv.size());
            size_t hstart = 0;
            if (avail > 1 && cp.col_cols > avail) {
                int target_skip = cp.col_cols - avail;
                int skipped = 0;
                while (hstart < cur_in_line && skipped < target_skip) {
                    uint32_t code = 0;
                    size_t adv = utf8_next_codepoint(lsv, hstart, code);
                    if (adv == 0) break;
                    skipped += std::max(0, utf8_codepoint_width(code));
                    hstart += adv;
                }
            }

            if (cur_in_line > hstart && cx < x + w) {
                std::string before(lsv.substr(hstart, cur_in_line - hstart));
                cx += scr.draw_text(cx, ry, std::max(0, x + w - cx), before, t.fg_bright, t.bg_input);
            }

            if (cur_in_line < lsv.size()) {
                uint32_t code = 0;
                size_t adv = utf8_next_codepoint(lsv, cur_in_line, code);
                if (adv == 0) adv = 1;
                std::string under(lsv.substr(cur_in_line, adv));
                if (cx < x + w) {
                    cx += scr.draw_text(cx, ry, std::max(0, x + w - cx), under,
                                        t.bg_input, focused ? t.cyan : t.fg_dim, true);
                }
                if (cur_in_line + adv < lsv.size() && cx < x + w) {
                    std::string after(lsv.substr(cur_in_line + adv));
                    scr.draw_text(cx, ry, std::max(0, x + w - cx), after, t.fg_bright, t.bg_input);
                }
            } else if (cx < x + w) {
                scr.put(cx, ry, focused ? "█" : "_", focused ? t.cyan : t.fg_dim, t.bg_input);
            }
        }
    };

    auto draw_attachment_bar = [&]() {
        if (L.attachment_bar_rect.empty() || st.pending_attachments.empty()) return;
        const Rect& ar = L.attachment_bar_rect;
        scr.fill_rect(ar.x, ar.y, ar.w, 1, t.bg_sidebar, t.fg_dim);
        if (ar.w >= 20) {
            scr.draw_text(ar.x, ar.y, 8, "Attach: ", t.cyan, t.bg_sidebar, true);
        }
        int hidden = 0;
        for (size_t i = 0; i < st.pending_attachments.size(); ++i) {
            if (i >= L.attachment_chip_rects.size() || L.attachment_chip_rects[i].empty()) {
                ++hidden;
                continue;
            }
            const Rect& cr = L.attachment_chip_rects[i];
            const auto& att = st.pending_attachments[i];
            Rgb chip_fg = t.fg_bright;
            switch (att.kind) {
                case AttachmentKind::Image:       chip_fg = t.purple;    break;
                case AttachmentKind::FileCode:    chip_fg = t.green;     break;
                case AttachmentKind::Directory:   chip_fg = t.yellow;    break;
                case AttachmentKind::Url:         chip_fg = t.cyan;      break;
                case AttachmentKind::TextSnippet: chip_fg = t.fg_bright; break;
            }
            std::string chip = format_attachment_chip(att, true);
            scr.fill_rect(cr.x, cr.y, cr.w, 1, t.bg_selection, chip_fg);
            scr.draw_text(cr.x, cr.y, cr.w, chip, chip_fg, t.bg_selection, true);
        }
        if (hidden > 0) {
            std::string more = "+" + std::to_string(hidden);
            int mw = utf8_display_width(more);
            if (mw < ar.w) {
                scr.draw_text(ar.x + ar.w - mw, ar.y, mw, more, t.yellow, t.bg_sidebar, true);
            }
        }
    };

    auto draw_mode_pill = [&]() {
        if (L.prompt_mode_rect.empty()) return;
        const Rect& mr = L.prompt_mode_rect;
        std::string pill = format_mode_pill(st.execution_mode, mr.w);
        if (pill.empty()) return;
        Rgb mfg = (st.execution_mode == 0) ? t.cyan : ((st.execution_mode == 2) ? t.green : t.yellow);
        scr.fill_rect(mr.x, mr.y, mr.w, 1, t.bg_selection, mfg);
        scr.draw_text(mr.x, mr.y, mr.w, pill, mfg, t.bg_selection, true);
    };

    if (!L.bottom_is_full_drawer || r.h < 3) {
        Rect cr = !L.composer_rect.empty() ? L.composer_rect : Rect{r.x, r.y, r.w, r.h};
        int input_w = cr.w;
        if (cr.h == 1 && !L.prompt_mode_rect.empty() && L.prompt_mode_rect.y == cr.y) {
            input_w = std::max(0, L.prompt_mode_rect.x - cr.x);
        }
        if (!L.attachment_bar_rect.empty()) {
            draw_attachment_bar();
        }
        draw_composer_area(cr.x, cr.y, input_w, cr.h);
        draw_mode_pill();
        return;
    }

    Rgb bfg = focused ? t.border_focus : t.border;
    Rgb tfg = focused ? t.fg_bright : t.cyan;
    const int total_comp_lines = count_composer_lines(st.input_buffer);
    std::string box_title = is_term_pane ? "SHELL COMMAND" : "MESSAGE";
    if (!L.bottom_cockpit.empty()) box_title += " & COCKPIT";
    if (total_comp_lines > 1) {
        const ComposerCursorPos cp = compute_composer_cursor_pos(st.input_buffer, st.input_cursor);
        box_title += " [" + std::to_string(cp.line + 1) + "/" + std::to_string(total_comp_lines) + "]";
    }
    if (focused) box_title = "● " + box_title;

    // draw_box starts the padded title at x + 2. Leave two border cells before the badge.
    const int title_w = L.prompt_mode_rect.empty() ? r.w - 5 : L.prompt_mode_rect.x - r.x - 6;
    if (utf8_display_width(box_title) > title_w) {
        box_title = title_w > 0 ? utf8_truncate(box_title, title_w - 1) + "…" : "";
    } else {
        auto add_hint = [&](const char* hint) {
            if (utf8_display_width(box_title) + utf8_display_width(hint) <= title_w) box_title += hint;
        };
        if (total_comp_lines == 1) add_hint(is_term_pane ? " · Enter to run" : " · Enter to send");
        add_hint(" · Shift+↵ newline");
        if (!is_term_pane && total_comp_lines == 1) add_hint(" · F6 model");
    }
    scr.draw_box(r.x, r.y, r.w, r.h, box_title, bfg, tfg, t.bg_panel, true);
    draw_mode_pill();

    int ix = r.x + 1;
    int iw = r.w - 2;
    int iy = r.y + 1;
    int ih = r.h - 2;
    if (iw <= 0 || ih <= 0) return;

    const Rect comp_r = !L.composer_rect.empty() ? L.composer_rect : Rect{ix, iy + ih - 1, iw, 1};
    int logs_end_y = (!L.attachment_bar_rect.empty()) ? L.attachment_bar_rect.y : comp_r.y;

    int log_y = iy;
    if (!L.bottom_cockpit.empty()) {
        render_bottom_cockpit_strip(scr, st, L.bottom_cockpit);
        log_y = L.bottom_cockpit.y + L.bottom_cockpit.h;
        if (log_y < logs_end_y) {
            scr.draw_hline(ix, log_y, iw, "─", t.border, t.bg_panel);
            ++log_y;
        }
    }

    // Keep the MESSAGE composer box clean and uncluttered: never dump internal [collie]/[dir]/[mako]
    // diagnostic logs on top of the typing prompt (users can inspect logs anytime via /logs).
    draw_attachment_bar();
    draw_composer_area(comp_r.x, comp_r.y, comp_r.w, comp_r.h);
}

} // namespace wh::tui
