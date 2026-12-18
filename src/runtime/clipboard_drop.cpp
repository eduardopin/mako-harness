#include "harness/clipboard_drop.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace wh {

namespace {

std::string trim_whitespace(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string ascii_lower_str(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

int hex_digit_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string url_percent_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hex_digit_val(s[i + 1]);
            int lo = hex_digit_val(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

bool is_posix_escape_target(char c) {
    if (std::isalnum(static_cast<unsigned char>(c))) return false;
    return c == ' ' || c == '\t' || c == '\'' || c == '"' || c == '\\' ||
           c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}' ||
           c == '&' || c == ';' || c == '$' || c == '#' || c == '!' || c == '~' ||
           c == '*' || c == '?' || c == '<' || c == '>' || c == '|' || c == '`' ||
           c == ',' || c == '=' || c == '+' || c == '@' || c == '%' || c == '^';
}

std::string format_size_human(uint64_t bytes) {
    char buf[32];
    if (bytes >= 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1fMB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        uint64_t kb = (bytes + 512ULL) / 1024ULL;
        std::snprintf(buf, sizeof(buf), "%lluKB", static_cast<unsigned long long>(std::max<uint64_t>(1, kb)));
    } else {
        std::snprintf(buf, sizeof(buf), "%lluB", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

std::string image_mime_for_ext(const std::string& ext_lower) {
    if (ext_lower == ".png")  return "image/png";
    if (ext_lower == ".jpg" || ext_lower == ".jpeg") return "image/jpeg";
    if (ext_lower == ".webp") return "image/webp";
    if (ext_lower == ".gif")  return "image/gif";
    if (ext_lower == ".bmp")  return "image/bmp";
    if (ext_lower == ".svg")  return "image/svg+xml";
    return {};
}

std::string text_mime_for_ext(const std::string& ext_lower) {
    if (ext_lower == ".cpp" || ext_lower == ".cc" || ext_lower == ".cxx" ||
        ext_lower == ".hpp" || ext_lower == ".hh" || ext_lower == ".h" || ext_lower == ".c") {
        return "text/x-c++";
    }
    if (ext_lower == ".py")   return "text/x-python";
    if (ext_lower == ".rs")   return "text/x-rust";
    if (ext_lower == ".go")   return "text/x-go";
    if (ext_lower == ".ts" || ext_lower == ".tsx") return "text/typescript";
    if (ext_lower == ".js" || ext_lower == ".jsx") return "text/javascript";
    if (ext_lower == ".json") return "application/json";
    if (ext_lower == ".md")   return "text/markdown";
    if (ext_lower == ".toml") return "application/toml";
    if (ext_lower == ".yaml" || ext_lower == ".yml") return "application/yaml";
    if (ext_lower == ".sh" || ext_lower == ".bash")  return "text/x-shellscript";
    return "text/plain";
}

bool resolve_existing_path(const std::string& candidate,
                           const std::string& workspace_dir,
                           std::filesystem::path& out_path) {
    namespace fs = std::filesystem;
    if (candidate.empty()) return false;

    std::string expanded = expand_user_path(candidate);
    std::error_code ec;
    fs::path p(expanded);
    if (fs::exists(p, ec) && !ec) {
        out_path = p;
        return true;
    }

    if (!p.is_absolute() && !workspace_dir.empty() && workspace_dir != ".") {
        fs::path wp = fs::path(workspace_dir) / p;
        ec.clear();
        if (fs::exists(wp, ec) && !ec) {
            out_path = wp;
            return true;
        }
    }
    return false;
}

Attachment build_attachment_for_path(const std::filesystem::path& p) {
    namespace fs = std::filesystem;
    Attachment att;
    att.id   = clipboard_detail::next_attachment_id("att");
    att.path = p.string();

    std::error_code ec;
    if (fs::is_directory(p, ec) && !ec) {
        att.kind = AttachmentKind::Directory;
        std::string clean = platform_detail::strip_trailing_seps(p.string());
        std::string fname = fs::path(clean).filename().string();
        if (fname.empty()) fname = clean.empty() ? "/" : clean;
        if (fname.back() != '/') fname.push_back('/');
        att.display_name = fname;
        att.mime_type    = "inode/directory";

        std::vector<std::string> entries;
        for (const auto& entry : fs::directory_iterator(p, ec)) {
            if (ec) break;
            std::string name = entry.path().filename().string();
            std::error_code isd_ec;
            if (entry.is_directory(isd_ec) && !isd_ec) {
                name.push_back('/');
            }
            entries.push_back(std::move(name));
        }
        std::sort(entries.begin(), entries.end());

        constexpr size_t kMaxEntries = 30;
        std::ostringstream oss;
        const size_t shown = std::min(entries.size(), kMaxEntries);
        for (size_t i = 0; i < shown; ++i) {
            oss << entries[i] << '\n';
        }
        if (entries.size() > kMaxEntries) {
            oss << "... (" << (entries.size() - kMaxEntries) << " more entries)\n";
        }
        att.text_content = oss.str();
        att.size_bytes   = att.text_content.size();
        att.est_tokens   = static_cast<uint32_t>(std::max<size_t>(1, att.size_bytes / 4));
        return att;
    }

    const std::string ext_lower = ascii_lower_str(p.extension().string());
    const std::string img_mime  = image_mime_for_ext(ext_lower);
    const uint64_t    fsize     = fs::file_size(p, ec);
    att.size_bytes              = ec ? 0ULL : fsize;
    att.display_name            = p.filename().string();
    if (att.display_name.empty()) att.display_name = att.path;

    if (!img_mime.empty()) {
        att.kind       = AttachmentKind::Image;
        att.mime_type  = img_mime;
        att.est_tokens = 256u;
        return att;
    }

    att.kind      = AttachmentKind::FileCode;
    att.mime_type = text_mime_for_ext(ext_lower);

    constexpr size_t kMaxReadBytes = 64u * 1024u;
    std::ifstream ifs(p, std::ios::in | std::ios::binary);
    if (ifs.is_open()) {
        std::string buf(kMaxReadBytes, '\0');
        ifs.read(buf.data(), static_cast<std::streamsize>(kMaxReadBytes));
        std::streamsize got = ifs.gcount();
        buf.resize(static_cast<size_t>(std::max<std::streamsize>(0, got)));

        bool truncated = (att.size_bytes > kMaxReadBytes);
        if (!truncated) {
            char extra = 0;
            if (ifs.read(&extra, 1) && ifs.gcount() > 0) {
                truncated = true;
            }
        }
        if (truncated) {
            buf += "\n... [truncated at 64 KiB; total size " + std::to_string(att.size_bytes) + " bytes]";
        }
        att.text_content = std::move(buf);
        if (att.size_bytes == 0 && !att.text_content.empty()) {
            att.size_bytes = att.text_content.size();
        }
    }
    const uint64_t token_basis = std::min<uint64_t>(att.size_bytes, kMaxReadBytes);
    att.est_tokens = static_cast<uint32_t>(token_basis / 4ULL);
    if (att.est_tokens == 0 && token_basis > 0) att.est_tokens = 1;
    return att;
}

size_t count_text_lines(const std::string& s) {
    if (s.empty()) return 0;
    size_t lines = 0;
    for (char c : s) {
        if (c == '\n') ++lines;
    }
    if (s.back() != '\n') ++lines;
    return std::max<size_t>(1, lines);
}

bool is_single_line_http_url(const std::string& trimmed) {
    if (trimmed.size() < 9) return false;
    const std::string low = ascii_lower_str(trimmed.substr(0, 8));
    if (low.rfind("http://", 0) != 0 && low.rfind("https://", 0) != 0) return false;
    for (unsigned char c : trimmed) {
        if (std::isspace(c)) return false;
    }
    return true;
}

std::string save_clipboard_image_bytes(const std::string& save_dir,
                                       const std::string& bytes,
                                       const std::string& ext) {
    namespace fs = std::filesystem;
    std::string dir = save_dir.empty() ? ".harness/attachments" : save_dir;
    std::error_code ec;
    fs::create_directories(dir, ec);

    static std::atomic<uint64_t> clip_seq{1};
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    const uint64_t seq = clip_seq.fetch_add(1, std::memory_order_relaxed);
    std::string fname = "clip-" + std::to_string(now_ms) + "-" + std::to_string(seq) + ext;
    fs::path out_path = fs::path(dir) / fname;

    std::ofstream ofs(out_path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return {};
    ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!ofs.good()) return {};
    return out_path.string();
}

std::string strip_trailing_crlf(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
        s.pop_back();
    }
    return s;
}

} // namespace

namespace clipboard_detail {

std::string next_attachment_id(const char* prefix) {
    static std::atomic<uint64_t> seq{1};
    const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed);
    return std::string(prefix) + "-" + std::to_string(n);
}

std::string decode_file_uri_if_applicable(const std::string& tok) {
    if (tok.size() < 7) return tok;
    const std::string head = ascii_lower_str(tok.substr(0, 7));
    if (head != "file://") return tok;

    std::string rest = tok.substr(7);
    if (rest.size() >= 10 && ascii_lower_str(rest.substr(0, 10)) == "localhost/") {
        rest = rest.substr(9);
    }
    std::string decoded = url_percent_decode(rest);
    if (decoded.size() >= 3 && decoded[0] == '/' &&
        std::isalpha(static_cast<unsigned char>(decoded[1])) && decoded[2] == ':') {
        decoded.erase(0, 1);
    }
    return decoded;
}

} // namespace clipboard_detail

std::vector<std::string> split_dropped_tokens(const std::string& raw) {
    std::vector<std::string> tokens;
    std::string cur;
    bool in_token = false;
    char quote = '\0';

    for (size_t i = 0; i < raw.size(); ++i) {
        char c = raw[i];
        if (quote == '\'') {
            if (c == '\'') {
                quote = '\0';
            } else {
                cur.push_back(c);
            }
            continue;
        }
        if (quote == '"') {
            if (c == '"') {
                quote = '\0';
            } else if (c == '\\' && i + 1 < raw.size() && raw[i + 1] == '"') {
                cur.push_back('"');
                ++i;
            } else {
                cur.push_back(c);
            }
            continue;
        }

        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (in_token) {
                if (!cur.empty()) {
                    tokens.push_back(clipboard_detail::decode_file_uri_if_applicable(cur));
                }
                cur.clear();
                in_token = false;
            }
            continue;
        }
        if (c == '\'' || c == '"') {
            quote = c;
            in_token = true;
            continue;
        }
        if (c == '\\' && i + 1 < raw.size() && is_posix_escape_target(raw[i + 1])) {
            cur.push_back(raw[i + 1]);
            in_token = true;
            ++i;
            continue;
        }
        cur.push_back(c);
        in_token = true;
    }

    if (in_token && !cur.empty()) {
        tokens.push_back(clipboard_detail::decode_file_uri_if_applicable(cur));
    }
    return tokens;
}

PasteParseResult classify_drop_or_paste(const std::string& raw,
                                        const std::string& workspace_dir,
                                        const std::string& harness_dir) {
    (void)harness_dir;
    PasteParseResult result;
    if (raw.empty()) return result;

    const std::string trimmed = trim_whitespace(raw);
    if (trimmed.empty()) return result;

    std::vector<std::string> tokens = split_dropped_tokens(raw);
    if (!tokens.empty()) {
        std::vector<std::filesystem::path> resolved;
        resolved.reserve(tokens.size());
        bool all_exist = true;
        for (const auto& tok : tokens) {
            std::filesystem::path p;
            if (resolve_existing_path(tok, workspace_dir, p)) {
                resolved.push_back(std::move(p));
            } else {
                all_exist = false;
                break;
            }
        }
        if (all_exist && !resolved.empty()) {
            for (const auto& p : resolved) {
                result.attachments.push_back(build_attachment_for_path(p));
            }
            return result;
        }
    }

    {
        std::string single = clipboard_detail::decode_file_uri_if_applicable(trimmed);
        std::filesystem::path p;
        if (resolve_existing_path(single, workspace_dir, p)) {
            result.attachments.push_back(build_attachment_for_path(p));
            return result;
        }
    }

    if (trimmed.find('\n') != std::string::npos) {
        std::vector<std::filesystem::path> line_paths;
        std::istringstream iss(trimmed);
        std::string line;
        bool all_lines_exist = true;
        while (std::getline(iss, line)) {
            std::string lt = trim_whitespace(line);
            if (lt.empty()) continue;
            if (lt.size() >= 2 && ((lt.front() == '\'' && lt.back() == '\'') ||
                                   (lt.front() == '"' && lt.back() == '"'))) {
                lt = lt.substr(1, lt.size() - 2);
            }
            lt = clipboard_detail::decode_file_uri_if_applicable(lt);
            std::filesystem::path p;
            if (resolve_existing_path(lt, workspace_dir, p)) {
                line_paths.push_back(std::move(p));
            } else {
                all_lines_exist = false;
                break;
            }
        }
        if (all_lines_exist && !line_paths.empty()) {
            for (const auto& p : line_paths) {
                result.attachments.push_back(build_attachment_for_path(p));
            }
            return result;
        }
    }

    if (is_single_line_http_url(trimmed)) {
        Attachment att;
        att.id           = clipboard_detail::next_attachment_id("url");
        att.kind         = AttachmentKind::Url;
        att.display_name = trimmed;
        att.path         = trimmed;
        att.mime_type    = "text/uri-list";
        att.text_content = trimmed;
        att.size_bytes   = trimmed.size();
        att.est_tokens   = static_cast<uint32_t>(std::max<size_t>(1, trimmed.size() / 4));
        result.attachments.push_back(std::move(att));
        return result;
    }

    const size_t line_cnt = count_text_lines(raw);
    if (line_cnt >= 8 || raw.size() >= 400) {
        Attachment att;
        att.id           = clipboard_detail::next_attachment_id("snip");
        att.kind         = AttachmentKind::TextSnippet;
        att.display_name = "paste " + std::to_string(line_cnt) + "L";
        att.mime_type    = "text/plain";
        att.text_content = raw;
        att.size_bytes   = raw.size();
        att.est_tokens   = static_cast<uint32_t>(std::max<size_t>(1, raw.size() / 4));
        result.attachments.push_back(std::move(att));
        return result;
    }

    std::string flat;
    flat.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\r') {
            if (i + 1 < raw.size() && raw[i + 1] == '\n') continue;
            flat.push_back(' ');
        } else if (raw[i] == '\n') {
            flat.push_back(' ');
        } else {
            flat.push_back(raw[i]);
        }
    }
    result.inline_text = std::move(flat);
    return result;
}

