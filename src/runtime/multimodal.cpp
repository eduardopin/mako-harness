#include "harness/multimodal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <set>
#include <sstream>
#include <thread>
#include <utility>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace wh {

std::string base64_encode(const uint8_t* data, size_t len) {
    static constexpr char kAlphabet[65] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!data || len == 0) return {};

    std::string out;
    out.reserve(((len + 2u) / 3u) * 4u);

    size_t i = 0;
    while (i + 3u <= len) {
        const uint32_t triple = (static_cast<uint32_t>(data[i]) << 16u) |
                                (static_cast<uint32_t>(data[i + 1u]) << 8u) |
                                static_cast<uint32_t>(data[i + 2u]);
        out.push_back(kAlphabet[(triple >> 18u) & 0x3Fu]);
        out.push_back(kAlphabet[(triple >> 12u) & 0x3Fu]);
        out.push_back(kAlphabet[(triple >> 6u) & 0x3Fu]);
        out.push_back(kAlphabet[triple & 0x3Fu]);
        i += 3u;
    }

    const size_t rem = len - i;
    if (rem == 1u) {
        const uint32_t v = static_cast<uint32_t>(data[i]) << 16u;
        out.push_back(kAlphabet[(v >> 18u) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 12u) & 0x3Fu]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2u) {
        const uint32_t v = (static_cast<uint32_t>(data[i]) << 16u) |
                           (static_cast<uint32_t>(data[i + 1u]) << 8u);
        out.push_back(kAlphabet[(v >> 18u) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 12u) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 6u) & 0x3Fu]);
        out.push_back('=');
    }
    return out;
}

std::string base64_encode(const std::string& bytes) {
    if (bytes.empty()) return {};
    return base64_encode(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
}

bool base64_decode(const std::string& b64, std::string& out_bytes) {
    out_bytes.clear();

    static constexpr std::array<int8_t, 256> kTable = []() {
        std::array<int8_t, 256> t{};
        t.fill(-1);
        for (int c = 'A'; c <= 'Z'; ++c) t[static_cast<size_t>(c)] = static_cast<int8_t>(c - 'A');
        for (int c = 'a'; c <= 'z'; ++c) t[static_cast<size_t>(c)] = static_cast<int8_t>(26 + (c - 'a'));
        for (int c = '0'; c <= '9'; ++c) t[static_cast<size_t>(c)] = static_cast<int8_t>(52 + (c - '0'));
        t[static_cast<size_t>('+')] = 62;
        t[static_cast<size_t>('/')] = 63;
        return t;
    }();

    std::string clean;
    clean.reserve(b64.size());
    for (unsigned char uc : b64) {
        if (uc == ' ' || uc == '\t' || uc == '\r' || uc == '\n') continue;
        clean.push_back(static_cast<char>(uc));
    }

    if (clean.empty()) return true;
    if ((clean.size() % 4u) != 0u) return false;

    out_bytes.reserve((clean.size() / 4u) * 3u);

    for (size_t i = 0; i < clean.size(); i += 4u) {
        const unsigned char c0 = static_cast<unsigned char>(clean[i]);
        const unsigned char c1 = static_cast<unsigned char>(clean[i + 1u]);
        const unsigned char c2 = static_cast<unsigned char>(clean[i + 2u]);
        const unsigned char c3 = static_cast<unsigned char>(clean[i + 3u]);

        const int8_t v0 = kTable[c0];
        const int8_t v1 = kTable[c1];
        if (v0 < 0 || v1 < 0) {
            out_bytes.clear();
            return false;
        }

        const bool pad2 = (c2 == '=');
        const bool pad3 = (c3 == '=');
        if ((pad2 || pad3) && (i + 4u != clean.size())) {
            out_bytes.clear();
            return false;
        }
        if (pad2 && !pad3) {
            out_bytes.clear();
            return false;
        }

        const int8_t v2 = pad2 ? 0 : kTable[c2];
        const int8_t v3 = pad3 ? 0 : kTable[c3];
        if (v2 < 0 || v3 < 0) {
            out_bytes.clear();
            return false;
        }

        const uint32_t triple = (static_cast<uint32_t>(v0) << 18u) |
                                (static_cast<uint32_t>(v1) << 12u) |
                                (static_cast<uint32_t>(v2) << 6u) |
                                static_cast<uint32_t>(v3);

        out_bytes.push_back(static_cast<char>((triple >> 16u) & 0xFFu));
        if (!pad2) {
            out_bytes.push_back(static_cast<char>((triple >> 8u) & 0xFFu));
        }
        if (!pad3) {
            out_bytes.push_back(static_cast<char>(triple & 0xFFu));
        }
    }
    return true;
}

namespace multimodal_detail {

std::string to_lower(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1u]))) --b;
    return s.substr(a, b - a);
}

} // namespace multimodal_detail

