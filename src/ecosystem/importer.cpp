#include "ecosystem/importer.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace wh::ecosystem {

namespace {

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

std::string trim_ascii(std::string_view sv) {
    size_t a = 0;
    while (a < sv.size() && std::isspace(static_cast<unsigned char>(sv[a]))) ++a;
    size_t b = sv.size();
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1]))) --b;
    return std::string(sv.substr(a, b - a));
}

std::string sanitize_one_line(std::string_view sv, size_t max_chars = 160) {
    std::string out;
    out.reserve(std::min(sv.size(), max_chars));
    bool prev_ws = true;
    for (char c : sv) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prev_ws) {
                out.push_back(' ');
                prev_ws = true;
            }
        } else {
            out.push_back(c);
            prev_ws = false;
        }
        if (out.size() >= max_chars) break;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string unquote_yaml_or_toml(std::string s) {
    s = trim_ascii(s);
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                          (s.front() == '\'' && s.back() == '\''))) {
        char q = s.front();
        std::string inner = s.substr(1, s.size() - 2);
        if (q == '"') {
            std::string out;
            out.reserve(inner.size());
            for (size_t i = 0; i < inner.size(); ++i) {
                if (inner[i] == '\\' && i + 1 < inner.size()) {
                    char n = inner[++i];
                    if (n == 'n') out.push_back('\n');
                    else if (n == 't') out.push_back('\t');
                    else if (n == 'r') out.push_back('\r');
                    else out.push_back(n);
                } else {
                    out.push_back(inner[i]);
                }
            }
            return out;
        }
        return inner;
    }
    return s;
}

bool read_file_nofollow_bounded(const std::string& path,
                                size_t max_bytes,
                                std::string& out,
                                size_t* bytes_read_out = nullptr,
                                bool stop_after_frontmatter = false,
                                std::string* err = nullptr) {
    out.clear();
    if (bytes_read_out) *bytes_read_out = 0;

    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_BINARY
    flags |= O_BINARY;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
#ifdef _WIN32
    {
        std::error_code ec;
        auto sst = std::filesystem::symlink_status(path, ec);
        if (!ec && std::filesystem::is_symlink(sst)) {
            if (err) *err = "symlink rejected";
            return false;
        }
    }
#endif
    int fd = ::open(path.c_str(), flags);
    if (fd < 0) {
        if (err) {
#ifdef ELOOP
            *err = (errno == ELOOP) ? "symlink rejected (ELOOP)" : std::strerror(errno);
#else
            *err = std::strerror(errno);
#endif
        }
        return false;
    }

    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        int e = errno;
        ::close(fd);
        if (err) *err = std::strerror(e);
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        ::close(fd);
        if (err) *err = "not a regular file";
        return false;
    }

    char buf[512];
    size_t total = 0;
    while (total < max_bytes) {
        size_t to_read = std::min(sizeof(buf), max_bytes - total);
        ssize_t n = ::read(fd, buf, to_read);
        if (n < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            ::close(fd);
            if (err) *err = std::strerror(e);
            return false;
        }
        if (n == 0) break;
        out.append(buf, static_cast<size_t>(n));
        total += static_cast<size_t>(n);

        if (stop_after_frontmatter) {
            // Stop reading as soon as YAML frontmatter closing delimiter is present,
            // or if the file clearly does not start with '---'.
            if (total >= 4) {
                size_t pos = 0;
                if (out.size() >= 3 &&
                    static_cast<unsigned char>(out[0]) == 0xEF &&
                    static_cast<unsigned char>(out[1]) == 0xBB &&
                    static_cast<unsigned char>(out[2]) == 0xBF) {
                    pos = 3;
                }
                if (out.compare(pos, 3, "---") != 0) {
                    // No frontmatter: keep only a small header prefix and stop.
                    break;
                }
                size_t first_nl = out.find('\n', pos);
                if (first_nl != std::string::npos) {
                    size_t scan = first_nl + 1;
                    bool closed = false;
                    while (scan < out.size()) {
                        size_t next_nl = out.find('\n', scan);
                        size_t line_end = (next_nl == std::string::npos) ? out.size() : next_nl;
                        std::string_view line(out.data() + scan, line_end - scan);
                        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                        if (line == "---" || line == "...") {
                            closed = true;
                            break;
                        }
                        if (next_nl == std::string::npos) break;
                        scan = next_nl + 1;
                    }
                    if (closed) break;
                }
            }
        }
    }

    ::close(fd);
    if (bytes_read_out) *bytes_read_out = total;
    return true;
}

std::string strip_yaml_frontmatter(const std::string& content) {
    size_t pos = 0;
    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB &&
        static_cast<unsigned char>(content[2]) == 0xBF) {
        pos = 3;
    }
    if (content.compare(pos, 3, "---") != 0) {
        return content;
    }
    size_t first_nl = content.find('\n', pos);
    if (first_nl == std::string::npos) {
        return "";
    }
    std::string_view first_line(content.data() + pos, first_nl - pos);
    if (!first_line.empty() && first_line.back() == '\r') first_line.remove_suffix(1);
    if (trim_ascii(first_line) != "---") {
        return content;
    }

    size_t scan = first_nl + 1;
    while (scan < content.size()) {
        size_t next_nl = content.find('\n', scan);
        size_t line_end = (next_nl == std::string::npos) ? content.size() : next_nl;
        std::string_view line(content.data() + scan, line_end - scan);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line == "---" || line == "...") {
            size_t body_start = (next_nl == std::string::npos) ? content.size() : (next_nl + 1);
            while (body_start < content.size() &&
                   (content[body_start] == '\n' || content[body_start] == '\r')) {
                ++body_start;
            }
            return content.substr(body_start);
        }
        if (next_nl == std::string::npos) break;
        scan = next_nl + 1;
    }
    return content;
}

bool split_relative_under_root(const std::filesystem::path& root,
                               const std::filesystem::path& target,
                               std::vector<std::string>& rel_components) {
    rel_components.clear();
    std::vector<std::string> root_parts;
    std::vector<std::string> target_parts;
    for (const auto& p : root) {
        std::string s = p.string();
        if (s.empty() || s == ".") continue;
        root_parts.push_back(std::move(s));
    }
    for (const auto& p : target) {
        std::string s = p.string();
        if (s.empty() || s == ".") continue;
        if (s == "..") return false; // explicit traversal component rejected
        target_parts.push_back(std::move(s));
    }
    if (target_parts.size() < root_parts.size()) return false;
    for (size_t i = 0; i < root_parts.size(); ++i) {
        if (target_parts[i] != root_parts[i]) return false;
    }
    for (size_t i = root_parts.size(); i < target_parts.size(); ++i) {
        rel_components.push_back(target_parts[i]);
    }
    return true;
}

bool contains_dotdot_component(const std::filesystem::path& p) {
    for (const auto& part : p) {
        if (part == "..") return true;
    }
    return false;
}

std::string strip_toml_inline_comment(std::string_view line) {
    bool in_double = false;
    bool in_single = false;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (in_double) {
            if (c == '\\' && i + 1 < line.size()) {
                ++i;
            } else if (c == '"') {
                in_double = false;
            }
        } else if (in_single) {
            if (c == '\'') in_single = false;
        } else {
            if (c == '"') in_double = true;
            else if (c == '\'') in_single = true;
            else if (c == '#') return std::string(line.substr(0, i));
        }
    }
    return std::string(line);
}