std::string format_attachment_chip(const Attachment& a, bool removable) {
    const std::string close = removable ? " ×]" : "]";
    switch (a.kind) {
        case AttachmentKind::Image: {
            std::string name = a.display_name.empty() ? "image" : a.display_name;
            return "[🖼 " + name + " " + format_size_human(a.size_bytes) + close;
        }
        case AttachmentKind::FileCode: {
            std::string name = a.display_name.empty() ? "file" : a.display_name;
            return "[📄 " + name + " " + format_size_human(a.size_bytes) + close;
        }
        case AttachmentKind::Directory: {
            std::string name = a.display_name.empty() ? "dir/" : a.display_name;
            if (name.back() != '/') name.push_back('/');
            return "[📁 " + name + close;
        }
        case AttachmentKind::TextSnippet: {
            std::string lbl = a.display_name.empty()
                                  ? ("paste " + std::to_string(count_text_lines(a.text_content)) + "L")
                                  : a.display_name;
            return "[📋 " + lbl + close;
        }
        case AttachmentKind::Url: {
            std::string u = a.display_name.empty() ? a.path : a.display_name;
            if (u.size() > 28) u = u.substr(0, 25) + "...";
            return "[🔗 " + u + close;
        }
    }
    return "[📋 " + a.display_name + close;
}