namespace {

bool starts_with(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

std::string toml_escape_string(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8u);
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:   out.push_back(c); break;
        }
    }
    return out;
}

std::string toml_unescape_string(const std::string& raw) {
    std::string t = multimodal_detail::trim(raw);
    if (t.size() >= 2u && t.front() == '"' && t.back() == '"') {
        std::string inner = t.substr(1u, t.size() - 2u);
        std::string out;
        out.reserve(inner.size());
        for (size_t i = 0; i < inner.size(); ++i) {
            if (inner[i] == '\\' && i + 1u < inner.size()) {
                char e = inner[++i];
                switch (e) {
                    case '\\': out.push_back('\\'); break;
                    case '"':  out.push_back('"');  break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    default:   out.push_back(e);    break;
                }
            } else {
                out.push_back(inner[i]);
            }
        }
        return out;
    }
    if (t.size() >= 2u && t.front() == '\'' && t.back() == '\'') {
        return t.substr(1u, t.size() - 2u);
    }
    return t;
}

} // namespace

std::string detect_media_mime(const std::string& path) {
    if (path.empty()) return {};
    std::string clean = path;
    auto q = clean.find_first_of("?#");
    if (q != std::string::npos) clean.resize(q);

    size_t slash = clean.find_last_of("/\\");
    size_t dot = clean.find_last_of('.');
    if (dot == std::string::npos) return {};
    if (slash != std::string::npos && dot < slash) return {};

    std::string ext = multimodal_detail::to_lower(clean.substr(dot));
    if (ext == ".png")                    return "image/png";
    if (ext == ".jpg" || ext == ".jpeg")  return "image/jpeg";
    if (ext == ".webp")                   return "image/webp";
    if (ext == ".gif")                    return "image/gif";
    if (ext == ".bmp")                    return "image/bmp";
    if (ext == ".mp4")                    return "video/mp4";
    if (ext == ".webm")                   return "video/webm";
    if (ext == ".mov")                    return "video/quicktime";
    if (ext == ".mkv")                    return "video/x-matroska";
    if (ext == ".mp3")                    return "audio/mpeg";
    if (ext == ".wav")                    return "audio/wav";
    if (ext == ".ogg")                    return "audio/ogg";
    if (ext == ".m4a")                    return "audio/mp4";
    if (ext == ".pdf")                    return "application/pdf";
    return {};
}

bool is_image_path(const std::string& path) {
    return starts_with(detect_media_mime(path), "image/");
}

bool is_video_path(const std::string& path) {
    return starts_with(detect_media_mime(path), "video/");
}

bool is_audio_path(const std::string& path) {
    return starts_with(detect_media_mime(path), "audio/");
}