std::vector<std::string> split_toml_list_items(std::string_view inner) {
    std::vector<std::string> items;
    std::string cur;
    bool in_double = false;
    bool in_single = false;
    int brace_depth = 0;
    int bracket_depth = 0;
    for (size_t i = 0; i < inner.size(); ++i) {
        char c = inner[i];
        if (in_double) {
            cur.push_back(c);
            if (c == '\\' && i + 1 < inner.size()) {
                cur.push_back(inner[++i]);
            } else if (c == '"') {
                in_double = false;
            }
            continue;
        }
        if (in_single) {
            cur.push_back(c);
            if (c == '\'') in_single = false;
            continue;
        }
        if (c == '"') {
            in_double = true;
            cur.push_back(c);
        } else if (c == '\'') {
            in_single = true;
            cur.push_back(c);
        } else if (c == '{') {
            ++brace_depth;
            cur.push_back(c);
        } else if (c == '}') {
            if (brace_depth > 0) --brace_depth;
            cur.push_back(c);
        } else if (c == '[') {
            ++bracket_depth;
            cur.push_back(c);
        } else if (c == ']') {
            if (bracket_depth > 0) --bracket_depth;
            cur.push_back(c);
        } else if (c == ',' && brace_depth == 0 && bracket_depth == 0) {
            std::string trimmed = trim_ascii(cur);
            if (!trimmed.empty()) items.push_back(std::move(trimmed));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    std::string trimmed = trim_ascii(cur);
    if (!trimmed.empty()) items.push_back(std::move(trimmed));
    return items;
}

std::vector<std::string> parse_toml_string_array(std::string_view val) {
    std::string s = trim_ascii(val);
    if (s.size() >= 2 && s.front() == '[' && s.back() == ']') {
        s = s.substr(1, s.size() - 2);
    }
    std::vector<std::string> out;
    for (const auto& item : split_toml_list_items(s)) {
        out.push_back(unquote_yaml_or_toml(item));
    }
    return out;
}

std::map<std::string, std::string> parse_toml_inline_table(std::string_view val) {
    std::map<std::string, std::string> out;
    std::string s = trim_ascii(val);
    if (s.size() >= 2 && s.front() == '{' && s.back() == '}') {
        s = s.substr(1, s.size() - 2);
    }
    for (const auto& entry : split_toml_list_items(s)) {
        size_t eq = entry.find('=');
        if (eq == std::string::npos) continue;
        std::string k = unquote_yaml_or_toml(entry.substr(0, eq));
        std::string v = unquote_yaml_or_toml(entry.substr(eq + 1));
        if (!k.empty()) out[k] = v;
    }
    return out;
}

std::vector<std::string> parse_toml_section_path(std::string_view header) {
    std::vector<std::string> parts;
    std::string cur;
    bool in_double = false;
    bool in_single = false;
    for (size_t i = 0; i < header.size(); ++i) {
        char c = header[i];
        if (in_double) {
            if (c == '\\' && i + 1 < header.size()) {
                cur.push_back(header[++i]);
            } else if (c == '"') {
                in_double = false;
            } else {
                cur.push_back(c);
            }
        } else if (in_single) {
            if (c == '\'') in_single = false;
            else cur.push_back(c);
        } else {
            if (c == '"') in_double = true;
            else if (c == '\'') in_single = true;
            else if (c == '.') {
                std::string t = trim_ascii(cur);
                if (!t.empty()) parts.push_back(std::move(t));
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
    }
    std::string t = trim_ascii(cur);
    if (!t.empty()) parts.push_back(std::move(t));
    return parts;
}

std::vector<std::string> tokenize_search_terms(std::string_view text) {
    std::vector<std::string> terms;
    std::string cur;
    for (char c : text) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc)) {
            cur.push_back(static_cast<char>(std::tolower(uc)));
        } else if (!cur.empty()) {
            terms.push_back(std::move(cur));
            cur.clear();
        }
    }
    if (!cur.empty()) terms.push_back(std::move(cur));
    return terms;
}

std::string redact_header_kv_pair(const std::string& header_spec, size_t* redacted_count) {
    size_t colon = header_spec.find(':');
    if (colon == std::string::npos) return header_spec;
    std::string hname = trim_ascii(header_spec.substr(0, colon));
    std::string hval = header_spec.substr(colon + 1);
    std::string hval_trimmed = trim_ascii(hval);

    bool secret_hdr = is_secret_header_name(hname);
    std::string hval_low = to_lower_ascii(hval_trimmed);
    if (!secret_hdr && (hval_low.rfind("bearer ", 0) == 0 || hval_low.rfind("basic ", 0) == 0)) {
        secret_hdr = true;
    }
    if (!secret_hdr) return header_spec;

    if (hval_trimmed == kRedactedPlaceholder) return header_spec;

    // Preserve spacing right after ':' if present (e.g. "Authorization: <REDACTED>" or "x-api-key:<REDACTED>").
    std::string sep = (!hval.empty() && hval[0] == ' ') ? ": " : ":";
    if (redacted_count) ++(*redacted_count);
    return header_spec.substr(0, colon) + sep + kRedactedPlaceholder;
}

std::string redact_bearer_or_basic_inline(const std::string& input, size_t* redacted_count) {
    std::string out;
    out.reserve(input.size());
    size_t i = 0;
    while (i < input.size()) {
        auto match_scheme = [&](const char* scheme, size_t slen) -> bool {
            if (i + slen + 1 >= input.size()) return false;
            if (i > 0 && std::isalnum(static_cast<unsigned char>(input[i - 1]))) return false;
            for (size_t k = 0; k < slen; ++k) {
                if (std::tolower(static_cast<unsigned char>(input[i + k])) != scheme[k]) {
                    return false;
                }
            }
            return input[i + slen] == ' ';
        };

        size_t slen = 0;
        if (match_scheme("bearer", 6)) slen = 6;
        else if (match_scheme("basic", 5)) slen = 5;

        if (slen > 0) {
            out.append(input, i, slen + 1);
            size_t tok_start = i + slen + 1;
            while (tok_start < input.size() && input[tok_start] == ' ') {
                out.push_back(' ');
                ++tok_start;
            }
            size_t tok_end = tok_start;
            while (tok_end < input.size() &&
                   !std::isspace(static_cast<unsigned char>(input[tok_end])) &&
                   input[tok_end] != '"' && input[tok_end] != '\'' &&
                   input[tok_end] != ',' && input[tok_end] != ';') {
                ++tok_end;
            }
            std::string tok = input.substr(tok_start, tok_end - tok_start);
            if (!tok.empty() && tok != kRedactedPlaceholder) {
                out.append(kRedactedPlaceholder);
                if (redacted_count) ++(*redacted_count);
            } else {
                out.append(tok);
            }
            i = tok_end;
            continue;
        }
        out.push_back(input[i++]);
    }
    return out;
}

bool is_secret_cli_flag_name(std::string_view flag_low) {
    return flag_low == "--api-key" || flag_low == "--apikey" ||
           flag_low == "--token" || flag_low == "--auth-token" ||
           flag_low == "--access-token" || flag_low == "--bearer" ||
           flag_low == "--secret" || flag_low == "--client-secret" ||
           flag_low == "--password" || flag_low == "--passwd" ||
           flag_low == "--auth" || flag_low == "--cookie" ||
           flag_low == "-u" || flag_low == "--user";
}

} // namespace

// ============================================================================
// Workspace Containment & Symlink Rejection Helpers (POSIX lstat)
// ============================================================================

bool is_safe_workspace_path(const std::string& workspace_root,
                            const std::string& target_path,
                            bool expect_directory,
                            std::string* reject_reason) {
    namespace fs = std::filesystem;
    auto fail = [&](const char* reason) {
        if (reject_reason) *reject_reason = reason;
        return false;
    };

    if (workspace_root.empty() || target_path.empty()) {
        return fail("empty_path");
    }

    std::error_code ec;
    fs::path raw_root(workspace_root);
    fs::path canon_root = fs::canonical(raw_root, ec);
    if (ec || !fs::is_directory(canon_root, ec)) {
        return fail("invalid_workspace_root");
    }

    fs::path target(target_path);
    if (contains_dotdot_component(target)) {
        return fail("outside_workspace");
    }

    std::vector<std::string> rel_parts;
    if (target.is_relative()) {
        for (const auto& p : target) {
            std::string s = p.string();
            if (s.empty() || s == ".") continue;
            if (s == "..") return fail("outside_workspace");
            rel_parts.push_back(std::move(s));
        }
    } else {
        fs::path norm_raw_root = raw_root.lexically_normal();
        fs::path norm_target   = target.lexically_normal();
        if (!split_relative_under_root(canon_root, norm_target, rel_parts) &&
            !split_relative_under_root(norm_raw_root, norm_target, rel_parts)) {
            return fail("outside_workspace");
        }
    }

    // Walk every single component inside canon_root and verify with lstat().
    fs::path cur = canon_root;
    for (size_t i = 0; i < rel_parts.size(); ++i) {
        cur /= rel_parts[i];
#ifdef _WIN32
        std::error_code sec;
        auto st = fs::symlink_status(cur, sec);
        if (sec || !fs::exists(st)) {
            return fail("not_found");
        }
        if (fs::is_symlink(st)) {
            return fail("symlink");
        }
        const bool is_last = (i + 1 == rel_parts.size());
        if (!is_last) {
            if (!fs::is_directory(st)) return fail("not_directory");
        } else {
            if (expect_directory && !fs::is_directory(st)) return fail("not_directory");
            if (!expect_directory && !fs::is_regular_file(st)) return fail("not_regular_file");
        }
#else
        struct stat st {};
        if (::lstat(cur.c_str(), &st) != 0) {
            return fail("not_found");
        }
        if (S_ISLNK(st.st_mode)) {
            return fail("symlink");
        }
        const bool is_last = (i + 1 == rel_parts.size());
        if (!is_last) {
            if (!S_ISDIR(st.st_mode)) {
                return fail("not_directory");
            }
        } else {
            if (expect_directory && !S_ISDIR(st.st_mode)) {
                return fail("not_directory");
            }
            if (!expect_directory && !S_ISREG(st.st_mode)) {
                return fail("not_regular_file");
            }
        }
#endif
    }

    // Final canonical check: verify resolved path stays strictly inside canon_root.
    fs::path canon_target = fs::canonical(cur, ec);
    if (ec) return fail("canonical_failed");
    std::vector<std::string> verified_rel;
    if (!split_relative_under_root(canon_root, canon_target, verified_rel)) {
        return fail("outside_workspace");
    }

    return true;
}

bool is_safe_workspace_regular_file(const std::string& workspace_root,
                                    const std::string& file_path,
                                    std::string* reject_reason) {
    return is_safe_workspace_path(workspace_root, file_path, false, reject_reason);
}

bool is_safe_workspace_dir(const std::string& workspace_root,
                           const std::string& dir_path,
                           std::string* reject_reason) {
    return is_safe_workspace_path(workspace_root, dir_path, true, reject_reason);
}

// ============================================================================
// 1. Progressive SKILL.md Indexer (AGY / Codex Pattern)
// ============================================================================

ProgressiveSkillIndexer::ProgressiveSkillIndexer(std::string workspace_root,
                                                 uint32_t ctx_effective_limit)
    : workspace_root_(std::move(workspace_root)),
      ctx_effective_limit_(ctx_effective_limit),
      max_index_tokens_(compute_max_index_tokens(ctx_effective_limit)) {}

uint32_t ProgressiveSkillIndexer::compute_max_index_tokens(uint32_t ctx_effective_limit) noexcept {
    return static_cast<uint32_t>(
        (static_cast<uint64_t>(ctx_effective_limit) * kSkillBootIndexMaxPercent) / 100ULL);
}