std::string format_attachments_for_prompt(const std::vector<Attachment>& atts,
                                          const std::string& user_text) {
    if (atts.empty()) return user_text;

    std::ostringstream oss;
    oss << "[Attachments: " << atts.size() << "]\n";
    for (const auto& a : atts) {
        switch (a.kind) {
            case AttachmentKind::Image:
                oss << "[Image: " << a.display_name
                    << " | path=" << a.path
                    << " | mime=" << (a.mime_type.empty() ? "image/png" : a.mime_type)
                    << " | size=" << format_size_human(a.size_bytes) << "]\n";
                break;
            case AttachmentKind::FileCode:
                oss << "[File: " << (a.path.empty() ? a.display_name : a.path)
                    << " | mime=" << (a.mime_type.empty() ? "text/plain" : a.mime_type)
                    << " | size=" << format_size_human(a.size_bytes)
                    << " | ~" << a.est_tokens << " tok]\n";
                oss << "```\n" << a.text_content;
                if (!a.text_content.empty() && a.text_content.back() != '\n') oss << '\n';
                oss << "```\n";
                break;
            case AttachmentKind::Directory:
                oss << "[Directory: " << (a.path.empty() ? a.display_name : a.path)
                    << " | mime=inode/directory]\n"
                    << a.text_content;
                if (!a.text_content.empty() && a.text_content.back() != '\n') oss << '\n';
                break;
            case AttachmentKind::Url:
                oss << "[URL: " << (a.path.empty() ? a.display_name : a.path)
                    << " | mime=text/uri-list]\n";
                break;
            case AttachmentKind::TextSnippet:
                oss << "[Snippet: " << a.display_name
                    << " | mime=text/plain"
                    << " | size=" << format_size_human(a.size_bytes)
                    << " | ~" << a.est_tokens << " tok]\n"
                    << a.text_content;
                if (!a.text_content.empty() && a.text_content.back() != '\n') oss << '\n';
                break;
        }
    }

    if (!user_text.empty()) {
        oss << '\n' << user_text;
    }
    return oss.str();
}