bool file_to_data_uri(const std::string& path,
                      std::string& uri_out,
                      std::string* err_out,
                      size_t max_bytes) {
    namespace fs = std::filesystem;
    uri_out.clear();
    if (path.empty()) {
        if (err_out) *err_out = "empty media path";
        return false;
    }

    const std::string expanded = expand_user_path(path);
    std::error_code ec;
    fs::path p(expanded);
    if (!fs::exists(p, ec) || ec || !fs::is_regular_file(p, ec) || ec) {
        if (err_out) *err_out = "media file not found: " + expanded;
        return false;
    }

    const uint64_t fsize = fs::file_size(p, ec);
    if (ec) {
        if (err_out) *err_out = "unable to stat media file: " + expanded;
        return false;
    }
    if (fsize > static_cast<uint64_t>(max_bytes)) {
        if (err_out) {
            *err_out = "media file exceeds max_bytes limit (" + std::to_string(fsize) +
                       " > " + std::to_string(max_bytes) + ")";
        }
        return false;
    }

    const std::string mime = detect_media_mime(expanded);
    if (mime.empty()) {
        if (err_out) *err_out = "unsupported media MIME type for: " + expanded;
        return false;
    }

    std::ifstream ifs(p, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) {
        if (err_out) *err_out = "unable to open media file: " + expanded;
        return false;
    }

    std::string bytes;
    bytes.resize(static_cast<size_t>(fsize));
    if (fsize > 0) {
        ifs.read(bytes.data(), static_cast<std::streamsize>(fsize));
        const std::streamsize got = ifs.gcount();
        if (got < 0) {
            if (err_out) *err_out = "failed reading media file: " + expanded;
            return false;
        }
        bytes.resize(static_cast<size_t>(got));
    }

    uri_out = "data:" + mime + ";base64," + base64_encode(bytes);
    return true;
}

std::vector<MediaAttachmentRef> extract_media_refs_from_text(const std::string& prompt_text) {
    namespace fs = std::filesystem;
    std::vector<MediaAttachmentRef> out;
    std::set<std::string> seen;

    auto classify_kind_from_mime = [](const std::string& mime) -> std::string {
        if (starts_with(mime, "image/")) return "image";
        if (starts_with(mime, "video/")) return "video";
        if (starts_with(mime, "audio/")) return "audio";
        return {};
    };

    auto normalize_dedup_key = [](const std::string& p) -> std::string {
        std::string exp = expand_user_path(p);
        std::error_code ec;
        fs::path fp(exp);
        fs::path norm = fs::weakly_canonical(fp, ec);
        return ec ? exp : norm.string();
    };

    auto push_unique = [&](const std::string& raw_path,
                           const std::string& explicit_kind,
                           const std::string& explicit_mime) {
        std::string p = multimodal_detail::trim(raw_path);
        if (p.size() >= 2u && ((p.front() == '"' && p.back() == '"') ||
                               (p.front() == '\'' && p.back() == '\''))) {
            p = p.substr(1u, p.size() - 2u);
        }
        p = clipboard_detail::decode_file_uri_if_applicable(p);
        if (p.empty()) return;

        std::string mime = detect_media_mime(p);
        if (mime.empty() && !explicit_mime.empty()) {
            mime = explicit_mime;
        }
        std::string kind = classify_kind_from_mime(mime);
        if (kind.empty() && !explicit_kind.empty()) {
            kind = explicit_kind;
            if (mime.empty()) {
                if (kind == "image") mime = "image/png";
                else if (kind == "video") mime = "video/mp4";
                else if (kind == "audio") mime = "audio/mpeg";
            }
        }
        if (kind.empty()) return;

        const std::string key = normalize_dedup_key(p);
        if (!seen.insert(key).second) return;

        MediaAttachmentRef ref;
        ref.path = p;
        ref.kind = std::move(kind);
        ref.mime = std::move(mime);
        out.push_back(std::move(ref));
    };

    size_t pos = 0;
    while (pos < prompt_text.size()) {
        size_t lb = prompt_text.find('[', pos);
        if (lb == std::string::npos) break;
        size_t rb = prompt_text.find(']', lb + 1u);
        if (rb == std::string::npos) break;

        const std::string inside = prompt_text.substr(lb + 1u, rb - lb - 1u);
        const size_t colon = inside.find(':');
        if (colon != std::string::npos) {
            const std::string tag = multimodal_detail::to_lower(multimodal_detail::trim(inside.substr(0, colon)));
            const std::string body = multimodal_detail::trim(inside.substr(colon + 1u));
            if (tag == "image" || tag == "video" || tag == "audio" || tag == "file") {
                std::string path_val;
                std::string mime_val;
                std::string first_seg;

                size_t seg_start = 0;
                bool is_first = true;
                while (seg_start <= body.size()) {
                    size_t bar = body.find('|', seg_start);
                    std::string seg = multimodal_detail::trim(
                        bar == std::string::npos ? body.substr(seg_start)
                                                 : body.substr(seg_start, bar - seg_start));
                    if (is_first) {
                        first_seg = seg;
                        is_first = false;
                    }
                    const std::string seg_low = multimodal_detail::to_lower(seg);
                    if (starts_with(seg_low, "path=")) {
                        path_val = multimodal_detail::trim(seg.substr(5u));
                    } else if (starts_with(seg_low, "mime=")) {
                        mime_val = multimodal_detail::trim(seg.substr(5u));
                    }
                    if (bar == std::string::npos) break;
                    seg_start = bar + 1u;
                }

                if (path_val.empty()) {
                    path_val = first_seg;
                }

                if (tag == "file") {
                    const std::string detected = detect_media_mime(path_val);
                    const std::string effective_mime = !detected.empty() ? detected : mime_val;
                    const std::string k = classify_kind_from_mime(effective_mime);
                    if (!k.empty()) {
                        push_unique(path_val, k, effective_mime);
                    }
                } else {
                    push_unique(path_val, tag, mime_val);
                }
            }
        }
        pos = rb + 1u;
    }

    const std::vector<std::string> tokens = split_dropped_tokens(prompt_text);
    for (const auto& raw_tok : tokens) {
        if (raw_tok.empty()) continue;
        std::string cand = raw_tok;

        auto exists_regular = [](const std::string& p) -> bool {
            std::string exp = expand_user_path(p);
            std::error_code ec;
            return fs::is_regular_file(fs::path(exp), ec) && !ec;
        };

        if (starts_with(multimodal_detail::to_lower(cand), "path=")) {
            cand = cand.substr(5u);
        }

        while (!cand.empty() && !exists_regular(cand) &&
               (cand.back() == ',' || cand.back() == ';' || cand.back() == ')' ||
                cand.back() == ']' || cand.back() == '.' || cand.back() == ':' ||
                cand.back() == '"' || cand.back() == '\'')) {
            cand.pop_back();
        }
        while (!cand.empty() && !exists_regular(cand) &&
               (cand.front() == '(' || cand.front() == '[' ||
                cand.front() == '"' || cand.front() == '\'')) {
            cand.erase(0, 1u);
        }

        if (cand.empty()) continue;
        const std::string mime = detect_media_mime(cand);
        const std::string kind = classify_kind_from_mime(mime);
        if (kind.empty()) continue;

        if (exists_regular(cand)) {
            push_unique(cand, kind, mime);
        }
    }

    return out;
}