SkillFrontmatter ProgressiveSkillIndexer::parse_frontmatter_only(const std::string& raw_prefix,
                                                                 const std::string& fallback_name) {
    SkillFrontmatter fm;
    fm.name = fallback_name;

    size_t pos = 0;
    if (raw_prefix.size() >= 3 &&
        static_cast<unsigned char>(raw_prefix[0]) == 0xEF &&
        static_cast<unsigned char>(raw_prefix[1]) == 0xBB &&
        static_cast<unsigned char>(raw_prefix[2]) == 0xBF) {
        pos = 3;
    }

    if (raw_prefix.compare(pos, 3, "---") != 0) {
        return fm;
    }
    size_t first_nl = raw_prefix.find('\n', pos);
    if (first_nl == std::string::npos) {
        return fm;
    }
    std::string_view opener(raw_prefix.data() + pos, first_nl - pos);
    if (!opener.empty() && opener.back() == '\r') opener.remove_suffix(1);
    if (trim_ascii(opener) != "---") {
        return fm;
    }

    fm.has_yaml_frontmatter = true;

    std::string current_multiline_key;
    size_t scan = first_nl + 1;
    while (scan < raw_prefix.size()) {
        size_t next_nl = raw_prefix.find('\n', scan);
        size_t line_end = (next_nl == std::string::npos) ? raw_prefix.size() : next_nl;
        std::string_view raw_line(raw_prefix.data() + scan, line_end - scan);
        if (!raw_line.empty() && raw_line.back() == '\r') raw_line.remove_suffix(1);

        if (raw_line == "---" || raw_line == "...") {
            break;
        }

        if (!current_multiline_key.empty() && !raw_line.empty() &&
            (raw_line[0] == ' ' || raw_line[0] == '\t')) {
            std::string piece = trim_ascii(raw_line);
            if (!piece.empty() && current_multiline_key == "description") {
                if (!fm.description.empty()) fm.description.push_back(' ');
                fm.description += piece;
            }
            if (next_nl == std::string::npos) break;
            scan = next_nl + 1;
            continue;
        }
        current_multiline_key.clear();

        std::string trimmed = trim_ascii(raw_line);
        if (trimmed.empty() || trimmed[0] == '#') {
            if (next_nl == std::string::npos) break;
            scan = next_nl + 1;
            continue;
        }

        size_t colon = trimmed.find(':');
        if (colon != std::string::npos) {
            std::string key = to_lower_ascii(trim_ascii(trimmed.substr(0, colon)));
            std::string val = trim_ascii(trimmed.substr(colon + 1));
            if (key == "name") {
                std::string unq = unquote_yaml_or_toml(val);
                if (!unq.empty()) fm.name = unq;
            } else if (key == "description") {
                if (val == ">" || val == "|" || val == ">-" || val == "|-") {
                    current_multiline_key = "description";
                    fm.description.clear();
                } else {
                    fm.description = unquote_yaml_or_toml(val);
                }
            }
        }

        if (next_nl == std::string::npos) break;
        scan = next_nl + 1;
    }

    fm.name        = sanitize_one_line(fm.name, 80);
    fm.description = sanitize_one_line(fm.description, 200);
    return fm;
}

SkillBootIndexReport ProgressiveSkillIndexer::build_boot_index() {
    namespace fs = std::filesystem;

    entries_.clear();
    rendered_index_.clear();
    last_report_ = SkillBootIndexReport{};
    last_report_.ctx_effective_limit = ctx_effective_limit_;
    last_report_.max_index_tokens    = max_index_tokens_;

    struct ScanRoot {
        const char* rel_dir;
        const char* harness;
    };
    static constexpr ScanRoot kRoots[] = {
        {".mako/skills",   "mako"},
        {".agents/skills", "agents"},
        {".claude/skills", "claude"},
        {".codex/skills",  "codex"},
    };

    struct DiscoveredSkillFile {
        std::string path;
        std::string harness;
        std::string fallback_name;
    };
    std::vector<DiscoveredSkillFile> discovered;

    // Deterministic bounded directory scan using POSIX opendir + lstat (or std::filesystem on Windows).
    std::function<void(const fs::path&, const char*, int)> scan_dir =
        [&](const fs::path& dir, const char* harness, int depth) {
            if (depth > 3) return;
            std::vector<std::string> child_names;
#ifdef _WIN32
            std::error_code dec;
            for (const auto& entry : fs::directory_iterator(dir, dec)) {
                if (dec) break;
                std::string n = entry.path().filename().string();
                if (n == "." || n == "..") continue;
                child_names.push_back(std::move(n));
            }
#else
            DIR* dp = ::opendir(dir.c_str());
            if (!dp) return;

            while (struct dirent* de = ::readdir(dp)) {
                std::string n(de->d_name);
                if (n == "." || n == "..") continue;
                child_names.push_back(std::move(n));
            }
            ::closedir(dp);
#endif
            std::sort(child_names.begin(), child_names.end());

            for (const auto& name : child_names) {
                fs::path child = dir / name;
#ifdef _WIN32
                std::error_code sec;
                auto st = fs::symlink_status(child, sec);
                if (sec || !fs::exists(st)) continue;
                if (fs::is_symlink(st)) {
                    ++last_report_.rejected_symlinks;
                    last_report_.warnings.push_back("Rejected symlink in skills scan: " + child.string());
                    continue;
                }
                const bool is_d = fs::is_directory(st);
                const bool is_r = fs::is_regular_file(st);
#else
                struct stat st {};
                if (::lstat(child.c_str(), &st) != 0) continue;
                if (S_ISLNK(st.st_mode)) {
                    ++last_report_.rejected_symlinks;
                    last_report_.warnings.push_back("Rejected symlink in skills scan: " + child.string());
                    continue;
                }
                const bool is_d = S_ISDIR(st.st_mode);
                const bool is_r = S_ISREG(st.st_mode);
#endif
                if (is_d) {
                    std::string reason;
                    if (!is_safe_workspace_dir(workspace_root_, child.string(), &reason)) {
                        if (reason == "symlink") ++last_report_.rejected_symlinks;
                        else if (reason == "outside_workspace") ++last_report_.rejected_outside_workspace;
                        continue;
                    }
                    scan_dir(child, harness, depth + 1);
                } else if (is_r && name == "SKILL.md") {
                    std::string reason;
                    if (!is_safe_workspace_regular_file(workspace_root_, child.string(), &reason)) {
                        if (reason == "symlink") ++last_report_.rejected_symlinks;
                        else if (reason == "outside_workspace") ++last_report_.rejected_outside_workspace;
                        continue;
                    }
                    std::string fallback = dir.filename().string();
                    discovered.push_back({child.string(), harness, fallback});
                }
            }
        };

    for (const auto& root : kRoots) {
        fs::path root_path = fs::path(workspace_root_) / root.rel_dir;
#ifdef _WIN32
        std::error_code rec;
        auto rst = fs::symlink_status(root_path, rec);
        if (rec || !fs::exists(rst)) continue;
        if (fs::is_symlink(rst)) {
            ++last_report_.rejected_symlinks;
            last_report_.warnings.push_back("Rejected symlink skill root: " + root_path.string());
            continue;
        }
#else
        struct stat st {};
        if (::lstat(root_path.c_str(), &st) != 0) {
            continue;
        }
        if (S_ISLNK(st.st_mode)) {
            ++last_report_.rejected_symlinks;
            last_report_.warnings.push_back("Rejected symlink skill root: " + root_path.string());
            continue;
        }
#endif
        std::string reason;
        if (!is_safe_workspace_dir(workspace_root_, root_path.string(), &reason)) {
            if (reason == "symlink") ++last_report_.rejected_symlinks;
            else if (reason == "outside_workspace") ++last_report_.rejected_outside_workspace;
            continue;
        }
        scan_dir(root_path, root.harness, 0);
    }

    last_report_.discovered_files = discovered.size();

    std::set<std::string> seen_names;
    const std::string header = "[SKILLS_INDEX]\n";
    std::string acc;

    const uint32_t header_tokens = tokenizer_.count_tokens(header);
    const bool use_header = (max_index_tokens_ > header_tokens);
    if (use_header && !discovered.empty()) {
        acc = header;
    }

    auto format_line = [](const std::string& name,
                          const std::string& harness,
                          const std::string& desc) -> std::string {
        std::string line = "- " + name + " [" + harness + "]";
        if (!desc.empty()) {
            line += ": " + desc;
        }
        line.push_back('\n');
        return line;
    };

    for (const auto& item : discovered) {
        std::string raw_prefix;
        size_t nread = 0;
        std::string read_err;
        if (!read_file_nofollow_bounded(item.path,
                                        kSkillFrontmatterReadCapBytes,
                                        raw_prefix,
                                        &nread,
                                        /*stop_after_frontmatter=*/true,
                                        &read_err)) {
            if (read_err.find("symlink") != std::string::npos) {
                ++last_report_.rejected_symlinks;
            }
            last_report_.warnings.push_back("Failed to read skill frontmatter: " + item.path +
                                            " (" + read_err + ")");
            continue;
        }
        last_report_.boot_bytes_read += nread;

        SkillFrontmatter fm = parse_frontmatter_only(raw_prefix, item.fallback_name);
        if (fm.name.empty()) fm.name = item.fallback_name;
        std::string norm_key = to_lower_ascii(fm.name);
        if (seen_names.count(norm_key)) {
            continue; // higher-priority harness root already indexed this skill
        }

        std::string line = format_line(fm.name, item.harness, fm.description);
        std::string candidate = acc + line;
        uint32_t cand_tokens = tokenizer_.count_tokens(candidate);

        if (cand_tokens > max_index_tokens_) {
            // Try fitting with a shorter description before dropping the entry.
            std::string short_desc = fm.description;
            bool fitted = false;
            while (short_desc.size() > 16) {
                short_desc.resize(short_desc.size() / 2);
                while (!short_desc.empty() && short_desc.back() == ' ') short_desc.pop_back();
                std::string try_desc = short_desc + "...";
                std::string try_line = format_line(fm.name, item.harness, try_desc);
                std::string try_cand = acc + try_line;
                if (tokenizer_.count_tokens(try_cand) <= max_index_tokens_) {
                    fm.description = try_desc;
                    line           = std::move(try_line);
                    candidate      = std::move(try_cand);
                    cand_tokens    = tokenizer_.count_tokens(candidate);
                    fitted         = true;
                    break;
                }
            }
            if (!fitted) {
                // Try name-only line.
                std::string min_line = format_line(fm.name, item.harness, "");
                std::string min_cand = acc + min_line;
                if (tokenizer_.count_tokens(min_cand) <= max_index_tokens_) {
                    fm.description.clear();
                    line        = std::move(min_line);
                    candidate   = std::move(min_cand);
                    cand_tokens = tokenizer_.count_tokens(candidate);
                    fitted      = true;
                }
            }
            if (!fitted) {
                ++last_report_.truncated_by_budget;
                continue;
            }
        }

        seen_names.insert(norm_key);
        SkillIndexEntry entry;
        entry.name           = fm.name;
        entry.description    = fm.description;
        entry.file_path      = item.path;
        entry.source_harness = item.harness;
        entry.index_tokens   = tokenizer_.count_tokens(line);
        entry.body_loaded    = false;

        entries_.push_back(std::move(entry));
        acc = std::move(candidate);
    }

    if (entries_.empty()) {
        rendered_index_.clear();
        last_report_.total_index_tokens = 0;
    } else {
        rendered_index_                 = std::move(acc);
        last_report_.total_index_tokens = tokenizer_.count_tokens(rendered_index_);
    }
    last_report_.indexed_count = entries_.size();

    return last_report_;
}