ClipboardData read_system_clipboard(const std::string& save_dir,
                                    ClipboardBackendFn backend_override) {
    if (backend_override) {
        return backend_override(save_dir);
    }

    ClipboardData out;
    constexpr int kClipTimeoutMs = 800;

#if defined(__APPLE__)
    {
        std::string pbpaste = find_executable_in_path("pbpaste");
        if (!pbpaste.empty()) {
            auto r = run_process_isolated(pbpaste, {}, "", {}, {}, "", nullptr, kClipTimeoutMs);
            if (!r.spawn_failed && !r.timed_out && r.exit_code == 0) {
                out.ok        = true;
                out.is_image  = false;
                out.text      = r.stdout_data;
                out.mime_type = "text/plain";
                out.backend   = "pbpaste";
                return out;
            }
            out.error = r.error.empty() ? "pbpaste failed" : r.error;
            return out;
        }
        out.error = "pbpaste not found";
        return out;
    }
#elif defined(_WIN32)
    {
        std::string ps = find_executable_in_path("powershell.exe");
        if (ps.empty()) ps = find_executable_in_path("pwsh.exe");
        if (!ps.empty()) {
            auto r = run_process_isolated(
                ps, {"-NoProfile", "-Command", "Get-Clipboard"}, "", {}, {}, "", nullptr, kClipTimeoutMs);
            if (!r.spawn_failed && !r.timed_out && r.exit_code == 0) {
                out.ok        = true;
                out.is_image  = false;
                out.text      = strip_trailing_crlf(r.stdout_data);
                out.mime_type = "text/plain";
                out.backend   = "powershell";
                return out;
            }
            out.error = r.error.empty() ? "powershell Get-Clipboard failed" : r.error;
            return out;
        }
        out.error = "powershell.exe not found";
        return out;
    }
#else
    const char* wayland_disp = std::getenv("WAYLAND_DISPLAY");
    if (wayland_disp != nullptr && *wayland_disp != '\0') {
        std::string wl_paste = find_executable_in_path("wl-paste");
        if (!wl_paste.empty()) {
            auto types = run_process_isolated(
                wl_paste, {"--list-types"}, "", {}, {}, "", nullptr, kClipTimeoutMs);
            if (!types.spawn_failed && !types.timed_out && types.exit_code == 0) {
                std::string img_mime;
                std::string img_ext;
                if (types.stdout_data.find("image/png") != std::string::npos) {
                    img_mime = "image/png";
                    img_ext  = ".png";
                } else if (types.stdout_data.find("image/jpeg") != std::string::npos) {
                    img_mime = "image/jpeg";
                    img_ext  = ".jpg";
                }
                if (!img_mime.empty()) {
                    auto img = run_process_isolated(
                        wl_paste, {"--type", img_mime}, "", {}, {}, "", nullptr, kClipTimeoutMs);
                    if (!img.spawn_failed && !img.timed_out && img.exit_code == 0 && !img.stdout_data.empty()) {
                        std::string saved = save_clipboard_image_bytes(save_dir, img.stdout_data, img_ext);
                        if (!saved.empty()) {
                            out.ok         = true;
                            out.is_image   = true;
                            out.image_path = std::move(saved);
                            out.mime_type  = img_mime;
                            out.backend    = "wl-paste";
                            return out;
                        }
                    }
                }
            }
            if (!types.timed_out) {
                auto txt = run_process_isolated(
                    wl_paste, {"--no-newline"}, "", {}, {}, "", nullptr, kClipTimeoutMs);
                if (!txt.spawn_failed && !txt.timed_out && txt.exit_code == 0) {
                    out.ok        = true;
                    out.is_image  = false;
                    out.text      = std::move(txt.stdout_data);
                    out.mime_type = "text/plain";
                    out.backend   = "wl-paste";
                    return out;
                }
            }
        }
    }

    const char* x11_disp = std::getenv("DISPLAY");
    if (x11_disp != nullptr && *x11_disp != '\0') {
        std::string xclip = find_executable_in_path("xclip");
        if (!xclip.empty()) {
            auto targets = run_process_isolated(
                xclip, {"-o", "-selection", "clipboard", "-t", "TARGETS"}, "", {}, {}, "", nullptr, kClipTimeoutMs);
            if (!targets.spawn_failed && !targets.timed_out && targets.exit_code == 0) {
                std::string img_mime;
                std::string img_ext;
                if (targets.stdout_data.find("image/png") != std::string::npos) {
                    img_mime = "image/png";
                    img_ext  = ".png";
                } else if (targets.stdout_data.find("image/jpeg") != std::string::npos) {
                    img_mime = "image/jpeg";
                    img_ext  = ".jpg";
                }
                if (!img_mime.empty()) {
                    auto img = run_process_isolated(
                        xclip, {"-o", "-selection", "clipboard", "-t", img_mime}, "", {}, {}, "", nullptr, kClipTimeoutMs);
                    if (!img.spawn_failed && !img.timed_out && img.exit_code == 0 && !img.stdout_data.empty()) {
                        std::string saved = save_clipboard_image_bytes(save_dir, img.stdout_data, img_ext);
                        if (!saved.empty()) {
                            out.ok         = true;
                            out.is_image   = true;
                            out.image_path = std::move(saved);
                            out.mime_type  = img_mime;
                            out.backend    = "xclip";
                            return out;
                        }
                    }
                }
            }
            auto txt = run_process_isolated(
                xclip, {"-o", "-selection", "clipboard"}, "", {}, {}, "", nullptr, kClipTimeoutMs);
            if (!txt.spawn_failed && !txt.timed_out && txt.exit_code == 0) {
                out.ok        = true;
                out.is_image  = false;
                out.text      = std::move(txt.stdout_data);
                out.mime_type = "text/plain";
                out.backend   = "xclip";
                return out;
            }
        }

        std::string xsel = find_executable_in_path("xsel");
        if (!xsel.empty()) {
            auto txt = run_process_isolated(
                xsel, {"-ob"}, "", {}, {}, "", nullptr, kClipTimeoutMs);
            if (!txt.spawn_failed && !txt.timed_out && txt.exit_code == 0) {
                out.ok        = true;
                out.is_image  = false;
                out.text      = std::move(txt.stdout_data);
                out.mime_type = "text/plain";
                out.backend   = "xsel";
                return out;
            }
        }
    }

    {
        std::string ps = find_executable_in_path("powershell.exe");
        if (!ps.empty()) {
            auto r = run_process_isolated(
                ps, {"-NoProfile", "-Command", "Get-Clipboard"}, "", {}, {}, "", nullptr, kClipTimeoutMs);
            if (!r.spawn_failed && !r.timed_out && r.exit_code == 0) {
                out.ok        = true;
                out.is_image  = false;
                out.text      = strip_trailing_crlf(r.stdout_data);
                out.mime_type = "text/plain";
                out.backend   = "powershell.exe";
                return out;
            }
        }
    }

    out.error = "No clipboard backend available (install wl-clipboard, xclip, or xsel)";
    return out;
#endif
}