Json build_multimodal_user_content(const std::string& text,
                                   const std::vector<MediaAttachmentRef>& media,
                                   bool allow_video_url,
                                   size_t max_file_bytes) {
    if (media.empty()) {
        return Json(text);
    }

    std::vector<Json> media_parts;
    media_parts.reserve(media.size());

    for (const auto& ref : media) {
        if (ref.path.empty()) continue;
        std::string mime = ref.mime.empty() ? detect_media_mime(ref.path) : ref.mime;
        std::string kind = ref.kind;
        if (kind.empty()) {
            if (starts_with(mime, "image/")) kind = "image";
            else if (starts_with(mime, "video/")) kind = "video";
            else if (starts_with(mime, "audio/")) kind = "audio";
        }

        if (kind == "image") {
            std::string uri;
            if (file_to_data_uri(ref.path, uri, nullptr, max_file_bytes)) {
                Json part = Json::object();
                part["type"] = "image_url";
                Json img = Json::object();
                img["url"] = std::move(uri);
                part["image_url"] = std::move(img);
                media_parts.push_back(std::move(part));
            }
        } else if (kind == "video" && allow_video_url) {
            std::string uri;
            if (file_to_data_uri(ref.path, uri, nullptr, max_file_bytes)) {
                Json part = Json::object();
                part["type"] = "video_url";
                Json vid = Json::object();
                vid["url"] = std::move(uri);
                part["video_url"] = std::move(vid);
                media_parts.push_back(std::move(part));
            }
        }
    }

    if (media_parts.empty()) {
        return Json(text);
    }

    Json arr = Json::array();
    Json text_part = Json::object();
    text_part["type"] = "text";
    text_part["text"] = text;
    arr.push(std::move(text_part));
    for (auto& mp : media_parts) {
        arr.push(std::move(mp));
    }
    return arr;
}