std::string ProgressiveSkillIndexer::render_boot_index() const {
    return rendered_index_;
}

bool ProgressiveSkillIndexer::load_skill_body(const std::string& name,
                                              std::string& out_body,
                                              std::string* err) {
    out_body.clear();
    std::string target_low = to_lower_ascii(name);
    for (auto& entry : entries_) {
        if (to_lower_ascii(entry.name) != target_low) continue;

        std::string reject_reason;
        if (!is_safe_workspace_regular_file(workspace_root_, entry.file_path, &reject_reason)) {
            if (err) *err = "unsafe skill path: " + reject_reason;
            return false;
        }

        std::string full_text;
        std::string read_err;
        if (!read_file_nofollow_bounded(entry.file_path,
                                        kSkillBodyMaxBytes,
                                        full_text,
                                        nullptr,
                                        /*stop_after_frontmatter=*/false,
                                        &read_err)) {
            if (err) *err = read_err;
            return false;
        }

        out_body          = strip_yaml_frontmatter(full_text);
        entry.body_loaded = true;
        ++lazy_load_count_;
        return true;
    }

    if (err) *err = "skill not found in boot index: " + name;
    return false;
}

bool ProgressiveSkillIndexer::is_body_loaded(const std::string& name) const {
    std::string target_low = to_lower_ascii(name);
    for (const auto& entry : entries_) {
        if (to_lower_ascii(entry.name) == target_low) {
            return entry.body_loaded;
        }
    }
    return false;
}

// ============================================================================
// 2. Credential Redaction & Deferred MCP Tool Search Indexer
// ============================================================================

bool is_non_secret_token_counter(std::string_view low) {
    return low == "max_tokens" || low == "min_tokens" || low == "prompt_tokens" ||
           low == "input_tokens" || low == "output_tokens" || low == "total_tokens" ||
           low == "cached_tokens" || low == "tokens_saved" || low == "token_budget" ||
           low == "token_limit" || low == "tokens" || low == "tokenizer" ||
           low == "max_index_tokens" || low == "total_index_tokens" ||
           low == "target_post_compact_tokens" || low == "prune_threshold_tokens";
}

bool is_secret_header_name(std::string_view header_name) {
    std::string low = to_lower_ascii(trim_ascii(header_name));
    if (low.empty() || is_non_secret_token_counter(low)) return false;
    if (low == "authorization" || low == "proxy-authorization" ||
        low == "cookie" || low == "set-cookie" ||
        low == "x-api-key" || low == "api-key" || low == "apikey" ||
        low == "x-auth-token" || low == "x-access-token" || low == "x-token" ||
        low == "x-secret" || low == "x-client-secret" || low == "x-csrf-token" ||
        low == "x-session-token") {
        return true;
    }
    if (low.find("api-key") != std::string::npos ||
        low.find("apikey") != std::string::npos ||
        low.find("secret") != std::string::npos ||
        low.find("password") != std::string::npos ||
        low.find("cookie") != std::string::npos ||
        low.find("authorization") != std::string::npos) {
        return true;
    }
    return low == "token" ||
           (low.size() >= 6 &&
            (low.rfind("-token") == low.size() - 6 || low.rfind("_token") == low.size() - 6));
}

bool is_secret_key(std::string_view key) {
    std::string low = to_lower_ascii(trim_ascii(key));
    if (low.empty() || is_non_secret_token_counter(low)) return false;

    if (low == "api_key" || low == "apikey" || low == "api-key" ||
        low == "token" || low == "secret" || low == "password" ||
        low == "passwd" || low == "pwd" || low == "authorization" ||
        low == "cookie" || low == "set-cookie" || low == "set_cookie" ||
        low == "private_key" || low == "private-key" ||
        low == "access_key" || low == "access-key" ||
        low == "credential" || low == "credentials" ||
        low == "bearer" || low == "x-api-key" || low == "x_api_key") {
        return true;
    }

    if (low.find("api_key") != std::string::npos ||
        low.find("api-key") != std::string::npos ||
        low.find("apikey") != std::string::npos ||
        low.find("secret") != std::string::npos ||
        low.find("password") != std::string::npos ||
        low.find("passwd") != std::string::npos ||
        low.find("authorization") != std::string::npos ||
        low.find("cookie") != std::string::npos ||
        low.find("private_key") != std::string::npos ||
        low.find("private-key") != std::string::npos ||
        low.find("access_key") != std::string::npos ||
        low.find("credential") != std::string::npos ||
        low.find("bearer") != std::string::npos) {
        return true;
    }

    // Match *_token / *-token / token_* / token-* (avoiding *_tokens counters).
    if (low.size() >= 6 &&
        (low.rfind("_token") == low.size() - 6 || low.rfind("-token") == low.size() - 6 ||
         low.rfind("token_", 0) == 0 || low.rfind("token-", 0) == 0)) {
        return true;
    }

    return false;
}

std::string redact_url_credentials(const std::string& url, size_t* redacted_count) {
    size_t scheme_pos = url.find("://");
    if (scheme_pos == std::string::npos) return url;

    std::string out = url;
    size_t auth_start = scheme_pos + 3;
    size_t slash_pos  = out.find('/', auth_start);
    size_t query_pos  = out.find('?', auth_start);
    size_t auth_end   = std::min(slash_pos, query_pos);
    size_t at_pos     = out.find('@', auth_start);
    if (at_pos != std::string::npos && at_pos < auth_end) {
        std::string userinfo = out.substr(auth_start, at_pos - auth_start);
        if (userinfo != kRedactedPlaceholder) {
            out.replace(auth_start, at_pos - auth_start, kRedactedPlaceholder);
            if (redacted_count) ++(*redacted_count);
        }
    }

    // Redact secret query parameters (?api_key=...&token=...)
    size_t q = out.find('?');
    if (q != std::string::npos) {
        std::string prefix = out.substr(0, q + 1);
        std::string query  = out.substr(q + 1);
        std::string rebuilt;
        size_t pos = 0;
        while (pos <= query.size()) {
            size_t amp = query.find('&', pos);
            std::string part = (amp == std::string::npos) ? query.substr(pos)
                                                          : query.substr(pos, amp - pos);
            size_t eq = part.find('=');
            if (eq != std::string::npos) {
                std::string k = part.substr(0, eq);
                std::string v = part.substr(eq + 1);
                if (is_secret_key(k) && v != kRedactedPlaceholder) {
                    part = k + "=" + kRedactedPlaceholder;
                    if (redacted_count) ++(*redacted_count);
                }
            }
            if (!rebuilt.empty()) rebuilt.push_back('&');
            rebuilt += part;
            if (amp == std::string::npos) break;
            pos = amp + 1;
        }
        out = prefix + rebuilt;
    }
    return out;
}

