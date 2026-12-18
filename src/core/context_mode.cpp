#include "harness/context_mode.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace wh {

namespace {

uint32_t estimate_tokens_fast(const std::string& s) {
    if (s.empty()) return 0;
    return std::max<uint32_t>(1u, static_cast<uint32_t>((s.size() + 3u) / 4u));
}

std::string ascii_lower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string trim_ws_sv(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

std::string collapse_ws(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool in_ws = false;
    for (unsigned char c : s) {
        if (std::isspace(c)) {
            if (!out.empty()) in_ws = true;
        } else {
            if (in_ws) {
                out.push_back(' ');
                in_ws = false;
            }
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

bool is_word_char(char c) {
    unsigned char uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || c == '_';
}

bool contains_word(std::string_view haystack, std::string_view needle) {
    if (needle.empty() || haystack.size() < needle.size()) return false;
    size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string_view::npos) {
        bool left_ok  = (pos == 0) || !is_word_char(haystack[pos - 1]);
        bool right_ok = (pos + needle.size() == haystack.size()) ||
                        !is_word_char(haystack[pos + needle.size()]);
        if (left_ok && right_ok) return true;
        pos += 1;
    }
    return false;
}

std::string strip_ansi(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    const size_t n = raw.size();
    size_t i = 0;
    while (i < n) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == 0x1B) {
            if (i + 1 >= n) {
                ++i;
                break;
            }
            unsigned char nxt = static_cast<unsigned char>(raw[i + 1]);
            if (nxt == '[') {
                i += 2;
                while (i < n) {
                    unsigned char b = static_cast<unsigned char>(raw[i]);
                    ++i;
                    if (b >= 0x40 && b <= 0x7E) break;
                }
                continue;
            }
            if (nxt == ']') {
                i += 2;
                while (i < n) {
                    if (raw[i] == '\x07') {
                        ++i;
                        break;
                    }
                    if (raw[i] == '\x1B' && i + 1 < n && raw[i + 1] == '\\') {
                        i += 2;
                        break;
                    }
                    ++i;
                }
                continue;
            }
            if (nxt == '(' || nxt == ')' || nxt == '*' || nxt == '+') {
                i += std::min<size_t>(3, n - i);
                continue;
            }
            i += 2;
            continue;
        }
        if (c == '\0' || c == '\b') {
            ++i;
            continue;
        }
        out.push_back(raw[i]);
        ++i;
    }
    return out;
}

std::string collapse_cr_line(std::string_view line) {
    if (line.find('\r') == std::string_view::npos) {
        return std::string(line);
    }
    std::string_view last_nonempty;
    size_t start = 0;
    while (start <= line.size()) {
        size_t cr = line.find('\r', start);
        size_t end = (cr == std::string_view::npos) ? line.size() : cr;
        std::string_view seg = line.substr(start, end - start);
        bool has_content = false;
        for (unsigned char c : seg) {
            if (!std::isspace(c)) {
                has_content = true;
                break;
            }
        }
        if (has_content) {
            last_nonempty = seg;
        }
        if (cr == std::string_view::npos) break;
        start = cr + 1;
    }
    return std::string(last_nonempty);
}

uint8_t signal_priority(const std::string& line) {
    if (line.empty()) return 0;
    const std::string low = ascii_lower(line);

    if (low.find("error:") != std::string::npos ||
        low.find("fatal:") != std::string::npos ||
        low.find("fatal error") != std::string::npos ||
        line.find("FAILED") != std::string::npos ||
        contains_word(line, "FAIL") ||
        contains_word(low, "failed") ||
        contains_word(low, "failure") ||
        low.find("assert") != std::string::npos ||
        low.find("exception") != std::string::npos ||
        low.find("traceback") != std::string::npos ||
        contains_word(low, "panic") ||
        low.find("panic:") != std::string::npos) {
        return 3;
    }

    if (low.find("warning:") != std::string::npos) {
        return 2;
    }

    if (contains_word(line, "PASS") || contains_word(low, "passed")) {
        return 1;
    }

    return 0;
}

std::string near_dup_skeleton(const std::string& line) {
    std::string out;
    out.reserve(line.size());
    size_t i = 0;
    const size_t n = line.size();
    while (i < n) {
        const bool prev_is_ident = (i > 0) &&
            (std::isalpha(static_cast<unsigned char>(line[i - 1])) != 0 || line[i - 1] == '_');
        if (!prev_is_ident && line[i] == '0' && i + 1 < n && (line[i + 1] == 'x' || line[i + 1] == 'X')) {
            i += 2;
            while (i < n && std::isxdigit(static_cast<unsigned char>(line[i]))) ++i;
            if (out.empty() || out.back() != '#') out.push_back('#');
            continue;
        }
        if (!prev_is_ident && std::isdigit(static_cast<unsigned char>(line[i]))) {
            while (i < n && (std::isdigit(static_cast<unsigned char>(line[i])) || line[i] == '.')) ++i;
            if (out.empty() || out.back() != '#') out.push_back('#');
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(line[i]))) {
            while (i < n && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
            continue;
        }
        out.push_back(line[i]);
        ++i;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string clip_single_line(const std::string& line, size_t max_len) {
    if (line.size() <= max_len) return line;
    if (max_len <= 3) return line.substr(0, max_len);
    return line.substr(0, max_len - 3) + "...";
}

struct DedupEntry {
    std::string text;
    uint32_t    orig_lines       = 1;
    uint8_t     signal           = 0;
    bool        is_repeat_marker = false;
};

std::string format_omission_marker(uint32_t omitted_count, int saved_pct_int) {
    std::ostringstream oss;
    oss << "... [omitted " << omitted_count << " lines, saved " << saved_pct_int << "% tokens] ...";
    return oss.str();
}

enum class LangKind : uint8_t {
    Unknown = 0,
    Cpp     = 1,
    TsJs    = 2,
    Python  = 3,
    Rust    = 4,
    Go      = 5
};

LangKind detect_language(const std::filesystem::path& p) {
    std::string ext = ascii_lower(p.extension().generic_string());
    if (ext == ".h" || ext == ".hh" || ext == ".hpp" || ext == ".hxx" ||
        ext == ".c" || ext == ".cc" || ext == ".cpp" || ext == ".cxx" || ext == ".inl") {
        return LangKind::Cpp;
    }
    if (ext == ".ts" || ext == ".tsx" || ext == ".js" || ext == ".jsx" ||
        ext == ".mjs" || ext == ".cjs") {
        return LangKind::TsJs;
    }
    if (ext == ".py" || ext == ".pyi") {
        return LangKind::Python;
    }
    if (ext == ".rs") {
        return LangKind::Rust;
    }
    if (ext == ".go") {
        return LangKind::Go;
    }
    return LangKind::Unknown;
}

bool should_skip_dir(const std::string& name) {
    if (name.empty()) return true;
    static const std::unordered_set<std::string> kSkipDirs = {
        ".git", ".hg", ".svn", ".harness", ".cache", ".next", ".nuxt",
        ".venv", "venv", ".tox", ".mypy_cache", ".pytest_cache", "__pycache__",
        ".idea", ".vscode", "node_modules", "build", "target", "dist", "out",
        "vendor", "third_party", "cmake-build-debug", "cmake-build-release"
    };
    if (kSkipDirs.count(name) > 0) return true;
    if (name[0] == '.') return true;
    return false;
}

bool is_binary_file(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::in | std::ios::binary);
    if (!in.is_open()) return true;
    char buf[512];
    in.read(buf, sizeof(buf));
    std::streamsize n = in.gcount();
    for (std::streamsize i = 0; i < n; ++i) {
        if (buf[i] == '\0') return true;
    }
    return false;
}

std::string clean_signature(std::string_view raw, size_t max_len = 96) {
    std::string s = collapse_ws(raw);
    while (!s.empty() && (s.back() == '{' || s.back() == ';' || s.back() == ' ')) {
        s.pop_back();
    }
    if (s.size() > max_len) {
        s = s.substr(0, max_len - 3) + "...";
    }
    return s;
}

bool starts_with_kw(std::string_view s, std::string_view kw) {
    if (s.size() < kw.size()) return false;
    if (s.substr(0, kw.size()) != kw) return false;
    if (s.size() == kw.size()) return true;
    char next = s[kw.size()];
    return !is_word_char(next);
}

std::string strip_c_comments_line(std::string_view line, bool& in_block_comment) {
    std::string out;
    out.reserve(line.size());
    bool in_str = false;
    char quote = '\0';
    const size_t n = line.size();
    for (size_t i = 0; i < n; ++i) {
        if (in_block_comment) {
            if (line[i] == '*' && i + 1 < n && line[i + 1] == '/') {
                in_block_comment = false;
                ++i;
            }
            continue;
        }
        if (in_str) {
            out.push_back(line[i]);
            if (line[i] == '\\' && i + 1 < n) {
                out.push_back(line[++i]);
                continue;
            }
            if (line[i] == quote) {
                in_str = false;
            }
            continue;
        }
        if (line[i] == '"' || line[i] == '\'') {
            in_str = true;
            quote = line[i];
            out.push_back(line[i]);
            continue;
        }
        if (line[i] == '/' && i + 1 < n && line[i + 1] == '/') {
            break;
        }
        if (line[i] == '/' && i + 1 < n && line[i + 1] == '*') {
            in_block_comment = true;
            ++i;
            continue;
        }
        out.push_back(line[i]);
    }
    return out;
}

void scan_braces_outside_strings(std::string_view code, int& opens, int& closes) {
    opens = 0;
    closes = 0;
    bool in_str = false;
    char quote = '\0';
    for (size_t i = 0; i < code.size(); ++i) {
        if (in_str) {
            if (code[i] == '\\' && i + 1 < code.size()) {
                ++i;
                continue;
            }
            if (code[i] == quote) in_str = false;
            continue;
        }
        if (code[i] == '"' || code[i] == '\'') {
            in_str = true;
            quote = code[i];
            continue;
        }
        if (code[i] == '{') ++opens;
        else if (code[i] == '}') ++closes;
    }
}

void extract_cpp_symbols(const std::string& rel_path,
                         const std::string& content,
                         std::vector<RepoMapSymbol>& out) {
    enum class BlockKind : uint8_t { Namespace, Type, Other };
    std::vector<BlockKind> stack;
    BlockKind pending_kind = BlockKind::Other;
    bool has_pending_kind = false;
    bool in_block_comment = false;

    auto inside_func_or_other = [&]() -> bool {
        for (BlockKind k : stack) {
            if (k == BlockKind::Other) return true;
        }
        return false;
    };

    auto inside_type = [&]() -> bool {
        return !stack.empty() && stack.back() == BlockKind::Type;
    };

    std::istringstream iss(content);
    std::string raw_line;
    int line_no = 0;
    while (std::getline(iss, raw_line)) {
        ++line_no;
        if (!raw_line.empty() && raw_line.back() == '\r') raw_line.pop_back();

        std::string code = strip_c_comments_line(raw_line, in_block_comment);
        std::string trimmed = trim_ws_sv(code);

        if (!trimmed.empty() && trimmed[0] != '#' && !inside_func_or_other()) {
            bool matched_type_or_ns = false;

            if (starts_with_kw(trimmed, "namespace") &&
                trimmed.find('=') == std::string::npos) {
                std::string sig = clean_signature(trimmed);
                if (sig != "namespace") {
                    out.push_back({rel_path, line_no, "namespace", sig});
                }
                pending_kind = BlockKind::Namespace;
                has_pending_kind = true;
                matched_type_or_ns = true;
            } else if (starts_with_kw(trimmed, "enum")) {
                bool is_fwd = (trimmed.find('{') == std::string::npos && !trimmed.empty() && trimmed.back() == ';');
                if (!is_fwd) {
                    std::string kind = (trimmed.find("enum class") == 0 || trimmed.find("enum struct") == 0)
                        ? "enum class" : "enum";
                    out.push_back({rel_path, line_no, kind, clean_signature(trimmed)});
                    pending_kind = BlockKind::Other;
                    has_pending_kind = true;
                }
                matched_type_or_ns = true;
            } else if (starts_with_kw(trimmed, "class") || starts_with_kw(trimmed, "struct")) {
                std::string kind = starts_with_kw(trimmed, "class") ? "class" : "struct";
                size_t kw_len = kind.size();
                std::string rest = trim_ws_sv(trimmed.substr(kw_len));
                size_t id_end = 0;
                while (id_end < rest.size() && (is_word_char(rest[id_end]) || rest[id_end] == ':')) {
                    ++id_end;
                }
                std::string after_name = trim_ws_sv(rest.substr(id_end));
                bool looks_like_def = false;
                if (id_end > 0) {
                    if (after_name.empty() ||
                        after_name[0] == '{' ||
                        after_name[0] == ':' ||
                        starts_with_kw(after_name, "final")) {
                        looks_like_def = true;
                    }
                }
                if (looks_like_def) {
                    out.push_back({rel_path, line_no, kind, clean_signature(trimmed)});
                    pending_kind = BlockKind::Type;
                    has_pending_kind = true;
                }
                matched_type_or_ns = true;
            }

            if (!matched_type_or_ns && !inside_type()) {
                static const char* kControlKws[] = {
                    "if", "else", "for", "while", "switch", "catch", "return", "do",
                    "case", "default", "using", "typedef", "friend", "template",
                    "public", "private", "protected", "static_assert", "delete",
                    "throw", "try", "goto", "break", "continue", "extern"
                };
                bool is_ctrl = false;
                for (const char* kw : kControlKws) {
                    if (starts_with_kw(trimmed, kw)) {
                        is_ctrl = true;
                        break;
                    }
                }

                if (!is_ctrl) {
                    size_t lparen = trimmed.find('(');
                    if (lparen != std::string::npos && lparen >= 3) {
                        std::string before = trim_ws_sv(trimmed.substr(0, lparen));
                        bool has_eq = (before.find('=') != std::string::npos) &&
                                      (before.find("operator") == std::string::npos);
                        bool has_ret_and_name = (before.find(' ') != std::string::npos ||
                                                 before.find('\t') != std::string::npos ||
                                                 before.find('*') != std::string::npos ||
                                                 before.find('&') != std::string::npos);
                        bool has_open_brace = (trimmed.find('{') != std::string::npos);
                        bool ends_param_or_qual = (!trimmed.empty() &&
                                                   (trimmed.back() == ')' ||
                                                    trimmed.back() == ',' ||
                                                    trimmed.back() == '{' ||
                                                    trimmed.ends_with("const") ||
                                                    trimmed.ends_with("noexcept") ||
                                                    trimmed.ends_with("override")));
                        if (!has_eq && has_ret_and_name && (has_open_brace || ends_param_or_qual)) {
                            std::string sig = clean_signature(trimmed);
                            if (!sig.empty() && sig.back() == ',') {
                                sig += " ...";
                            }
                            out.push_back({rel_path, line_no, "fn", sig});
                            pending_kind = BlockKind::Other;
                            has_pending_kind = true;
                        }
                    }
                }
            }
        }

        int opens = 0, closes = 0;
        scan_braces_outside_strings(code, opens, closes);
        for (int k = 0; k < opens; ++k) {
            if (has_pending_kind) {
                stack.push_back(pending_kind);
                has_pending_kind = false;
            } else {
                stack.push_back(BlockKind::Other);
            }
        }
        for (int k = 0; k < closes; ++k) {
            if (!stack.empty()) stack.pop_back();
        }
        if (has_pending_kind && !trimmed.empty() && trimmed.back() == ';' && opens == 0) {
            has_pending_kind = false;
        }
    }
}

void extract_ts_js_symbols(const std::string& rel_path,
                           const std::string& content,
                           std::vector<RepoMapSymbol>& out) {
    bool in_block_comment = false;
    std::istringstream iss(content);
    std::string raw_line;
    int line_no = 0;
    while (std::getline(iss, raw_line)) {
        ++line_no;
        if (!raw_line.empty() && raw_line.back() == '\r') raw_line.pop_back();
        std::string code = strip_c_comments_line(raw_line, in_block_comment);
        size_t indent = 0;
        while (indent < code.size() && (code[indent] == ' ' || code[indent] == '\t')) ++indent;
        std::string trimmed = trim_ws_sv(code);
        if (trimmed.empty()) continue;

        bool is_export = starts_with_kw(trimmed, "export");
        std::string body = trimmed;
        if (is_export) {
            body = trim_ws_sv(body.substr(6));
            if (starts_with_kw(body, "default")) {
                body = trim_ws_sv(body.substr(7));
            }
        }
        if (starts_with_kw(body, "declare")) {
            body = trim_ws_sv(body.substr(7));
        }

        if (!is_export && indent > 0) continue;

        if (starts_with_kw(body, "async")) {
            std::string after_async = trim_ws_sv(body.substr(5));
            if (starts_with_kw(after_async, "function")) {
                out.push_back({rel_path, line_no, "function", clean_signature(trimmed)});
                continue;
            }
        }
        if (starts_with_kw(body, "function")) {
            out.push_back({rel_path, line_no, "function", clean_signature(trimmed)});
        } else if (starts_with_kw(body, "abstract")) {
            std::string after_abs = trim_ws_sv(body.substr(8));
            if (starts_with_kw(after_abs, "class")) {
                out.push_back({rel_path, line_no, "class", clean_signature(trimmed)});
            }
        } else if (starts_with_kw(body, "class")) {
            out.push_back({rel_path, line_no, "class", clean_signature(trimmed)});
        } else if (starts_with_kw(body, "interface")) {
            out.push_back({rel_path, line_no, "interface", clean_signature(trimmed)});
        } else if (starts_with_kw(body, "type")) {
            out.push_back({rel_path, line_no, "type", clean_signature(trimmed)});
        } else if (starts_with_kw(body, "enum")) {
            out.push_back({rel_path, line_no, "enum", clean_signature(trimmed)});
        } else if (is_export && starts_with_kw(body, "const") &&
                   trimmed.find("=>") != std::string::npos) {
            out.push_back({rel_path, line_no, "const fn", clean_signature(trimmed)});
        }
    }
}

void extract_python_symbols(const std::string& rel_path,
                            const std::string& content,
                            std::vector<RepoMapSymbol>& out) {
    bool in_triple_double = false;
    bool in_triple_single = false;

    std::istringstream iss(content);
    std::string raw_line;
    int line_no = 0;
    while (std::getline(iss, raw_line)) {
        ++line_no;
        if (!raw_line.empty() && raw_line.back() == '\r') raw_line.pop_back();

        size_t indent = 0;
        while (indent < raw_line.size() && (raw_line[indent] == ' ' || raw_line[indent] == '\t')) {
            indent += (raw_line[indent] == '\t') ? 4u : 1u;
        }
        std::string trimmed = trim_ws_sv(raw_line);
        if (trimmed.empty() || trimmed[0] == '#') continue;

        auto count_tok = [](const std::string& s, const char* tok) -> size_t {
            size_t cnt = 0, p = 0;
            while ((p = s.find(tok, p)) != std::string::npos) {
                ++cnt;
                p += 3;
            }
            return cnt;
        };
        if (in_triple_double) {
            if (count_tok(trimmed, "\"\"\"") % 2 == 1) in_triple_double = false;
            continue;
        }
        if (in_triple_single) {
            if (count_tok(trimmed, "'''") % 2 == 1) in_triple_single = false;
            continue;
        }
        if (trimmed.starts_with("\"\"\"")) {
            if (count_tok(trimmed, "\"\"\"") % 2 == 1) in_triple_double = true;
            continue;
        }
        if (trimmed.starts_with("'''")) {
            if (count_tok(trimmed, "'''") % 2 == 1) in_triple_single = true;
            continue;
        }

        if (indent > 4) continue;

        size_t hash_pos = trimmed.find(" #");
        std::string sig_src = (hash_pos != std::string::npos) ? trimmed.substr(0, hash_pos) : trimmed;

        if (starts_with_kw(sig_src, "class")) {
            out.push_back({rel_path, line_no, "class", clean_signature(sig_src)});
        } else if (starts_with_kw(sig_src, "def")) {
            out.push_back({rel_path, line_no, "def", clean_signature(sig_src)});
        } else if (starts_with_kw(sig_src, "async")) {
            std::string rest = trim_ws_sv(sig_src.substr(5));
            if (starts_with_kw(rest, "def")) {
                out.push_back({rel_path, line_no, "async def", clean_signature(sig_src)});
            }
        }
    }
}

void extract_rust_symbols(const std::string& rel_path,
                          const std::string& content,
                          std::vector<RepoMapSymbol>& out) {
    bool in_block_comment = false;
    std::istringstream iss(content);
    std::string raw_line;
    int line_no = 0;
    while (std::getline(iss, raw_line)) {
        ++line_no;
        if (!raw_line.empty() && raw_line.back() == '\r') raw_line.pop_back();
        std::string code = strip_c_comments_line(raw_line, in_block_comment);
        size_t indent = 0;
        while (indent < code.size() && (code[indent] == ' ' || code[indent] == '\t')) ++indent;
        std::string trimmed = trim_ws_sv(code);
        if (trimmed.empty() || trimmed[0] == '#') continue;

        std::string body = trimmed;
        bool is_pub = false;
        if (starts_with_kw(body, "pub")) {
            is_pub = true;
            size_t p = 3;
            while (p < body.size() && std::isspace(static_cast<unsigned char>(body[p]))) ++p;
            if (p < body.size() && body[p] == '(') {
                size_t close = body.find(')', p);
                if (close != std::string::npos) p = close + 1;
            }
            body = trim_ws_sv(body.substr(p));
        }

        if (!is_pub && indent > 0) continue;

        std::string fn_body = body;
        for (int pass = 0; pass < 3; ++pass) {
            if (starts_with_kw(fn_body, "async")) {
                fn_body = trim_ws_sv(fn_body.substr(5));
            } else if (starts_with_kw(fn_body, "unsafe")) {
                fn_body = trim_ws_sv(fn_body.substr(6));
            } else if (starts_with_kw(fn_body, "const")) {
                fn_body = trim_ws_sv(fn_body.substr(5));
            } else {
                break;
            }
        }

        if (starts_with_kw(fn_body, "fn")) {
            out.push_back({rel_path, line_no, is_pub ? "pub fn" : "fn", clean_signature(trimmed)});
        } else if (starts_with_kw(body, "struct")) {
            out.push_back({rel_path, line_no, is_pub ? "pub struct" : "struct", clean_signature(trimmed)});
        } else if (starts_with_kw(body, "enum")) {
            out.push_back({rel_path, line_no, is_pub ? "pub enum" : "enum", clean_signature(trimmed)});
        } else if (starts_with_kw(body, "trait")) {
            out.push_back({rel_path, line_no, is_pub ? "pub trait" : "trait", clean_signature(trimmed)});
        } else if (is_pub && starts_with_kw(body, "type")) {
            out.push_back({rel_path, line_no, "pub type", clean_signature(trimmed)});
        } else if (is_pub && starts_with_kw(body, "mod")) {
            out.push_back({rel_path, line_no, "pub mod", clean_signature(trimmed)});
        }
    }
}

void extract_go_symbols(const std::string& rel_path,
                        const std::string& content,
                        std::vector<RepoMapSymbol>& out) {
    bool in_block_comment = false;
    std::istringstream iss(content);
    std::string raw_line;
    int line_no = 0;
    while (std::getline(iss, raw_line)) {
        ++line_no;
        if (!raw_line.empty() && raw_line.back() == '\r') raw_line.pop_back();
        std::string code = strip_c_comments_line(raw_line, in_block_comment);
        if (code.empty() || code[0] == ' ' || code[0] == '\t') continue;
        std::string trimmed = trim_ws_sv(code);
        if (trimmed.empty()) continue;

        if (starts_with_kw(trimmed, "func")) {
            out.push_back({rel_path, line_no, "func", clean_signature(trimmed)});
        } else if (starts_with_kw(trimmed, "type")) {
            out.push_back({rel_path, line_no, "type", clean_signature(trimmed)});
        }
    }
}

} // namespace

CompressedOutput compress_tool_output(
    const std::string& raw,
    size_t max_chars,
    uint32_t head_lines,
    uint32_t tail_lines) {

    CompressedOutput out;
    out.raw_bytes = raw.size();
    if (raw.empty()) {
        return out;
    }

    std::string cleaned = strip_ansi(raw);

    std::vector<std::string> lines;
    {
        size_t pos = 0;
        const size_t n = cleaned.size();
        while (pos < n) {
            size_t nl = cleaned.find('\n', pos);
            size_t end = (nl == std::string::npos) ? n : nl;
            size_t seg_end = end;
            if (seg_end > pos && cleaned[seg_end - 1] == '\r') {
                if (nl != std::string::npos) {
                    --seg_end;
                }
            }
            std::string_view sv(cleaned.data() + pos, seg_end - pos);
            lines.push_back(collapse_cr_line(sv));
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
    }

    out.raw_lines = static_cast<uint32_t>(lines.size());
    if (max_chars == 0) {
        out.omitted_lines = out.raw_lines;
        out.savings_pct = 100.0f;
        return out;
    }

    std::vector<DedupEntry> deduped;
    deduped.reserve(lines.size());

    size_t idx = 0;
    while (idx < lines.size()) {
        const std::string& cur = lines[idx];
        const uint8_t cur_sig = signal_priority(cur);

        if (trim_ws_sv(cur).empty()) {
            uint32_t blank_run = 1;
            while (idx + blank_run < lines.size() &&
                   trim_ws_sv(lines[idx + blank_run]).empty()) {
                ++blank_run;
            }
            deduped.push_back({std::string(), blank_run, 0, false});
            idx += blank_run;
            continue;
        }

        const std::string cur_skel = (cur_sig == 0) ? near_dup_skeleton(cur) : std::string();
        uint32_t run = 1;
        while (idx + run < lines.size()) {
            const std::string& nxt = lines[idx + run];
            if (nxt == cur) {
                ++run;
                continue;
            }
            if (cur_sig == 0 && signal_priority(nxt) == 0 && !cur_skel.empty()) {
                if (near_dup_skeleton(nxt) == cur_skel) {
                    ++run;
                    continue;
                }
            }
            break;
        }

        if (run >= 2) {
            deduped.push_back({cur, 1, cur_sig, false});
            std::string rep_line = "... (repeated " + std::to_string(run) + "x)";
            deduped.push_back({std::move(rep_line), run - 1, 0, true});
        } else {
            deduped.push_back({cur, 1, cur_sig, false});
        }
        idx += run;
    }

    size_t deduped_total_chars = 0;
    for (size_t i = 0; i < deduped.size(); ++i) {
        deduped_total_chars += deduped[i].text.size() + (i + 1 < deduped.size() ? 1u : 0u);
    }

    const size_t max_window_lines = static_cast<size_t>(head_lines) + static_cast<size_t>(tail_lines);
    if (deduped_total_chars <= max_chars && deduped.size() <= max_window_lines) {
        std::string assembled;
        assembled.reserve(deduped_total_chars);
        uint32_t kept = 0;
        for (size_t i = 0; i < deduped.size(); ++i) {
            if (i > 0) assembled.push_back('\n');
            assembled += deduped[i].text;
            if (!deduped[i].is_repeat_marker) ++kept;
        }
        out.text = std::move(assembled);
        out.out_bytes = out.text.size();
        out.kept_lines = std::min(kept, out.raw_lines);
        out.omitted_lines = (out.raw_lines > out.kept_lines) ? (out.raw_lines - out.kept_lines) : 0u;
        out.savings_pct = (out.out_bytes < out.raw_bytes)
            ? (100.0f * static_cast<float>(out.raw_bytes - out.out_bytes) / static_cast<float>(out.raw_bytes))
            : 0.0f;
        return out;
    }

    const size_t n_entries = deduped.size();
    const size_t per_line_cap = std::max<size_t>(64u, std::min<size_t>(400u, max_chars / 3u));

    std::vector<std::string> clipped(n_entries);
    for (size_t i = 0; i < n_entries; ++i) {
        clipped[i] = clip_single_line(deduped[i].text, per_line_cap);
    }

    std::vector<bool> keep(n_entries, false);
    constexpr size_t kMarkerOverhead = 56;
    const size_t content_budget = (max_chars > kMarkerOverhead * 2)
        ? (max_chars - kMarkerOverhead * 2)
        : (max_chars / 2);

    size_t used_chars = 0;

    auto try_keep = [&](size_t i, size_t cap) -> bool {
        if (i >= n_entries || keep[i]) return false;
        const size_t cost = clipped[i].size() + 1u;
        if (used_chars + cost > cap) return false;
        keep[i] = true;
        used_chars += cost;
        return true;
    };

    const size_t crit_cap = std::max<size_t>(content_budget * 70 / 100, std::min<size_t>(content_budget, 256u));
    for (size_t i = 0; i < n_entries; ++i) {
        if (deduped[i].signal >= 3) {
            try_keep(i, crit_cap);
        }
    }

    const size_t warn_cap = content_budget * 75 / 100;
    for (size_t i = 0; i < n_entries; ++i) {
        if (deduped[i].signal == 2) {
            try_keep(i, warn_cap);
        }
    }

    const size_t tail_start = (n_entries > tail_lines) ? (n_entries - tail_lines) : 0;
    const size_t head_reserve = (head_lines > 0 && content_budget > used_chars)
        ? ((content_budget - used_chars) * 40 / 100)
        : 0;
    const size_t tail_cap_first = (content_budget > head_reserve) ? (content_budget - head_reserve) : content_budget;
    for (size_t i = n_entries; i > tail_start; --i) {
        try_keep(i - 1, tail_cap_first);
    }

    const size_t head_end = std::min<size_t>(n_entries, head_lines);
    for (size_t i = 0; i < head_end; ++i) {
        try_keep(i, content_budget);
    }

    for (size_t i = n_entries; i > tail_start; --i) {
        try_keep(i - 1, content_budget);
    }

    for (size_t i = 0; i < n_entries; ++i) {
        if (deduped[i].signal >= 1) {
            try_keep(i, content_budget);
        }
    }

    size_t num_gaps = 0;
    size_t kept_chars_exact = 0;
    {
        bool in_gap = false;
        for (size_t i = 0; i < n_entries; ++i) {
            if (keep[i]) {
                kept_chars_exact += clipped[i].size() + 1u;
                in_gap = false;
            } else {
                if (!in_gap) {
                    ++num_gaps;
                    in_gap = true;
                }
            }
        }
    }

    const size_t est_out_bytes = std::min(max_chars, kept_chars_exact + num_gaps * 48u);
    int est_saved_pct = 0;
    if (out.raw_bytes > est_out_bytes && out.raw_bytes > 0) {
        est_saved_pct = static_cast<int>(std::lround(
            100.0 * static_cast<double>(out.raw_bytes - est_out_bytes) / static_cast<double>(out.raw_bytes)));
        if (est_saved_pct < 0) est_saved_pct = 0;
        if (est_saved_pct > 99) est_saved_pct = 99;
    }

    std::string assembled;
    assembled.reserve(std::min(max_chars, kept_chars_exact + num_gaps * 56u));

    uint32_t kept_count = 0;
    size_t pos = 0;
    while (pos < n_entries) {
        if (keep[pos]) {
            const std::string& s = clipped[pos];
            size_t add_len = (assembled.empty() ? 0u : 1u) + s.size();
            if (assembled.size() + add_len <= max_chars) {
                if (!assembled.empty()) assembled.push_back('\n');
                assembled += s;
                if (!deduped[pos].is_repeat_marker) ++kept_count;
            }
            ++pos;
        } else {
            uint32_t omitted_in_gap = 0;
            while (pos < n_entries && !keep[pos]) {
                omitted_in_gap += deduped[pos].orig_lines;
                ++pos;
            }
            if (omitted_in_gap > 0) {
                std::string marker = format_omission_marker(omitted_in_gap, est_saved_pct);
                size_t add_len = (assembled.empty() ? 0u : 1u) + marker.size();
                if (assembled.size() + add_len <= max_chars) {
                    if (!assembled.empty()) assembled.push_back('\n');
                    assembled += marker;
                }
            }
        }
    }

    if (assembled.size() > max_chars) {
        assembled.resize(max_chars);
    }

    out.text          = std::move(assembled);
    out.out_bytes     = out.text.size();
    out.kept_lines    = std::min(kept_count, out.raw_lines);
    out.omitted_lines = (out.raw_lines > out.kept_lines) ? (out.raw_lines - out.kept_lines) : 0u;
    out.savings_pct   = (out.out_bytes < out.raw_bytes && out.raw_bytes > 0)
        ? (100.0f * static_cast<float>(out.raw_bytes - out.out_bytes) / static_cast<float>(out.raw_bytes))
        : 0.0f;

    return out;
}

std::vector<RepoMapSymbol> extract_file_symbols(const std::string& rel_path,
                                                const std::string& content) {
    std::vector<RepoMapSymbol> syms;
    const auto lang = detect_language(std::filesystem::path(rel_path));
    switch (lang) {
        case LangKind::Cpp:
            extract_cpp_symbols(rel_path, content, syms);
            break;
        case LangKind::TsJs:
            extract_ts_js_symbols(rel_path, content, syms);
            break;
        case LangKind::Python:
            extract_python_symbols(rel_path, content, syms);
            break;
        case LangKind::Rust:
            extract_rust_symbols(rel_path, content, syms);
            break;
        case LangKind::Go:
            extract_go_symbols(rel_path, content, syms);
            break;
        case LangKind::Unknown:
            break;
    }
    return syms;
}

RepoMapResult build_compact_repo_map(
    const std::string& workspace_dir,
    size_t max_files,
    size_t max_chars) {

    RepoMapResult result;
    if (workspace_dir.empty() || max_files == 0 || max_chars == 0) {
        return result;
    }

    std::error_code ec;
    const std::filesystem::path root(workspace_dir);
    if (!std::filesystem::is_directory(root, ec) || ec) {
        return result;
    }

    struct SourceFile {
        std::filesystem::path full_path;
        std::string           rel_path;
    };
    std::vector<SourceFile> files;

    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    std::filesystem::recursive_directory_iterator end;

    while (!ec && it != end) {
        const auto& entry = *it;
        std::error_code entry_ec;
        if (entry.is_directory(entry_ec) && !entry_ec) {
            const std::string dir_name = entry.path().filename().generic_string();
            if (should_skip_dir(dir_name)) {
                it.disable_recursion_pending();
            }
        } else if (entry.is_regular_file(entry_ec) && !entry_ec) {
            if (detect_language(entry.path()) != LangKind::Unknown) {
                std::error_code rel_ec;
                std::filesystem::path rel = std::filesystem::relative(entry.path(), root, rel_ec);
                if (!rel_ec && !rel.empty()) {
                    files.push_back({entry.path(), rel.generic_string()});
                }
            }
        }
        it.increment(ec);
    }

    std::sort(files.begin(), files.end(), [](const SourceFile& a, const SourceFile& b) {
        return a.rel_path < b.rel_path;
    });

    if (files.size() > max_files) {
        files.resize(max_files);
    }

    constexpr size_t kMaxFileReadBytes = 512u * 1024u;
    struct FileEntry {
        std::string                rel_path;
        std::vector<RepoMapSymbol> symbols;
    };
    std::vector<FileEntry> scanned;
    scanned.reserve(files.size());

    uint32_t total_symbols = 0;
    for (const auto& f : files) {
        if (is_binary_file(f.full_path)) {
            continue;
        }
        std::ifstream in(f.full_path, std::ios::in | std::ios::binary);
        if (!in.is_open()) continue;

        std::string content;
        content.resize(kMaxFileReadBytes);
        in.read(content.data(), static_cast<std::streamsize>(content.size()));
        std::streamsize got = in.gcount();
        if (got < 0) got = 0;
        content.resize(static_cast<size_t>(got));

        auto syms = extract_file_symbols(f.rel_path, content);
        total_symbols += static_cast<uint32_t>(syms.size());
        scanned.push_back({f.rel_path, std::move(syms)});
    }

    result.files_scanned     = static_cast<uint32_t>(scanned.size());
    result.symbols_extracted = total_symbols;

    if (scanned.empty()) {
        return result;
    }

    const size_t per_file_sym_cap = std::max<size_t>(
        4u, std::min<size_t>(24u, (max_chars / 55u) / std::max<size_t>(1u, scanned.size())));

    std::string out;
    out.reserve(max_chars);

    std::string header = "# Repo Map (" + std::to_string(result.files_scanned) +
                         " files, " + std::to_string(result.symbols_extracted) + " symbols)\n";
    if (header.size() > max_chars) {
        out = header.substr(0, max_chars);
        result.text = std::move(out);
        result.est_tokens = estimate_tokens_fast(result.text);
        return result;
    }
    out += header;

    const size_t footer_reserve = 48u;
    size_t files_rendered = 0;

    for (size_t fi = 0; fi < scanned.size(); ++fi) {
        const auto& fe = scanned[fi];
        std::string file_hdr = fe.rel_path + "\n";

        const size_t remaining_files = scanned.size() - fi;
        const size_t reserve_now = (remaining_files > 1) ? footer_reserve : 0u;
        if (out.size() + file_hdr.size() + reserve_now > max_chars) {
            std::string footer = "... (+" + std::to_string(remaining_files) + " more files)\n";
            if (out.size() + footer.size() <= max_chars) {
                out += footer;
            }
            break;
        }

        out += file_hdr;
        ++files_rendered;

        const size_t sym_limit = std::min(fe.symbols.size(), per_file_sym_cap);
        size_t syms_shown = 0;
        for (size_t si = 0; si < sym_limit; ++si) {
            const auto& sym = fe.symbols[si];
            std::string line = "  L" + std::to_string(sym.line) + " " + sym.signature + "\n";
            const size_t sym_reserve = (fi + 1 < scanned.size()) ? footer_reserve : 0u;
            if (out.size() + line.size() + sym_reserve > max_chars) {
                break;
            }
            out += line;
            ++syms_shown;
        }

        if (fe.symbols.size() > syms_shown) {
            std::string more = "  ... (+" + std::to_string(fe.symbols.size() - syms_shown) + " symbols)\n";
            const size_t sym_reserve = (fi + 1 < scanned.size()) ? footer_reserve : 0u;
            if (out.size() + more.size() + sym_reserve <= max_chars) {
                out += more;
            }
        }
    }

    (void)files_rendered;
    if (out.size() > max_chars) {
        out.resize(max_chars);
    }

    result.text       = std::move(out);
    result.est_tokens = estimate_tokens_fast(result.text);
    return result;
}

} // namespace wh