namespace {

bool fragment_has_vision_ref(const std::string& fragment) {
    for (const auto& r : extract_media_refs_from_text(fragment)) {
        if (r.kind == "image" || r.kind == "video") return true;
    }
    return false;
}

} // namespace

std::string strip_vision_media_from_text(const std::string& text, size_t* stripped_count) {
    size_t stripped = 0;
    const std::string notice = kVisionOmittedNotice;

    // Pass 1: "[Image: ...]" / "[Video: ...]" / "[File: x.png ...]" attachment tags, scanned exactly
    // like extract_media_refs_from_text() so every tag it would expand is replaced as a whole.
    std::string out;
    out.reserve(text.size());
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t lb = text.find('[', pos);
        if (lb == std::string::npos) break;
        const size_t rb = text.find(']', lb + 1u);
        if (rb == std::string::npos) break;
        out.append(text, pos, lb - pos);
        const std::string tag_txt = text.substr(lb, rb - lb + 1u);
        const std::string inside = tag_txt.substr(1u, tag_txt.size() - 2u);
        const size_t colon = inside.find(':');
        const std::string tag = (colon == std::string::npos)
            ? std::string()
            : multimodal_detail::to_lower(multimodal_detail::trim(inside.substr(0, colon)));
        if ((tag == "image" || tag == "video" || tag == "file") && fragment_has_vision_ref(tag_txt)) {
            out += notice;
            ++stripped;
        } else {
            out += tag_txt;
        }
        pos = rb + 1u;
    }
    if (pos < text.size()) out.append(text, pos, std::string::npos);

    // Pass 2: bare media paths (dropped/pasted paths that exist on disk).
    for (int guard = 0; guard < 64; ++guard) {
        std::string target_path;
        for (const auto& r : extract_media_refs_from_text(out)) {
            if (r.kind == "image" || r.kind == "video") {
                target_path = r.path;
                break;
            }
        }
        if (target_path.empty()) break;

        bool replaced = false;
        for (const auto& tok : split_dropped_tokens(out)) {
            if (tok.empty() || !fragment_has_vision_ref(tok)) continue;
            for (const std::string& cand : {std::string("\"") + tok + "\"", std::string("'") + tok + "'", tok}) {
                const size_t at = out.find(cand);
                if (at != std::string::npos) {
                    out.replace(at, cand.size(), notice);
                    replaced = true;
                    break;
                }
            }
            if (replaced) break;
        }
        if (!replaced) {
            const size_t at = out.find(target_path);
            if (at == std::string::npos) break; // unresolvable spelling; provider guard still drops it
            out.replace(at, target_path.size(), notice);
            replaced = true;
        }
        ++stripped;
    }

    if (stripped_count) *stripped_count = stripped;
    return out;
}

bool is_vision_unsupported_error(const std::string& err) {
    if (err.empty()) return false;
    const std::string low = multimodal_detail::to_lower(err);
    auto has = [&](const char* needle) { return low.find(needle) != std::string::npos; };

    // Unambiguous "this model cannot see" messages, regardless of status code.
    if (has("no vision encoder") || has("does not support vision") || has("doesn't support vision") ||
        has("vision is not supported") || has("vision not supported") ||
        has("does not support image") || has("doesn't support image") || has("image input is not supported") ||
        has("image_url is not supported") || has("not a multimodal model")) {
        return true;
    }
    // Generic mentions only count on a client-side rejection (HTTP 400/422).
    const bool client_reject = has("http 400") || has("http 422") || has("status 400") || has("400 bad request");
    return client_reject && (has("vision") || has("image_url") || has("image input") || has("multimodal"));
}

int parse_status_vision_enabled(const Json& status_root) {
    if (!status_root.is_object()) return -1;
    auto read_flag = [](const Json& obj) -> int {
        if (!obj.is_object()) return -1;
        if (obj.get("vision_enabled").is_bool()) return obj.get("vision_enabled").as_bool() ? 1 : 0;
        if (obj.get("supports_vision").is_bool()) return obj.get("supports_vision").as_bool() ? 1 : 0;
        return -1;
    };
    int v = read_flag(status_root);
    if (v >= 0) return v;
    for (const char* key : {"model", "capabilities", "runtime_profile"}) {
        if (status_root.has(key)) {
            v = read_flag(status_root.get(key));
            if (v >= 0) return v;
        }
    }
    return -1;
}