std::string redact_mcp_arg(const std::string& arg, size_t* redacted_count) {
    if (arg.empty()) return arg;

    // Form 1: --header=<name>:<value> or -H=<name>:<value>
    std::string low = to_lower_ascii(arg);
    if (low.rfind("--header=", 0) == 0) {
        std::string body = arg.substr(9);
        std::string red  = redact_header_kv_pair(body, redacted_count);
        return arg.substr(0, 9) + red;
    }
    if (low.rfind("-h=", 0) == 0 && arg.size() > 3 && arg[1] == 'H') {
        std::string body = arg.substr(3);
        std::string red  = redact_header_kv_pair(body, redacted_count);
        return arg.substr(0, 3) + red;
    }
    // Form 2: -HAuthorization:Bearer ... (attached to -H)
    if (arg.size() > 2 && arg[0] == '-' && arg[1] == 'H' && arg.find(':') != std::string::npos) {
        std::string body = arg.substr(2);
        std::string red  = redact_header_kv_pair(body, redacted_count);
        return arg.substr(0, 2) + red;
    }

    // Form 3: URL with embedded credentials or secret query params (must run before generic '=' check)
    if (arg.find("://") != std::string::npos) {
        std::string cur = redact_url_credentials(arg, redacted_count);
        return redact_bearer_or_basic_inline(cur, redacted_count);
    }

    // Form 4: --api-key=..., --token=..., KEY=SECRET
    size_t eq = arg.find('=');
    if (eq != std::string::npos) {
        std::string lhs = arg.substr(0, eq);
        std::string rhs = arg.substr(eq + 1);
        std::string lhs_low = to_lower_ascii(lhs);
        if (is_secret_cli_flag_name(lhs_low) || is_secret_key(lhs)) {
            if (rhs != kRedactedPlaceholder) {
                if (redacted_count) ++(*redacted_count);
                return lhs + "=" + kRedactedPlaceholder;
            }
            return arg;
        }
    }

    // Form 5: Standalone header value "Authorization: Bearer ..." / "x-api-key: ..."
    if (arg.find(':') != std::string::npos) {
        size_t before = redacted_count ? *redacted_count : 0;
        std::string hdr_red = redact_header_kv_pair(arg, redacted_count);
        if (hdr_red != arg || (redacted_count && *redacted_count > before)) {
            return hdr_red;
        }
    }

    // Form 6: Inline Bearer / Basic token anywhere in arg
    return redact_bearer_or_basic_inline(arg, redacted_count);
}

std::vector<std::string> redact_mcp_args(const std::vector<std::string>& args,
                                         size_t* redacted_count) {
    std::vector<std::string> out;
    out.reserve(args.size());
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& cur = args[i];
        std::string low = to_lower_ascii(cur);

        // Two-token header flag: -H "Authorization: Bearer ..." or --header "x-api-key: ..."
        if ((cur == "-H" || low == "--header") && i + 1 < args.size()) {
            out.push_back(cur);
            out.push_back(redact_mcp_arg(args[i + 1], redacted_count));
            ++i;
            continue;
        }
        // Two-token secret flag: --api-key sk-..., --token ..., -u user:pass
        if (is_secret_cli_flag_name(low) && i + 1 < args.size()) {
            out.push_back(cur);
            if (args[i + 1] != kRedactedPlaceholder) {
                out.push_back(kRedactedPlaceholder);
                if (redacted_count) ++(*redacted_count);
            } else {
                out.push_back(args[i + 1]);
            }
            ++i;
            continue;
        }

        out.push_back(redact_mcp_arg(cur, redacted_count));
    }
    return out;
}

std::string redact_mcp_command_line(const std::string& cmd, size_t* redacted_count) {
    if (cmd.empty()) return cmd;

    // Tokenize preserving quote characters so we can rebuild faithfully while redacting.
    struct Span {
        std::string raw;
        std::string unquoted;
        char        quote = 0;
        bool        is_ws = false;
    };
    std::vector<Span> spans;
    size_t i = 0;
    while (i < cmd.size()) {
        if (std::isspace(static_cast<unsigned char>(cmd[i]))) {
            size_t start = i;
            while (i < cmd.size() && std::isspace(static_cast<unsigned char>(cmd[i]))) ++i;
            spans.push_back({cmd.substr(start, i - start), "", 0, true});
            continue;
        }
        size_t start = i;
        char q = 0;
        std::string unq;
        if (cmd[i] == '"' || cmd[i] == '\'') {
            q = cmd[i++];
            while (i < cmd.size()) {
                if (q == '"' && cmd[i] == '\\' && i + 1 < cmd.size()) {
                    unq.push_back(cmd[i + 1]);
                    i += 2;
                } else if (cmd[i] == q) {
                    ++i;
                    break;
                } else {
                    unq.push_back(cmd[i++]);
                }
            }
            spans.push_back({cmd.substr(start, i - start), unq, q, false});
        } else {
            while (i < cmd.size() && !std::isspace(static_cast<unsigned char>(cmd[i]))) {
                if (cmd[i] == '"' || cmd[i] == '\'') {
                    char inner_q = cmd[i++];
                    while (i < cmd.size() && cmd[i] != inner_q) {
                        if (inner_q == '"' && cmd[i] == '\\' && i + 1 < cmd.size()) {
                            unq.push_back(cmd[i + 1]);
                            i += 2;
                        } else {
                            unq.push_back(cmd[i++]);
                        }
                    }
                    if (i < cmd.size() && cmd[i] == inner_q) ++i;
                } else {
                    unq.push_back(cmd[i++]);
                }
            }
            spans.push_back({cmd.substr(start, i - start), unq, 0, false});
        }
    }

    // Collect indices of non-whitespace tokens for paired-flag inspection.
    std::vector<size_t> tok_idx;
    for (size_t k = 0; k < spans.size(); ++k) {
        if (!spans[k].is_ws) tok_idx.push_back(k);
    }

    auto rewrap = [](const Span& orig, const std::string& replaced) -> std::string {
        if (orig.quote == '"') return "\"" + replaced + "\"";
        if (orig.quote == '\'') return "'" + replaced + "'";
        return replaced;
    };

    for (size_t t = 0; t < tok_idx.size(); ++t) {
        Span& sp = spans[tok_idx[t]];
        std::string low = to_lower_ascii(sp.unquoted);

        if ((sp.unquoted == "-H" || low == "--header") && t + 1 < tok_idx.size()) {
            Span& next = spans[tok_idx[t + 1]];
            std::string red = redact_mcp_arg(next.unquoted, redacted_count);
            if (red != next.unquoted) {
                next.raw = rewrap(next, red);
            }
            ++t;
            continue;
        }
        if (is_secret_cli_flag_name(low) && t + 1 < tok_idx.size()) {
            Span& next = spans[tok_idx[t + 1]];
            if (next.unquoted != kRedactedPlaceholder) {
                next.raw = rewrap(next, kRedactedPlaceholder);
                if (redacted_count) ++(*redacted_count);
            }
            ++t;
            continue;
        }

        std::string red = redact_mcp_arg(sp.unquoted, redacted_count);
        if (red != sp.unquoted) {
            sp.raw = rewrap(sp, red);
        }
    }

    std::string rebuilt;
    rebuilt.reserve(cmd.size() + 32);
    for (const auto& sp : spans) {
        rebuilt += sp.raw;
    }
    return redact_bearer_or_basic_inline(rebuilt, redacted_count);
}

McpServerConfig redact_mcp_server(const McpServerConfig& cfg, size_t* redacted_count) {
    McpServerConfig out = cfg;
    out.command = redact_mcp_command_line(cfg.command, redacted_count);
    out.args    = redact_mcp_args(cfg.args, redacted_count);
    out.url     = redact_url_credentials(cfg.url, redacted_count);

    for (auto& [k, v] : out.env) {
        if (is_secret_key(k)) {
            if (v != kRedactedPlaceholder) {
                v = kRedactedPlaceholder;
                if (redacted_count) ++(*redacted_count);
            }
        } else {
            v = redact_mcp_arg(v, redacted_count);
        }
    }

    for (auto& [k, v] : out.headers) {
        if (is_secret_header_name(k) || is_secret_key(k)) {
            if (v != kRedactedPlaceholder) {
                v = kRedactedPlaceholder;
                if (redacted_count) ++(*redacted_count);
            }
        } else {
            v = redact_mcp_arg(v, redacted_count);
        }
    }

    return out;
}

void DeferredMcpIndexer::clear() {
    servers_.clear();
    tools_.clear();
    deferred_schemas_.clear();
}

void DeferredMcpIndexer::add_redacted_server(const McpServerConfig& raw_cfg, ImportReport* report) {
    size_t red = 0;
    McpServerConfig safe = redact_mcp_server(raw_cfg, &red);
    if (report) {
        report->credentials_redacted += red;
    }

    // Deduplicate by server_name (first imported / higher priority wins).
    for (const auto& existing : servers_) {
        if (existing.server_name == safe.server_name) return;
    }
    servers_.push_back(std::move(safe));
    if (report) {
        ++report->servers_imported;
    }
}

void DeferredMcpIndexer::register_deferred_tool(const std::string& server_name,
                                                const std::string& tool_name,
                                                const std::string& one_line_desc,
                                                const wh::Json& full_schema,
                                                const std::string& source_harness) {
    std::string key = server_name + "::" + tool_name;
    if (deferred_schemas_.find(key) != deferred_schemas_.end()) {
        return;
    }
    DeferredMcpTool t;
    t.server_name    = server_name;
    t.tool_name      = tool_name;
    t.one_line_desc  = sanitize_one_line(one_line_desc, 160);
    t.source_harness = source_harness;
    t.schema_loaded  = false;
    tools_.push_back(std::move(t));
    deferred_schemas_[key] = full_schema;
}