namespace {

#ifndef _WIN32
bool pipe_stdin_to_clipboard_tool(const std::string& exe,
                                  const std::vector<std::string>& args,
                                  std::string_view payload,
                                  int timeout_ms = 600) {
    if (exe.empty()) return false;
    int pfd[2]{-1, -1};
    if (::pipe(pfd) != 0) return false;

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pfd[0]);
        ::close(pfd[1]);
        return false;
    }
    if (pid == 0) {
        ::close(pfd[1]);
        ::dup2(pfd[0], STDIN_FILENO);
        ::close(pfd[0]);
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        argv.push_back(const_cast<char*>(exe.c_str()));
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execv(exe.c_str(), argv.data());
        ::_exit(127);
    }

    ::close(pfd[0]);
    size_t written = 0;
    while (written < payload.size()) {
        const ssize_t n = ::write(pfd[1], payload.data() + written, payload.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        written += static_cast<size_t>(n);
    }
    ::close(pfd[1]);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    int status = 0;
    while (true) {
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        }
        if (r < 0) {
            return (written == payload.size());
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            // Clipboard daemon stayed in foreground (some xclip builds); stdin already delivered
            return (written == payload.size());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}
#endif

} // namespace

bool write_system_clipboard(std::string_view utf8, std::string* backend_out) {
    if (utf8.empty()) return false;
#if defined(_WIN32)
    std::string clip = find_executable_in_path("clip.exe");
    if (!clip.empty()) {
        auto r = run_process_isolated(clip, {}, std::string(utf8), {}, {}, "", nullptr, 600);
        if (!r.spawn_failed && !r.timed_out && r.exit_code == 0) {
            if (backend_out) *backend_out = "clip.exe";
            return true;
        }
    }
    return false;
#elif defined(__APPLE__)
    std::string pb = find_executable_in_path("pbcopy");
    if (!pb.empty() && pipe_stdin_to_clipboard_tool(pb, {}, utf8)) {
        if (backend_out) *backend_out = "pbcopy";
        return true;
    }
    return false;
#else
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    if (wayland != nullptr && *wayland != '\0') {
        std::string wl = find_executable_in_path("wl-copy");
        if (!wl.empty() && pipe_stdin_to_clipboard_tool(wl, {}, utf8)) {
            if (backend_out) *backend_out = "wl-copy";
            return true;
        }
    }
    const char* x11 = std::getenv("DISPLAY");
    if (x11 != nullptr && *x11 != '\0') {
        std::string xclip = find_executable_in_path("xclip");
        if (!xclip.empty() && pipe_stdin_to_clipboard_tool(xclip, {"-selection", "clipboard"}, utf8)) {
            if (backend_out) *backend_out = "xclip";
            return true;
        }
        std::string xsel = find_executable_in_path("xsel");
        if (!xsel.empty() && pipe_stdin_to_clipboard_tool(xsel, {"-ib"}, utf8)) {
            if (backend_out) *backend_out = "xsel";
            return true;
        }
    }
    std::string clip_wsl = find_executable_in_path("clip.exe");
    if (!clip_wsl.empty() && pipe_stdin_to_clipboard_tool(clip_wsl, {}, utf8)) {
        if (backend_out) *backend_out = "clip.exe";
        return true;
    }
    return false;
#endif
}

} // namespace wh