std::string user_connections_path() {
    const char* mako_env = std::getenv("MAKO_CONNECTIONS_FILE");
    if (mako_env && *mako_env) {
        return expand_user_path(mako_env);
    }
    const char* override_env = std::getenv("CG_HAR_CONNECTIONS_FILE");
    if (override_env && *override_env) {
        return expand_user_path(override_env);
    }
    const std::string home = home_directory();
    if (!home.empty()) {
        return platform_detail::join_path(
            platform_detail::join_path(
                platform_detail::join_path(platform_detail::strip_trailing_seps(home), ".config"),
                "mako"),
            "connections.toml");
    }
    return ".mako-connections.toml";
}

std::vector<AccountProfile> load_user_connection_profiles(const std::string& custom_path) {
    const std::string path = custom_path.empty() ? user_connections_path() : expand_user_path(custom_path);
    std::ifstream in(path);
    if (!in.is_open()) return {};

    std::vector<AccountProfile> profiles;
    std::string line;
    std::string section;

    while (std::getline(in, line)) {
        line = multimodal_detail::trim(strip_toml_comment(line));
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            section = multimodal_detail::trim(line.substr(1u, line.size() - 2u));
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;

        std::string pid;
        if (starts_with(section, "profile.") && section.size() > 8u) {
            pid = section.substr(8u);
        } else if (starts_with(section, "profiles.") && section.size() > 9u) {
            pid = section.substr(9u);
        } else {
            continue;
        }
        pid = toml_unescape_string(pid);
        if (pid.empty()) continue;

        AccountProfile* prof = nullptr;
        for (auto& existing : profiles) {
            if (existing.id == pid) {
                prof = &existing;
                break;
            }
        }
        if (!prof) {
            AccountProfile np;
            np.id = pid;
            np.label = pid;
            profiles.push_back(std::move(np));
            prof = &profiles.back();
        }

        const std::string k = multimodal_detail::trim(line.substr(0, eq));
        const std::string raw_v = multimodal_detail::trim(line.substr(eq + 1u));
        const std::string s = toml_unescape_string(raw_v);

        auto as_u32 = [&](uint32_t def) -> uint32_t {
            try { return static_cast<uint32_t>(std::stoul(s)); } catch (...) { return def; }
        };

        if (k == "label")                    prof->label = s;
        else if (k == "category")            prof->category = s;
        else if (k == "kind")                prof->kind = parse_profile_kind(s);
        else if (k == "model")               prof->model = s;
        else if (k == "endpoint")            prof->endpoint = s;
        else if (k == "api_key")             prof->api_key = s;
        else if (k == "api_key_env")         prof->api_key_env = s;
        else if (k == "config_dir")          prof->config_dir = s;
        else if (k == "binary_path")         prof->binary_path = s;
        else if (k == "extra_args")          prof->extra_args = s;
        else if (k == "ctx_hard_limit")      prof->ctx_hard_limit = as_u32(0);
        else if (k == "ctx_effective_limit") prof->ctx_effective_limit = as_u32(0);
        else if (starts_with(k, "env.") && k.size() > 4u) {
            prof->env_overrides[k.substr(4u)] = s;
        }
    }

    return profiles;
}