bool DeferredMcpIndexer::import_mcp_servers_object(const wh::Json& servers_obj,
                                                   const std::string& source_harness,
                                                   ImportReport* report) {
    if (!servers_obj.is_object()) return false;

    for (const auto& [name, entry] : servers_obj.as_obj()) {
        if (!entry.is_object()) continue;

        McpServerConfig cfg;
        cfg.server_name    = name;
        cfg.source_harness = source_harness;
        cfg.command        = entry.get("command").as_str();
        cfg.url            = entry.get("url").as_str();
        cfg.transport      = entry.has("transport")
                                 ? entry.get("transport").as_str("stdio")
                                 : (!cfg.url.empty() ? "http" : "stdio");
        cfg.enabled        = entry.has("enabled") ? entry.get("enabled").as_bool(true) : true;

        if (entry.get("args").is_array()) {
            for (const auto& a : entry.get("args").as_arr()) {
                if (a.is_string()) cfg.args.push_back(a.as_str());
            }
        }
        if (entry.get("env").is_object()) {
            for (const auto& [ek, ev] : entry.get("env").as_obj()) {
                cfg.env[ek] = ev.as_str();
            }
        }
        if (entry.get("headers").is_object()) {
            for (const auto& [hk, hv] : entry.get("headers").as_obj()) {
                cfg.headers[hk] = hv.as_str();
            }
        }

        add_redacted_server(cfg, report);

        if (entry.get("tools").is_array()) {
            for (const auto& tool_j : entry.get("tools").as_arr()) {
                if (!tool_j.is_object()) continue;
                std::string tname = tool_j.get("name").as_str();
                if (tname.empty()) continue;
                std::string tdesc = tool_j.get("description").as_str();
                wh::Json schema   = wh::Json::object();
                if (tool_j.has("inputSchema")) schema = tool_j.get("inputSchema");
                else if (tool_j.has("input_schema")) schema = tool_j.get("input_schema");
                else if (tool_j.has("schema")) schema = tool_j.get("schema");
                size_t before = tools_.size();
                register_deferred_tool(name, tname, tdesc, schema, source_harness);
                if (report && tools_.size() > before) {
                    ++report->tools_indexed;
                }
            }
        }
    }
    return true;
}

bool DeferredMcpIndexer::import_mako_mcp_json(const std::string& json_text,
                                              ImportReport* report,
                                              std::string* err) {
    wh::Json doc;
    if (!wh::Json::try_parse(json_text, doc) || !doc.is_object()) {
        if (err) *err = "invalid .mako/mcp.json";
        return false;
    }
    if (doc.has("mcpServers") && doc.get("mcpServers").is_object()) {
        return import_mcp_servers_object(doc.get("mcpServers"), "mako", report);
    }
    if (doc.has("servers") && doc.get("servers").is_object()) {
        return import_mcp_servers_object(doc.get("servers"), "mako", report);
    }
    return true;
}

bool DeferredMcpIndexer::import_claude_settings_json(const std::string& json_text,
                                                     ImportReport* report,
                                                     std::string* err) {
    wh::Json doc;
    if (!wh::Json::try_parse(json_text, doc) || !doc.is_object()) {
        if (err) *err = "invalid .claude/settings.json";
        return false;
    }
    if (doc.has("mcpServers") && doc.get("mcpServers").is_object()) {
        return import_mcp_servers_object(doc.get("mcpServers"), "claude", report);
    }
    return true;
}

bool DeferredMcpIndexer::import_codex_config_toml(const std::string& toml_text,
                                                  ImportReport* report,
                                                  std::string* err) {
    (void)err;
    std::map<std::string, McpServerConfig> parsed;
    std::vector<std::string> order;
    struct PendingTool {
        std::string server;
        std::string name;
        std::string desc;
        wh::Json    schema = wh::Json::object();
    };
    std::vector<PendingTool> pending_tools;

    auto ensure_server = [&](const std::string& sname) -> McpServerConfig& {
        auto it = parsed.find(sname);
        if (it == parsed.end()) {
            order.push_back(sname);
            McpServerConfig cfg;
            cfg.server_name    = sname;
            cfg.source_harness = "codex";
            it = parsed.emplace(sname, std::move(cfg)).first;
        }
        return it->second;
    };

    std::string cur_server;
    std::string cur_subtable; // "", "env", "headers", "tools"
    bool in_multiline_array = false;
    std::string multiline_key;
    std::string multiline_buf;

    std::istringstream iss(toml_text);
    std::string raw_line;
    while (std::getline(iss, raw_line)) {
        std::string line = trim_ascii(strip_toml_inline_comment(raw_line));
        if (line.empty()) continue;

        if (in_multiline_array) {
            multiline_buf += " " + line;
            if (line.find(']') != std::string::npos) {
                in_multiline_array = false;
                if (!cur_server.empty() && multiline_key == "args") {
                    ensure_server(cur_server).args = parse_toml_string_array(multiline_buf);
                }
                multiline_key.clear();
                multiline_buf.clear();
            }
            continue;
        }

        // [[mcp_servers.<name>.tools]]
        if (line.size() >= 4 && line.rfind("[[", 0) == 0 &&
            line.compare(line.size() - 2, 2, "]]") == 0) {
            std::string hdr = trim_ascii(line.substr(2, line.size() - 4));
            auto parts = parse_toml_section_path(hdr);
            if (parts.size() == 3 && parts[0] == "mcp_servers" && parts[2] == "tools") {
                cur_server   = parts[1];
                cur_subtable = "tools";
                ensure_server(cur_server);
                pending_tools.push_back({cur_server, "", "", wh::Json::object()});
            } else {
                cur_server.clear();
                cur_subtable.clear();
            }
            continue;
        }

        // [mcp_servers.<name>] or [mcp_servers.<name>.env|headers]
        if (line.size() >= 2 && line.front() == '[' && line.back() == ']') {
            std::string hdr = trim_ascii(line.substr(1, line.size() - 2));
            auto parts = parse_toml_section_path(hdr);
            if (parts.size() >= 2 && parts[0] == "mcp_servers") {
                cur_server = parts[1];
                ensure_server(cur_server);
                cur_subtable = (parts.size() >= 3) ? parts[2] : "";
            } else {
                cur_server.clear();
                cur_subtable.clear();
            }
            continue;
        }

        if (cur_server.empty()) continue;

        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = unquote_yaml_or_toml(line.substr(0, eq));
        std::string val = trim_ascii(line.substr(eq + 1));

        McpServerConfig& srv = ensure_server(cur_server);

        if (cur_subtable == "env") {
            srv.env[key] = unquote_yaml_or_toml(val);
        } else if (cur_subtable == "headers") {
            srv.headers[key] = unquote_yaml_or_toml(val);
        } else if (cur_subtable == "tools" && !pending_tools.empty()) {
            auto& pt = pending_tools.back();
            if (key == "name") pt.name = unquote_yaml_or_toml(val);
            else if (key == "description") pt.desc = unquote_yaml_or_toml(val);
            else if (key == "schema_json" || key == "input_schema") {
                wh::Json parsed_schema;
                if (wh::Json::try_parse(unquote_yaml_or_toml(val), parsed_schema)) {
                    pt.schema = std::move(parsed_schema);
                }
            }
        } else if (cur_subtable.empty()) {
            if (key == "command") {
                srv.command = unquote_yaml_or_toml(val);
            } else if (key == "url") {
                srv.url       = unquote_yaml_or_toml(val);
                srv.transport = "http";
            } else if (key == "transport") {
                srv.transport = unquote_yaml_or_toml(val);
            } else if (key == "enabled") {
                srv.enabled = (to_lower_ascii(val) != "false");
            } else if (key == "args") {
                if (!val.empty() && val.front() == '[' && val.find(']') == std::string::npos) {
                    in_multiline_array = true;
                    multiline_key      = "args";
                    multiline_buf      = val;
                } else {
                    srv.args = parse_toml_string_array(val);
                }
            } else if (key == "env" && !val.empty() && val.front() == '{') {
                for (const auto& [ek, ev] : parse_toml_inline_table(val)) {
                    srv.env[ek] = ev;
                }
            } else if (key == "headers" && !val.empty() && val.front() == '{') {
                for (const auto& [hk, hv] : parse_toml_inline_table(val)) {
                    srv.headers[hk] = hv;
                }
            }
        }
    }

    for (const auto& sname : order) {
        add_redacted_server(parsed[sname], report);
    }
    for (const auto& pt : pending_tools) {
        if (pt.name.empty()) continue;
        size_t before = tools_.size();
        register_deferred_tool(pt.server, pt.name, pt.desc, pt.schema, "codex");
        if (report && tools_.size() > before) {
            ++report->tools_indexed;
        }
    }
    return true;
}

DeferredMcpIndexer::ImportReport DeferredMcpIndexer::import_workspace(
    const std::string& workspace_root) {
    namespace fs = std::filesystem;
    ImportReport report;

    struct SourceSpec {
        const char* rel_path;
        int         kind; // 0=mako, 1=claude, 2=codex
    };
    static constexpr SourceSpec kSources[] = {
        {".mako/mcp.json",       0},
        {".claude/settings.json", 1},
        {".codex/config.toml",   2},
    };

    for (const auto& src : kSources) {
        fs::path p = fs::path(workspace_root) / src.rel_path;
#ifdef _WIN32
        std::error_code sec;
        if (!fs::exists(fs::symlink_status(p, sec)) || sec) continue;
#else
        struct stat st {};
        if (::lstat(p.c_str(), &st) != 0) continue;
#endif

        std::string reason;
        if (!is_safe_workspace_regular_file(workspace_root, p.string(), &reason)) {
            if (reason == "symlink") ++report.rejected_symlinks;
            report.warnings.push_back("Rejected unsafe MCP config: " + p.string() +
                                      " (" + reason + ")");
            continue;
        }

        std::string content;
        std::string read_err;
        if (!read_file_nofollow_bounded(p.string(), 262144, content, nullptr, false, &read_err)) {
            report.warnings.push_back("Failed reading MCP config: " + p.string() +
                                      " (" + read_err + ")");
            continue;
        }
        ++report.files_scanned;

        std::string parse_err;
        bool ok = false;
        if (src.kind == 0) ok = import_mako_mcp_json(content, &report, &parse_err);
        else if (src.kind == 1) ok = import_claude_settings_json(content, &report, &parse_err);
        else ok = import_codex_config_toml(content, &report, &parse_err);

        if (!ok && !parse_err.empty()) {
            report.warnings.push_back(parse_err);
        }
    }

    return report;
}

std::string DeferredMcpIndexer::render_zone1_names_index() const {
    if (tools_.empty()) return "";
    std::string out = "[DEFERRED_MCP_TOOLS]\n";
    for (const auto& t : tools_) {
        out += "- " + t.server_name + "::" + t.tool_name;
        if (!t.one_line_desc.empty()) {
            out += " — " + t.one_line_desc;
        }
        out.push_back('\n');
    }
    return out;
}

std::vector<McpToolSearchResult> DeferredMcpIndexer::search_deferred_tools(
    const std::string& query,
    size_t max_results) {
    std::vector<McpToolSearchResult> results;
    if (max_results == 0 || tools_.empty()) return results;

    std::string q_low = to_lower_ascii(trim_ascii(query));
    auto q_terms      = tokenize_search_terms(q_low);

    std::vector<std::pair<size_t, double>> scored;
    for (size_t idx = 0; idx < tools_.size(); ++idx) {
        const auto& t = tools_[idx];
        std::string srv_low  = to_lower_ascii(t.server_name);
        std::string name_low = to_lower_ascii(t.tool_name);
        std::string desc_low = to_lower_ascii(t.one_line_desc);
        std::string full_key = srv_low + "::" + name_low;

        double score = 0.0;
        if (q_low.empty()) {
            score = 1.0;
        } else {
            if (name_low == q_low || full_key == q_low) score += 10.0;
            if (name_low.find(q_low) != std::string::npos) score += 5.0;
            if (srv_low.find(q_low) != std::string::npos) score += 3.0;
            if (desc_low.find(q_low) != std::string::npos) score += 2.0;

            for (const auto& term : q_terms) {
                if (term.empty()) continue;
                if (name_low == term) score += 4.0;
                else if (name_low.find(term) != std::string::npos) score += 2.5;
                if (srv_low.find(term) != std::string::npos) score += 1.5;
                if (desc_low.find(term) != std::string::npos) score += 1.0;
            }
        }

        if (score > 0.0) {
            scored.push_back({idx, score});
        }
    }

    std::stable_sort(scored.begin(), scored.end(),
                     [](const auto& a, const auto& b) { return a.second > b.second; });

    if (scored.size() > max_results) scored.resize(max_results);

    for (const auto& [idx, sc] : scored) {
        tools_[idx].schema_loaded = true;
        std::string key = tools_[idx].server_name + "::" + tools_[idx].tool_name;
        wh::Json schema = wh::Json::object();
        auto it = deferred_schemas_.find(key);
        if (it != deferred_schemas_.end()) {
            schema = it->second;
        }
        results.push_back({tools_[idx], std::move(schema), sc});
    }
    return results;
}

wh::Json DeferredMcpIndexer::export_redacted_servers_json() const {
    wh::Json root = wh::Json::object();
    wh::Json map  = wh::Json::object();
    for (const auto& srv : servers_) {
        // Re-apply redaction defensively so export can never leak even if modified.
        McpServerConfig safe = redact_mcp_server(srv);
        wh::Json sj = wh::Json::object();
        sj["source_harness"] = safe.source_harness;
        sj["transport"]      = safe.transport;
        sj["enabled"]        = safe.enabled;
        if (!safe.command.empty()) sj["command"] = safe.command;
        if (!safe.url.empty()) sj["url"] = safe.url;
        if (!safe.args.empty()) {
            wh::Json arr = wh::Json::array();
            for (const auto& a : safe.args) arr.push(a);
            sj["args"] = std::move(arr);
        }
        if (!safe.env.empty()) {
            wh::Json env_j = wh::Json::object();
            for (const auto& [k, v] : safe.env) env_j[k] = v;
            sj["env"] = std::move(env_j);
        }
        if (!safe.headers.empty()) {
            wh::Json hdr_j = wh::Json::object();
            for (const auto& [k, v] : safe.headers) hdr_j[k] = v;
            sj["headers"] = std::move(hdr_j);
        }
        map[safe.server_name] = std::move(sj);
    }
    root["mcpServers"] = std::move(map);
    return root;
}

// ============================================================================
// 3. Safe hooks.json Importer (Default Unpinned -> TrustedHookStore Required)
// ============================================================================

std::string SafeHookImporter::normalize_hook_event(std::string_view raw_event) {
    std::string low = to_lower_ascii(trim_ascii(raw_event));
    if (low == "pretooluse" || low == "pre_tool_use" || low == "pre_tool") return "pre_tool";
    if (low == "posttooluse" || low == "post_tool_use" || low == "post_tool") return "post_tool";
    if (low == "precommit" || low == "pre_commit") return "pre_commit";
    if (low == "onhandoff" || low == "on_handoff" || low == "stop" || low == "subagentstop") {
        return "on_handoff";
    }
    return low;
}

bool SafeHookImporter::import_mako_hooks_json(const std::string& json_text,
                                              const std::string& workspace_root,
                                              const std::string& source_file,
                                              std::vector<ImportedHook>& out,
                                              std::string* err) {
    wh::Json doc;
    if (!wh::Json::try_parse(json_text, doc) || !doc.is_object()) {
        if (err) *err = "invalid .mako/hooks.json";
        return false;
    }

    auto push_hook = [&](const std::string& event_name,
                         const std::string& cmd,
                         const std::vector<std::string>& args,
                         const std::string& id,
                         const std::string& matcher) {
        if (cmd.empty()) return;
        ImportedHook h;
        h.definition.event         = normalize_hook_event(event_name);
        h.definition.command       = cmd;
        h.definition.args          = args;
        h.definition.origin        = wh::HookOrigin::RepoLocal;
        h.definition.workspace_dir = workspace_root;
        h.definition.id            = id;
        h.source_harness           = "mako";
        h.source_file              = source_file;
        h.matcher                  = matcher;
        h.computed_sha256          = wh::TrustedHookStore::compute_hook_sha256(h.definition);
        h.trusted_hash_verified    = false; // STRICT DEFAULT: unpinned until explicit SHA-256 pin!
        out.push_back(std::move(h));
    };

    if (doc.has("hooks") && doc.get("hooks").is_array()) {
        for (const auto& item : doc.get("hooks").as_arr()) {
            if (!item.is_object()) continue;
            std::vector<std::string> args;
            if (item.get("args").is_array()) {
                for (const auto& a : item.get("args").as_arr()) {
                    if (a.is_string()) args.push_back(a.as_str());
                }
            }
            push_hook(item.get("event").as_str("pre_tool"),
                      item.get("command").as_str(),
                      args,
                      item.get("id").as_str(),
                      item.get("matcher").as_str());
        }
        return true;
    }

    // Event-keyed object form: { "pre_tool": "cmd", "post_tool": { "command": "...", "args": [...] } }
    const wh::Json& table = (doc.has("hooks") && doc.get("hooks").is_object())
                                ? doc.get("hooks")
                                : doc;
    for (const auto& [ev, val] : table.as_obj()) {
        if (val.is_string()) {
            push_hook(ev, val.as_str(), {}, "", "");
        } else if (val.is_object()) {
            std::vector<std::string> args;
            if (val.get("args").is_array()) {
                for (const auto& a : val.get("args").as_arr()) {
                    if (a.is_string()) args.push_back(a.as_str());
                }
            }
            push_hook(ev,
                      val.get("command").as_str(),
                      args,
                      val.get("id").as_str(),
                      val.get("matcher").as_str());
        } else if (val.is_array()) {
            for (const auto& elem : val.as_arr()) {
                if (elem.is_string()) {
                    push_hook(ev, elem.as_str(), {}, "", "");
                } else if (elem.is_object()) {
                    std::vector<std::string> args;
                    if (elem.get("args").is_array()) {
                        for (const auto& a : elem.get("args").as_arr()) {
                            if (a.is_string()) args.push_back(a.as_str());
                        }
                    }
                    push_hook(ev,
                              elem.get("command").as_str(),
                              args,
                              elem.get("id").as_str(),
                              elem.get("matcher").as_str());
                }
            }
        }
    }
    return true;
}

bool SafeHookImporter::import_claude_hooks_json(const std::string& json_text,
                                                const std::string& workspace_root,
                                                const std::string& source_file,
                                                std::vector<ImportedHook>& out,
                                                std::string* err) {
    wh::Json doc;
    if (!wh::Json::try_parse(json_text, doc) || !doc.is_object()) {
        if (err) *err = "invalid .claude/settings.json";
        return false;
    }
    if (!doc.has("hooks") || !doc.get("hooks").is_object()) {
        return true; // settings.json with no hooks section is valid
    }

    auto add_claude_hook = [&](const std::string& event_name,
                               const std::string& cmd,
                               const std::string& matcher,
                               const std::string& id) {
        if (cmd.empty()) return;
        ImportedHook h;
        h.definition.event         = normalize_hook_event(event_name);
        h.definition.command       = cmd;
        h.definition.origin        = wh::HookOrigin::RepoLocal;
        h.definition.workspace_dir = workspace_root;
        h.definition.id            = id;
        h.source_harness           = "claude";
        h.source_file              = source_file;
        h.matcher                  = matcher;
        h.computed_sha256          = wh::TrustedHookStore::compute_hook_sha256(h.definition);
        h.trusted_hash_verified    = false; // STRICT DEFAULT: unpinned!
        out.push_back(std::move(h));
    };

    for (const auto& [ev_name, groups] : doc.get("hooks").as_obj()) {
        if (!groups.is_array()) continue;
        for (const auto& group : groups.as_arr()) {
            if (!group.is_object()) continue;
            std::string matcher = group.get("matcher").as_str();
            if (group.has("hooks") && group.get("hooks").is_array()) {
                for (const auto& inner : group.get("hooks").as_arr()) {
                    if (!inner.is_object()) continue;
                    std::string type = to_lower_ascii(inner.get("type").as_str("command"));
                    if (type == "command") {
                        add_claude_hook(ev_name,
                                        inner.get("command").as_str(),
                                        matcher,
                                        inner.get("id").as_str());
                    }
                }
            } else if (group.has("command")) {
                add_claude_hook(ev_name,
                                group.get("command").as_str(),
                                matcher,
                                group.get("id").as_str());
            }
        }
    }
    return true;
}