bool save_user_connection_profile(const AccountProfile& prof, const std::string& custom_path) {
    namespace fs = std::filesystem;
    if (prof.id.empty()) return false;

    const std::string path = custom_path.empty() ? user_connections_path() : expand_user_path(custom_path);
    std::vector<AccountProfile> all = load_user_connection_profiles(path);

    bool updated = false;
    for (auto& existing : all) {
        if (existing.id == prof.id) {
            existing = prof;
            if (existing.label.empty()) existing.label = existing.id;
            updated = true;
            break;
        }
    }
    if (!updated) {
        AccountProfile copy = prof;
        if (copy.label.empty()) copy.label = copy.id;
        all.push_back(std::move(copy));
    }

    std::ostringstream oss;
    oss << "# mako user connections & API keys (chmod 0600, local only)\n\n";
    for (const auto& p : all) {
        if (p.id.empty()) continue;
        oss << "[profile." << p.id << "]\n";
        if (!p.label.empty())
            oss << "label = \"" << toml_escape_string(p.label) << "\"\n";
        if (!p.category.empty())
            oss << "category = \"" << toml_escape_string(p.category) << "\"\n";
        oss << "kind = \"" << profile_kind_name(p.kind) << "\"\n";
        if (!p.model.empty())
            oss << "model = \"" << toml_escape_string(p.model) << "\"\n";
        if (!p.endpoint.empty())
            oss << "endpoint = \"" << toml_escape_string(p.endpoint) << "\"\n";
        if (!p.api_key.empty())
            oss << "api_key = \"" << toml_escape_string(p.api_key) << "\"\n";
        if (!p.api_key_env.empty())
            oss << "api_key_env = \"" << toml_escape_string(p.api_key_env) << "\"\n";
        if (!p.config_dir.empty())
            oss << "config_dir = \"" << toml_escape_string(p.config_dir) << "\"\n";
        if (!p.binary_path.empty())
            oss << "binary_path = \"" << toml_escape_string(p.binary_path) << "\"\n";
        if (!p.extra_args.empty())
            oss << "extra_args = \"" << toml_escape_string(p.extra_args) << "\"\n";
        if (p.ctx_hard_limit > 0)
            oss << "ctx_hard_limit = " << p.ctx_hard_limit << "\n";
        if (p.ctx_effective_limit > 0)
            oss << "ctx_effective_limit = " << p.ctx_effective_limit << "\n";
        for (const auto& [ek, ev] : p.env_overrides) {
            if (!ek.empty()) {
                oss << "env." << ek << " = \"" << toml_escape_string(ev) << "\"\n";
            }
        }
        oss << "\n";
    }

    const std::string content = oss.str();
    fs::path target(path);
    std::error_code ec;
    if (target.has_parent_path()) {
        fs::create_directories(target.parent_path(), ec);
        if (ec) return false;
    }

#if defined(_WIN32)
    std::ofstream ofs(target, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    return ofs.good();
#else
    static std::atomic<uint64_t> tmp_seq{1};
    const std::string tmp_path = path + ".tmp." + std::to_string(::getpid()) + "." +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    (void)::fchmod(fd, 0600);

    size_t written = 0;
    while (written < content.size()) {
        ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            ::unlink(tmp_path.c_str());
            return false;
        }
        written += static_cast<size_t>(n);
    }
    if (::close(fd) != 0) {
        ::unlink(tmp_path.c_str());
        return false;
    }
    if (::rename(tmp_path.c_str(), path.c_str()) != 0) {
        ::unlink(tmp_path.c_str());
        return false;
    }
    (void)::chmod(path.c_str(), 0600);
    return true;
#endif
}

bool save_profile_api_key(const std::string& profile_id,
                          ProfileKind kind,
                          const std::string& label,
                          const std::string& endpoint,
                          const std::string& model,
                          const std::string& api_key,
                          const std::string& custom_path) {
    if (profile_id.empty()) return false;

    const std::string path = custom_path.empty() ? user_connections_path() : expand_user_path(custom_path);
    AccountProfile prof;
    bool found = false;
    for (const auto& existing : load_user_connection_profiles(path)) {
        if (existing.id == profile_id) {
            prof = existing;
            found = true;
            break;
        }
    }

    prof.id = profile_id;
    prof.kind = kind;
    if (!label.empty()) prof.label = label;
    else if (prof.label.empty()) prof.label = profile_id;

    if (!endpoint.empty()) prof.endpoint = endpoint;
    if (!model.empty()) prof.model = model;
    prof.api_key = api_key;

    if (!found || prof.category.empty() || prof.category == "Default") {
        if (kind == ProfileKind::OpenRouter || kind == ProfileKind::DeepInfra ||
            kind == ProfileKind::GoogleAIStudio) {
            prof.category = "Nuvem";
        } else if (kind == ProfileKind::WarpGrid || kind == ProfileKind::OpenAICompat) {
            prof.category = "Local";
        }
    }

    return save_user_connection_profile(prof, path);
}

} // namespace wh