HookImportReport SafeHookImporter::import_workspace(const std::string& workspace_root) {
    namespace fs = std::filesystem;
    HookImportReport report;

    struct SourceSpec {
        const char* rel_path;
        bool        is_claude;
    };
    static constexpr SourceSpec kSources[] = {
        {".mako/hooks.json",      false},
        {".claude/settings.json", true},
    };

    for (const auto& src : kSources) {
        fs::path p = fs::path(workspace_root) / src.rel_path;
#ifdef _WIN32
        std::error_code sec;
        if (!fs::exists(fs::symlink_status(p, sec)) || sec) continue;
#else
        struct stat st {};
        if (::lstat(p.c_str(), &st) != 0) continue;
#endif

        std::string reason;
        if (!is_safe_workspace_regular_file(workspace_root, p.string(), &reason)) {
            if (reason == "symlink") ++report.rejected_symlinks;
            report.warnings.push_back("Rejected unsafe hook config: " + p.string() +
                                      " (" + reason + ")");
            continue;
        }

        std::string content;
        std::string read_err;
        if (!read_file_nofollow_bounded(p.string(), 262144, content, nullptr, false, &read_err)) {
            report.warnings.push_back("Failed reading hook config: " + p.string() +
                                      " (" + read_err + ")");
            continue;
        }
        ++report.files_scanned;

        std::string parse_err;
        bool ok = src.is_claude
                      ? import_claude_hooks_json(content, workspace_root, p.string(), report.hooks, &parse_err)
                      : import_mako_hooks_json(content, workspace_root, p.string(), report.hooks, &parse_err);
        if (!ok && !parse_err.empty()) {
            report.warnings.push_back(parse_err);
        }
    }

    return report;
}

size_t SafeHookImporter::verify_against_trust_store(std::vector<ImportedHook>& hooks,
                                                    const wh::TrustedHookStore& store) {
    size_t verified = 0;
    for (auto& h : hooks) {
        wh::HookTrustResult res = store.verify_hook(h.definition,
                                                    /*require_trusted_for_repo=*/true,
                                                    /*require_trusted_for_user=*/false);
        h.computed_sha256       = res.actual_sha256;
        h.trusted_hash_verified = (res.trusted && res.pinned);
        if (h.trusted_hash_verified) ++verified;
    }
    return verified;
}

std::string SafeHookImporter::pin_hook(ImportedHook& hook, wh::TrustedHookStore& store) {
    std::string sha = store.approve_hook(hook.definition);
    wh::HookTrustResult res = store.verify_hook(hook.definition,
                                                /*require_trusted_for_repo=*/true,
                                                /*require_trusted_for_user=*/false);
    hook.computed_sha256       = sha;
    hook.trusted_hash_verified = (res.trusted && res.pinned);
    return sha;
}

bool SafeHookImporter::can_execute(const ImportedHook& hook,
                                   const wh::TrustedHookStore& store,
                                   wh::HookTrustResult* out_result) {
    wh::HookTrustResult res = store.verify_hook(hook.definition,
                                                /*require_trusted_for_repo=*/true,
                                                /*require_trusted_for_user=*/false);
    if (out_result) *out_result = res;
    return hook.trusted_hash_verified && res.trusted && res.pinned;
}

// ============================================================================
// 4. Layered Config Export / Import with Guaranteed Secret Sanitization
// ============================================================================

wh::Json merge_json_layers(const wh::Json& base, const wh::Json& overlay) {
    if (!base.is_object() || !overlay.is_object()) {
        return overlay.is_null() ? base : overlay;
    }
    wh::Json merged = base;
    for (const auto& [k, v] : overlay.as_obj()) {
        if (v.is_object() && merged.has(k) && merged.get(k).is_object()) {
            merged[k] = merge_json_layers(merged.get(k), v);
        } else {
            merged[k] = v;
        }
    }
    return merged;
}

wh::Json merge_layered_config(const LayeredConfigBundle& bundle) {
    wh::Json up = merge_json_layers(bundle.user_layer, bundle.project_layer);
    return merge_json_layers(up, bundle.profile_layer);
}

wh::Json sanitize_json_secrets(const wh::Json& value, size_t* redacted_count) {
    if (value.is_object()) {
        wh::Json out = wh::Json::object();
        for (const auto& [k, v] : value.as_obj()) {
            if (is_secret_key(k) || is_secret_header_name(k)) {
                if (v.is_null()) {
                    out[k] = wh::Json(nullptr);
                } else if (v.is_string() && v.as_str() == kRedactedPlaceholder) {
                    out[k] = wh::Json(kRedactedPlaceholder);
                } else {
                    out[k] = wh::Json(kRedactedPlaceholder);
                    if (redacted_count) ++(*redacted_count);
                }
            } else {
                out[k] = sanitize_json_secrets(v, redacted_count);
            }
        }
        return out;
    }
    if (value.is_array()) {
        // Also handle paired CLI args arrays like ["-H", "Authorization: Bearer ..."].
        bool all_strings = true;
        std::vector<std::string> str_args;
        str_args.reserve(value.as_arr().size());
        for (const auto& elem : value.as_arr()) {
            if (!elem.is_string()) {
                all_strings = false;
                break;
            }
            str_args.push_back(elem.as_str());
        }
        wh::Json out = wh::Json::array();
        if (all_strings && !str_args.empty()) {
            auto redacted = redact_mcp_args(str_args, redacted_count);
            for (const auto& s : redacted) out.push(s);
            return out;
        }
        for (const auto& elem : value.as_arr()) {
            out.push(sanitize_json_secrets(elem, redacted_count));
        }
        return out;
    }
    if (value.is_string()) {
        std::string s = value.as_str();
        if (s == kRedactedPlaceholder) return value;
        std::string red = redact_mcp_command_line(s, redacted_count);
        return wh::Json(std::move(red));
    }
    return value;
}

wh::Json export_layered_config_object(const LayeredConfigBundle& bundle,
                                      size_t* redacted_count) {
    size_t count = 0;
    wh::Json user_safe    = sanitize_json_secrets(bundle.user_layer, &count);
    wh::Json project_safe = sanitize_json_secrets(bundle.project_layer, &count);
    wh::Json profile_safe = sanitize_json_secrets(bundle.profile_layer, &count);

    LayeredConfigBundle safe_bundle;
    safe_bundle.schema_version = bundle.schema_version;
    safe_bundle.user_layer     = user_safe;
    safe_bundle.project_layer  = project_safe;
    safe_bundle.profile_layer  = profile_safe;

    wh::Json effective = sanitize_json_secrets(merge_layered_config(safe_bundle), nullptr);

    wh::Json layers = wh::Json::object();
    layers["user"]    = std::move(user_safe);
    layers["project"] = std::move(project_safe);
    layers["profile"] = std::move(profile_safe);

    wh::Json root = wh::Json::object();
    root["schema_version"] = bundle.schema_version;
    root["layers"]         = std::move(layers);
    root["effective"]      = std::move(effective);

    if (redacted_count) *redacted_count += count;
    return root;
}

std::string export_layered_config_json(const LayeredConfigBundle& bundle,
                                       size_t* redacted_count) {
    return export_layered_config_object(bundle, redacted_count).dump();
}

bool import_layered_config_json(const std::string& json_text,
                                LayeredConfigBundle& out,
                                std::string* err) {
    wh::Json doc;
    if (!wh::Json::try_parse(json_text, doc) || !doc.is_object()) {
        if (err) *err = "invalid config export JSON";
        return false;
    }

    LayeredConfigBundle parsed;
    if (doc.has("schema_version") && doc.get("schema_version").is_string()) {
        parsed.schema_version = doc.get("schema_version").as_str();
    }

    if (doc.has("layers") && doc.get("layers").is_object()) {
        const auto& layers = doc.get("layers");
        if (layers.has("user") && layers.get("user").is_object()) {
            parsed.user_layer = sanitize_json_secrets(layers.get("user"));
        }
        if (layers.has("project") && layers.get("project").is_object()) {
            parsed.project_layer = sanitize_json_secrets(layers.get("project"));
        }
        if (layers.has("profile") && layers.get("profile").is_object()) {
            parsed.profile_layer = sanitize_json_secrets(layers.get("profile"));
        }
    } else {
        // Fallback: single-layer object imported into project_layer (still sanitized).
        parsed.project_layer = sanitize_json_secrets(doc);
    }

    out = std::move(parsed);
    return true;
}

bool export_layered_config_file(const std::string& file_path,
                                const LayeredConfigBundle& bundle,
                                size_t* redacted_count,
                                std::string* err) {
    std::string payload = export_layered_config_json(bundle, redacted_count);
    std::ofstream ofs(file_path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!ofs) {
        if (err) *err = "cannot open file for writing: " + file_path;
        return false;
    }
    ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    ofs.put('\n');
    if (!ofs.good()) {
        if (err) *err = "write failed: " + file_path;
        return false;
    }
    return true;
}

bool import_layered_config_file(const std::string& file_path,
                                LayeredConfigBundle& out,
                                std::string* err) {
    std::ifstream ifs(file_path, std::ios::in | std::ios::binary);
    if (!ifs) {
        if (err) *err = "cannot open file for reading: " + file_path;
        return false;
    }
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        std::istreambuf_iterator<char>());
    return import_layered_config_json(content, out, err);
}

} // namespace wh::ecosystem
