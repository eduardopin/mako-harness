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

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool is_https_url(const std::string& url) {
    return url.size() >= 8u && multimodal_detail::to_lower(url.substr(0, 8u)) == "https://";
}

bool is_http_or_https_url(const std::string& url) {
    if (url.size() < 7u) return false;
    std::string p7 = multimodal_detail::to_lower(url.substr(0, 7u));
    if (p7 == "http://") return true;
    return is_https_url(url);
}

std::string escape_curl_value(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16u);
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

std::string extract_origin(const std::string& url) {
    size_t scheme_pos = url.find("://");
    if (scheme_pos == std::string::npos) return {};
    size_t host_start = scheme_pos + 3u;
    size_t slash = url.find('/', host_start);
    if (slash == std::string::npos) return url;
    return url.substr(0, slash);
}

std::string ext_from_mime(const std::string& mime_in, const std::string& fallback_ext = ".png") {
    std::string m = multimodal_detail::to_lower(multimodal_detail::trim(mime_in));
    auto semi = m.find(';');
    if (semi != std::string::npos) m = multimodal_detail::trim(m.substr(0, semi));
    if (m == "image/png")         return ".png";
    if (m == "image/jpeg" || m == "image/jpg") return ".jpg";
    if (m == "image/webp")        return ".webp";
    if (m == "image/gif")         return ".gif";
    if (m == "image/bmp")         return ".bmp";
    if (m == "video/mp4")         return ".mp4";
    if (m == "video/webm")        return ".webm";
    if (m == "video/quicktime")   return ".mov";
    if (m == "video/x-matroska")  return ".mkv";
    if (m == "audio/mpeg")        return ".mp3";
    if (m == "audio/wav")         return ".wav";
    if (m == "audio/ogg")         return ".ogg";
    if (m == "audio/mp4")         return ".m4a";
    if (m == "application/pdf")   return ".pdf";
    return fallback_ext;
}

std::string detect_ext_from_magic(const std::string& bytes, const std::string& fallback_ext = ".png") {
    if (bytes.size() >= 8u &&
        static_cast<unsigned char>(bytes[0]) == 0x89u &&
        bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G') {
        return ".png";
    }
    if (bytes.size() >= 3u &&
        static_cast<unsigned char>(bytes[0]) == 0xFFu &&
        static_cast<unsigned char>(bytes[1]) == 0xD8u &&
        static_cast<unsigned char>(bytes[2]) == 0xFFu) {
        return ".jpg";
    }
    if (bytes.size() >= 12u &&
        bytes.compare(0, 4, "RIFF") == 0 && bytes.compare(8, 4, "WEBP") == 0) {
        return ".webp";
    }
    if (bytes.size() >= 6u &&
        (bytes.compare(0, 6, "GIF87a") == 0 || bytes.compare(0, 6, "GIF89a") == 0)) {
        return ".gif";
    }
    if (bytes.size() >= 2u && bytes[0] == 'B' && bytes[1] == 'M') {
        return ".bmp";
    }
    if (bytes.size() >= 8u && bytes.compare(4, 4, "ftyp") == 0) {
        return ".mp4";
    }
    if (bytes.size() >= 4u &&
        static_cast<unsigned char>(bytes[0]) == 0x1Au &&
        static_cast<unsigned char>(bytes[1]) == 0x45u &&
        static_cast<unsigned char>(bytes[2]) == 0xDFu &&
        static_cast<unsigned char>(bytes[3]) == 0xA3u) {
        return ".webm";
    }
    return fallback_ext;
}

std::string make_output_filename(const std::string& output_dir,
                                 const std::string& prefix,
                                 size_t idx,
                                 const std::string& ext) {
    namespace fs = std::filesystem;
    static std::atomic<uint64_t> seq{1};
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    const uint64_t s = seq.fetch_add(1, std::memory_order_relaxed);
    std::string pfx = prefix.empty() ? "media" : prefix;
    std::string fname = pfx + "_" + std::to_string(now_ms) + "_" +
                        std::to_string(s) + "_" + std::to_string(idx) + ext;
    fs::path dir = output_dir.empty() ? fs::path(".harness/outputs") : fs::path(output_dir);
    return (dir / fname).string();
}

bool write_binary_file(const std::string& path, const std::string& bytes, std::string* err_out = nullptr) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p(path);
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path(), ec);
    }
    std::ofstream ofs(p, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        if (err_out) *err_out = "failed to open output file: " + path;
        return false;
    }
    if (!bytes.empty()) {
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    if (!ofs.good()) {
        if (err_out) *err_out = "failed to write output file: " + path;
        return false;
    }
    return true;
}

HttpResponse curl_request(
    const std::string& method,
    const std::string& url,
    const std::string& body,
    const std::string& content_type,
    const std::string& api_key,
    const std::vector<std::pair<std::string, std::string>>& extra_headers,
    int timeout_ms) {
    HttpResponse resp;
    // H1: Always use resolved system curl binary with "-q" first (ignore profile.binary_path & ~/.curlrc).
    const std::string curl_bin = resolve_system_curl_binary();

    std::string cfg;
    cfg.reserve(256u + body.size());
    cfg += "url = \"" + escape_curl_value(url) + "\"\n";
    cfg += "request = \"" + escape_curl_value(method) + "\"\n";
    cfg += "location\n";
    if (timeout_ms > 0) {
        const int sec = std::max(1, (timeout_ms + 999) / 1000);
        cfg += "max-time = " + std::to_string(sec) + "\n";
    }
    if (!content_type.empty()) {
        cfg += "header = \"Content-Type: " + escape_curl_value(content_type) + "\"\n";
    }
    if (!api_key.empty()) {
        cfg += "header = \"Authorization: Bearer " + escape_curl_value(api_key) + "\"\n";
    }
    for (const auto& [hk, hv] : extra_headers) {
        if (!hk.empty()) {
            cfg += "header = \"" + escape_curl_value(hk + ": " + hv) + "\"\n";
        }
    }
    if (!body.empty() || method == "POST" || method == "PUT") {
        cfg += "data-raw = \"" + escape_curl_value(body) + "\"\n";
    }

    std::vector<std::string> args = {"-q", "-sS", "--fail-with-body", "-K", "-"};
    auto proc = run_process_isolated(curl_bin, args, "", {}, {}, cfg, nullptr,
                                     timeout_ms > 0 ? timeout_ms + 2000 : 60000);
    if (proc.spawn_failed) {
        resp.error = proc.error.empty() ? "failed to spawn curl" : proc.error;
        return resp;
    }
    if (proc.timed_out) {
        resp.error = proc.error.empty() ? "curl request timed out" : proc.error;
        return resp;
    }
    resp.body = std::move(proc.stdout_data);
    if (proc.exit_code != 0) {
        resp.status_code = 500;
        std::string detail = multimodal_detail::trim(proc.stderr_data);
        if (detail.empty()) detail = multimodal_detail::trim(resp.body.substr(0, std::min<size_t>(resp.body.size(), 256u)));
        resp.error = "curl exited with code " + std::to_string(proc.exit_code) +
                     (detail.empty() ? "" : (": " + detail));
        return resp;
    }
    resp.status_code = 200;
    return resp;
}

HttpResponse transport_get(
    const std::string& url,
    const std::string& api_key,
    const std::vector<std::pair<std::string, std::string>>& extra_headers,
    int timeout_ms) {
    if (!is_https_url(url)) {
        return http_get(url, timeout_ms, api_key);
    }
    return curl_request("GET", url, "", "", api_key, extra_headers, timeout_ms);
}

HttpResponse transport_post_json(
    const std::string& url,
    const std::string& json_body,
    const std::string& api_key,
    const std::vector<std::pair<std::string, std::string>>& extra_headers,
    int timeout_ms) {
    if (!is_https_url(url)) {
        return http_post_json(url, json_body, timeout_ms, api_key);
    }
    return curl_request("POST", url, json_body, "application/json", api_key,
                        extra_headers, timeout_ms);
}

bool parse_data_uri(const std::string& uri, std::string& mime_out, std::string& raw_bytes_out) {
    if (!starts_with(uri, "data:")) return false;
    const size_t comma = uri.find(',');
    if (comma == std::string::npos) return false;
    const std::string meta = uri.substr(5u, comma - 5u);
    const std::string payload = uri.substr(comma + 1u);

    const bool is_b64 = (multimodal_detail::to_lower(meta).find(";base64") != std::string::npos);
    if (!is_b64) return false;

    const size_t semi = meta.find(';');
    mime_out = multimodal_detail::trim(semi == std::string::npos ? meta : meta.substr(0, semi));
    return base64_decode(payload, raw_bytes_out);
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

MediaOutputKind infer_model_output_kind(const std::string& model_id) {
    const std::string low = multimodal_detail::to_lower(model_id);
    if (low.empty()) return MediaOutputKind::Text;

    auto has_any = [&](const std::initializer_list<const char*>& needles) {
        for (const char* n : needles) {
            if (low.find(n) != std::string::npos) return true;
        }
        return false;
    };

    if (has_any({
            "veo", "wan2", "wan-2", "kling", "sora", "seedance",
            "minimax/video", "luma", "runway", "cogvideo",
            "hunyuan-video", "mochi", "ltx-video", "hailuo", "vidu"
        })) {
        return MediaOutputKind::Video;
    }

    if (has_any({
            "flux", "sdxl", "stable-diffusion", "imagen", "gpt-image",
            "dall-e", "gemini-2.5-flash-image", "gemini-3-pro-image",
            "nano-banana", "recraft", "ideogram", "seedream",
            "qwen-image", "bria", "black-forest-labs/", "hidream"
        })) {
        return MediaOutputKind::Image;
    }

    if (has_any({
            "whisper", "kokoro", "tts-1", "bark", "orpheus",
            "chatterbox", "f5-tts", "zonos"
        })) {
        return MediaOutputKind::Audio;
    }

    return MediaOutputKind::Text;
}

Json build_openrouter_image_chat_request(const std::string& model,
                                         const std::string& prompt,
                                         const std::string& aspect_ratio) {
    Json req = Json::object();
    req["model"] = model;

    Json mods = Json::array();
    mods.push("image");
    mods.push("text");
    req["modalities"] = std::move(mods);

    Json msgs = Json::array();
    Json u = Json::object();
    u["role"] = "user";
    u["content"] = prompt;
    msgs.push(std::move(u));
    req["messages"] = std::move(msgs);

    if (!aspect_ratio.empty()) {
        Json icfg = Json::object();
        icfg["aspect_ratio"] = aspect_ratio;
        req["image_config"] = std::move(icfg);
    }
    return req;
}

Json build_openai_images_request(const std::string& model,
                                 const std::string& prompt,
                                 const std::string& size,
                                 int n) {
    Json req = Json::object();
    req["model"] = model;
    req["prompt"] = prompt;
    if (!size.empty()) {
        req["size"] = size;
    }
    req["n"] = std::max(1, n);
    req["response_format"] = "b64_json";
    return req;
}

MediaGenerationResult parse_and_save_image_response(const std::string& response_json,
                                                    const std::string& output_dir,
                                                    const std::string& prefix) {
    MediaGenerationResult res;
    res.kind = MediaOutputKind::Image;

    Json root;
    if (!Json::try_parse(response_json, root) || !root.is_object()) {
        res.error = "invalid JSON in image generation response";
        return res;
    }

    if (root.has("error") && !root.get("error").is_null()) {
        const Json& err = root.get("error");
        if (err.is_object() && err.get("message").is_string()) {
            res.error = err.get("message").as_str();
        } else if (err.is_string()) {
            res.error = err.as_str();
        } else {
            res.error = err.dump();
        }
        return res;
    }

    size_t saved_idx = 0;
    auto save_image_payload = [&](const std::string& value, bool is_explicit_b64) {
        if (value.empty()) return;
        std::string raw_bytes;
        std::string ext = ".png";

        if (starts_with(value, "data:")) {
            std::string mime;
            if (!parse_data_uri(value, mime, raw_bytes)) {
                if (res.error.empty()) res.error = "failed to decode image data URI";
                return;
            }
            ext = ext_from_mime(mime, detect_ext_from_magic(raw_bytes, ".png"));
        } else if (!is_explicit_b64 && is_http_or_https_url(value)) {
            HttpResponse dl = transport_get(value, "", {}, 60000);
            if (!dl.error.empty() || dl.status_code < 200 || dl.status_code >= 300 || dl.body.empty()) {
                if (res.error.empty()) {
                    res.error = "failed to download generated image URL: " +
                                (dl.error.empty() ? ("HTTP " + std::to_string(dl.status_code)) : dl.error);
                }
                return;
            }
            raw_bytes = std::move(dl.body);
            const std::string url_mime = detect_media_mime(value);
            ext = !url_mime.empty()
                      ? ext_from_mime(url_mime, ".png")
                      : detect_ext_from_magic(raw_bytes, ".png");
        } else {
            if (!base64_decode(value, raw_bytes)) {
                if (res.error.empty()) res.error = "failed to decode base64 image payload";
                return;
            }
            ext = detect_ext_from_magic(raw_bytes, ".png");
        }

        if (raw_bytes.empty()) return;
        std::string out_path = make_output_filename(output_dir, prefix, saved_idx++, ext);
        std::string write_err;
        if (!write_binary_file(out_path, raw_bytes, &write_err)) {
            if (res.error.empty()) res.error = write_err;
            return;
        }
        res.saved_paths.push_back(std::move(out_path));
    };

    if (root.get("choices").is_array() && !root.get("choices").as_arr().empty()) {
        const Json& choice = root.get("choices").as_arr()[0];
        if (choice.is_object() && choice.get("message").is_object()) {
            const Json& msg = choice.get("message");
            if (msg.get("content").is_string()) {
                res.text_reply = msg.get("content").as_str();
            } else if (msg.get("content").is_array()) {
                for (const auto& part : msg.get("content").as_arr()) {
                    if (!part.is_object()) continue;
                    const std::string ptype = part.get("type").as_str();
                    if (ptype == "text" && part.get("text").is_string()) {
                        if (!res.text_reply.empty()) res.text_reply.push_back('\n');
                        res.text_reply += part.get("text").as_str();
                    } else if (ptype == "image_url" && part.get("image_url").is_object()) {
                        save_image_payload(part.get("image_url").get("url").as_str(), false);
                    }
                }
            }
            if (msg.get("images").is_array()) {
                for (const auto& item : msg.get("images").as_arr()) {
                    if (item.is_string()) {
                        save_image_payload(item.as_str(), false);
                    } else if (item.is_object()) {
                        if (item.get("image_url").is_object() && item.get("image_url").get("url").is_string()) {
                            save_image_payload(item.get("image_url").get("url").as_str(), false);
                        } else if (item.get("image_url").is_string()) {
                            save_image_payload(item.get("image_url").as_str(), false);
                        } else if (item.get("b64_json").is_string()) {
                            save_image_payload(item.get("b64_json").as_str(), true);
                        } else if (item.get("url").is_string()) {
                            save_image_payload(item.get("url").as_str(), false);
                        }
                    }
                }
            }
        }
    }

    if (root.get("data").is_array()) {
        for (const auto& item : root.get("data").as_arr()) {
            if (!item.is_object()) continue;
            if (item.get("b64_json").is_string() && !item.get("b64_json").as_str().empty()) {
                save_image_payload(item.get("b64_json").as_str(), true);
            } else if (item.get("url").is_string() && !item.get("url").as_str().empty()) {
                save_image_payload(item.get("url").as_str(), false);
            }
            if (res.text_reply.empty() && item.get("revised_prompt").is_string()) {
                res.text_reply = item.get("revised_prompt").as_str();
            }
        }
    }

    if (root.get("images").is_array()) {
        for (const auto& item : root.get("images").as_arr()) {
            if (item.is_string()) {
                save_image_payload(item.as_str(), false);
            } else if (item.is_object()) {
                if (item.get("b64_json").is_string()) {
                    save_image_payload(item.get("b64_json").as_str(), true);
                } else if (item.get("url").is_string()) {
                    save_image_payload(item.get("url").as_str(), false);
                }
            }
        }
    }

    if (res.saved_paths.empty() && root.get("image").is_string()) {
        save_image_payload(root.get("image").as_str(), false);
    }

    res.ok = !res.saved_paths.empty();
    if (!res.ok && res.error.empty()) {
        res.error = "no generated images found in provider response";
    }
    return res;
}

MediaGenerationResult generate_image_via_provider(const AccountProfile& profile,
                                                  const std::string& prompt,
                                                  const std::string& output_dir,
                                                  const std::string& size,
                                                  int timeout_ms) {
    MediaGenerationResult res;
    res.kind = MediaOutputKind::Image;

    const std::string api_key = resolve_profile_api_key(profile);
    const std::string model = profile.model;
    const std::string low_ep = multimodal_detail::to_lower(profile.endpoint);
    const bool use_openrouter_chat =
        (profile.kind == ProfileKind::OpenRouter) ||
        (low_ep.find("openrouter") != std::string::npos);

    std::string url;
    std::string req_body;
    std::vector<std::pair<std::string, std::string>> extra_headers;

    auto strip_trailing_slash = [](std::string s) {
        while (!s.empty() && s.back() == '/') s.pop_back();
        return s;
    };

    if (use_openrouter_chat) {
        std::string ep = strip_trailing_slash(profile.endpoint);
        if (ep.empty()) {
            url = kDefaultOpenRouterEndpoint;
        } else if (ends_with(ep, "/chat/completions")) {
            url = ep;
        } else if (ends_with(ep, "/v1") || ends_with(ep, "/api/v1")) {
            url = ep + "/chat/completions";
        } else {
            url = ep + "/v1/chat/completions";
        }
        req_body = build_openrouter_image_chat_request(model, prompt).dump();
        extra_headers.push_back({"HTTP-Referer", "https://github.com/warp-harness"});
        extra_headers.push_back({"X-Title", "mako"});
    } else {
        std::string ep = strip_trailing_slash(profile.endpoint);
        if (profile.kind == ProfileKind::DeepInfra) {
            if (ep.empty()) {
                url = "https://api.deepinfra.com/v1/openai/images/generations";
            } else if (ends_with(ep, "/images/generations")) {
                url = ep;
            } else if (ends_with(ep, "/chat/completions")) {
                url = ep.substr(0, ep.size() - std::strlen("/chat/completions")) + "/images/generations";
            } else if (ends_with(ep, "/v1/openai")) {
                url = ep + "/images/generations";
            } else {
                url = ep + "/v1/openai/images/generations";
            }
        } else {
            if (ep.empty()) {
                res.error = "image generation endpoint is empty";
                return res;
            } else if (ends_with(ep, "/images/generations")) {
                url = ep;
            } else if (ends_with(ep, "/chat/completions")) {
                url = ep.substr(0, ep.size() - std::strlen("/chat/completions")) + "/images/generations";
            } else if (ends_with(ep, "/v1") || ends_with(ep, "/openai")) {
                url = ep + "/images/generations";
            } else {
                url = ep + "/v1/images/generations";
            }
        }
        req_body = build_openai_images_request(model, prompt, size, 1).dump();
    }

    const HttpResponse http = transport_post_json(
        url, req_body, api_key, extra_headers, timeout_ms);
    if (!http.error.empty()) {
        res.error = http.error;
        return res;
    }
    if (http.status_code < 200 || http.status_code >= 300) {
        res.error = "HTTP " + std::to_string(http.status_code) +
                    (http.body.empty() ? "" : (": " + http.body.substr(0, 300u)));
        return res;
    }

    return parse_and_save_image_response(http.body, output_dir, "img");
}

MediaGenerationResult generate_video_via_provider(const AccountProfile& profile,
                                                  const std::string& prompt,
                                                  const std::string& output_dir,
                                                  int poll_timeout_ms,
                                                  int poll_interval_ms) {
    MediaGenerationResult res;
    res.kind = MediaOutputKind::Video;

    const std::string api_key = resolve_profile_api_key(profile);
    const std::string model = profile.model;

    auto strip_trailing_slash = [](std::string s) {
        while (!s.empty() && s.back() == '/') s.pop_back();
        return s;
    };

    auto strip_known_chat_suffix = [&](std::string s) {
        s = strip_trailing_slash(s);
        const char* suffixes[] = {
            "/v1/openai/chat/completions",
            "/v1beta/openai/chat/completions",
            "/v1/chat/completions",
            "/chat/completions",
            "/v1/openai",
            "/v1"
        };
        for (const char* sfx : suffixes) {
            if (ends_with(s, sfx)) {
                s.resize(s.size() - std::strlen(sfx));
                break;
            }
        }
        return strip_trailing_slash(s);
    };

    std::string url;
    std::vector<std::pair<std::string, std::string>> extra_headers;
    std::string ep = strip_trailing_slash(profile.endpoint);

    if (profile.kind == ProfileKind::DeepInfra) {
        if (ep.empty()) {
            url = "https://api.deepinfra.com/v1/inference/" + model;
        } else if (ep.find("/inference/") != std::string::npos ||
                   ep.find("/video") != std::string::npos) {
            url = ep;
        } else {
            url = strip_known_chat_suffix(ep) + "/v1/inference/" + model;
        }
    } else if (profile.kind == ProfileKind::OpenRouter) {
        url = ep.empty() ? std::string(kDefaultOpenRouterEndpoint) : ep;
        extra_headers.push_back({"HTTP-Referer", "https://github.com/warp-harness"});
        extra_headers.push_back({"X-Title", "mako"});
    } else {
        if (ep.empty()) {
            res.error = "video generation endpoint is empty";
            return res;
        }
        if (ep.find("/inference/") != std::string::npos ||
            ep.find("/video") != std::string::npos ||
            ep.find("/generations") != std::string::npos) {
            url = ep;
        } else {
            std::string base = strip_known_chat_suffix(ep);
            url = model.empty() ? (base + "/v1/videos/generations")
                                : (base + "/v1/inference/" + model);
        }
    }

    Json payload = Json::object();
    payload["prompt"] = prompt;
    if (!model.empty()) {
        payload["model"] = model;
    }
    if (ends_with(url, "/chat/completions")) {
        Json msgs = Json::array();
        Json m = Json::object();
        m["role"] = "user";
        m["content"] = prompt;
        msgs.push(std::move(m));
        payload["messages"] = std::move(msgs);
    }

    auto extract_video_ref = [](const Json& obj, std::string& video_ref_out, bool& is_b64_out) -> bool {
        video_ref_out.clear();
        is_b64_out = false;
        if (!obj.is_object()) return false;

        auto inspect_value = [&](const Json& v, bool hint_b64) -> bool {
            if (v.is_string() && !v.as_str().empty()) {
                video_ref_out = v.as_str();
                is_b64_out = hint_b64;
                return true;
            }
            if (v.is_object()) {
                if (v.get("video_url").is_string() && !v.get("video_url").as_str().empty()) {
                    video_ref_out = v.get("video_url").as_str();
                    return true;
                }
                if (v.get("url").is_string() && !v.get("url").as_str().empty()) {
                    video_ref_out = v.get("url").as_str();
                    return true;
                }
                if (v.get("b64_json").is_string() && !v.get("b64_json").as_str().empty()) {
                    video_ref_out = v.get("b64_json").as_str();
                    is_b64_out = true;
                    return true;
                }
            }
            return false;
        };

        if (inspect_value(obj.get("video_url"), false)) return true;
        if (inspect_value(obj.get("video"), false)) return true;
        if (inspect_value(obj.get("b64_json"), true)) return true;

        if (obj.get("videos").is_array() && !obj.get("videos").as_arr().empty()) {
            if (inspect_value(obj.get("videos").as_arr()[0], false)) return true;
        }
        if (obj.get("output").is_object()) {
            const Json& o = obj.get("output");
            if (inspect_value(o.get("video_url"), false)) return true;
            if (inspect_value(o.get("video"), false)) return true;
            if (inspect_value(o.get("url"), false)) return true;
            if (o.get("videos").is_array() && !o.get("videos").as_arr().empty()) {
                if (inspect_value(o.get("videos").as_arr()[0], false)) return true;
            }
        } else if (obj.get("output").is_string() &&
                   (is_http_or_https_url(obj.get("output").as_str()) ||
                    starts_with(obj.get("output").as_str(), "data:"))) {
            video_ref_out = obj.get("output").as_str();
            return true;
        }
        if (obj.get("result").is_object()) {
            const Json& r = obj.get("result");
            if (inspect_value(r.get("video_url"), false)) return true;
            if (inspect_value(r.get("url"), false)) return true;
            if (r.get("videos").is_array() && !r.get("videos").as_arr().empty()) {
                if (inspect_value(r.get("videos").as_arr()[0], false)) return true;
            }
        }
        if (obj.get("data").is_array() && !obj.get("data").as_arr().empty()) {
            if (inspect_value(obj.get("data").as_arr()[0], false)) return true;
        }
        if (obj.get("url").is_string() && !obj.get("url").as_str().empty()) {
            video_ref_out = obj.get("url").as_str();
            return true;
        }
        return false;
    };

    const std::string origin = extract_origin(url);
    auto resolve_maybe_relative_url = [&](const std::string& candidate) -> std::string {
        if (is_http_or_https_url(candidate)) return candidate;
        if (!candidate.empty() && candidate.front() == '/' && !origin.empty()) {
            return origin + candidate;
        }
        return candidate;
    };

    auto save_video_ref = [&](const std::string& vref, bool is_b64) -> bool {
        std::string raw_bytes;
        std::string ext = ".mp4";

        if (starts_with(vref, "data:")) {
            std::string mime;
            if (!parse_data_uri(vref, mime, raw_bytes)) {
                res.error = "failed to decode video data URI";
                return false;
            }
            ext = ext_from_mime(mime, ".mp4");
        } else if (!is_b64 && (is_http_or_https_url(vref) ||
                               (!vref.empty() && vref.front() == '/'))) {
            const std::string dl_url = resolve_maybe_relative_url(vref);
            HttpResponse dl = transport_get(
                dl_url, api_key, extra_headers, std::max(30000, poll_timeout_ms));
            if (!dl.error.empty() || dl.status_code < 200 || dl.status_code >= 300 || dl.body.empty()) {
                res.error = "failed to download generated video: " +
                            (dl.error.empty() ? ("HTTP " + std::to_string(dl.status_code)) : dl.error);
                return false;
            }
            raw_bytes = std::move(dl.body);
            const std::string url_mime = detect_media_mime(dl_url);
            ext = !url_mime.empty()
                      ? ext_from_mime(url_mime, ".mp4")
                      : detect_ext_from_magic(raw_bytes, ".mp4");
        } else {
            if (!base64_decode(vref, raw_bytes)) {
                res.error = "failed to decode base64 video payload";
                return false;
            }
            ext = detect_ext_from_magic(raw_bytes, ".mp4");
        }

        if (raw_bytes.empty()) {
            res.error = "empty video payload";
            return false;
        }

        const std::string out_path = make_output_filename(output_dir, "vid", 0, ext);
        std::string write_err;
        if (!write_binary_file(out_path, raw_bytes, &write_err)) {
            res.error = write_err;
            return false;
        }
        res.saved_paths.push_back(out_path);
        res.ok = true;
        return true;
    };

    const int initial_timeout = std::min(std::max(10000, poll_timeout_ms), 120000);
    const HttpResponse init_http = transport_post_json(
        url, payload.dump(), api_key, extra_headers, initial_timeout);
    if (!init_http.error.empty()) {
        res.error = init_http.error;
        return res;
    }
    if (init_http.status_code < 200 || init_http.status_code >= 300) {
        res.error = "HTTP " + std::to_string(init_http.status_code) +
                    (init_http.body.empty() ? "" : (": " + init_http.body.substr(0, 300u)));
        return res;
    }

    Json init_json;
    if (!Json::try_parse(init_http.body, init_json) || !init_json.is_object()) {
        res.error = "invalid JSON in video generation response";
        return res;
    }

    if (init_json.has("error") && !init_json.get("error").is_null()) {
        const Json& err = init_json.get("error");
        res.error = err.is_object() ? err.get("message").as_str(err.dump()) : err.as_str(err.dump());
        return res;
    }

    if (init_json.get("request_id").is_string())      res.job_id = init_json.get("request_id").as_str();
    else if (init_json.get("job_id").is_string())     res.job_id = init_json.get("job_id").as_str();
    else if (init_json.get("task_id").is_string())    res.job_id = init_json.get("task_id").as_str();
    else if (init_json.get("id").is_string())         res.job_id = init_json.get("id").as_str();

    {
        std::string vref;
        bool is_b64 = false;
        if (extract_video_ref(init_json, vref, is_b64)) {
            save_video_ref(vref, is_b64);
            return res;
        }
    }

    std::string status_url;
    if (init_json.get("status_url").is_string())        status_url = init_json.get("status_url").as_str();
    else if (init_json.get("poll_url").is_string())     status_url = init_json.get("poll_url").as_str();
    else if (init_json.get("response_url").is_string()) status_url = init_json.get("response_url").as_str();

    if (status_url.empty() && !res.job_id.empty() && !origin.empty()) {
        status_url = origin + "/v1/inference/status/" + res.job_id;
    } else {
        status_url = resolve_maybe_relative_url(status_url);
    }

    if (status_url.empty()) {
        res.error = "video generation response returned neither video output nor job polling info";
        return res;
    }

    const int64_t deadline = detail::steady_now_ms() + std::max(1000, poll_timeout_ms);
    const int interval_ms = std::max(10, poll_interval_ms);

    while (detail::steady_now_ms() < deadline) {
        const int64_t rem = deadline - detail::steady_now_ms();
        if (rem <= 0) break;
        const int64_t sleep_for = std::min<int64_t>(interval_ms, rem);
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_for));

        const int req_timeout = static_cast<int>(std::min<int64_t>(15000, std::max<int64_t>(1000, deadline - detail::steady_now_ms())));
        const HttpResponse poll_http = transport_get(
            status_url, api_key, extra_headers, req_timeout);
        if (!poll_http.error.empty()) {
            res.error = "video poll error: " + poll_http.error;
            return res;
        }
        if (poll_http.status_code < 200 || poll_http.status_code >= 300) {
            res.error = "video poll HTTP " + std::to_string(poll_http.status_code) +
                        (poll_http.body.empty() ? "" : (": " + poll_http.body.substr(0, 200u)));
            return res;
        }

        Json pj;
        if (!Json::try_parse(poll_http.body, pj) || !pj.is_object()) {
            continue;
        }

        std::string st;
        if (pj.get("status").is_string())      st = multimodal_detail::to_lower(pj.get("status").as_str());
        else if (pj.get("state").is_string())  st = multimodal_detail::to_lower(pj.get("state").as_str());

        if (st == "failed" || st == "error" || st == "cancelled" || st == "canceled") {
            if (pj.get("error").is_string()) {
                res.error = pj.get("error").as_str();
            } else if (pj.get("error").is_object() && pj.get("error").get("message").is_string()) {
                res.error = pj.get("error").get("message").as_str();
            } else {
                res.error = "video generation job " + res.job_id + " failed (status=" + st + ")";
            }
            return res;
        }

        std::string vref;
        bool is_b64 = false;
        if (extract_video_ref(pj, vref, is_b64)) {
            save_video_ref(vref, is_b64);
            return res;
        }

        if (st == "completed" || st == "succeeded" || st == "done" || st == "success") {
            if (pj.get("response_url").is_string() && !pj.get("response_url").as_str().empty()) {
                const std::string rurl = resolve_maybe_relative_url(pj.get("response_url").as_str());
                HttpResponse rhttp = transport_get(
                    rurl, api_key, extra_headers, req_timeout);
                Json rj;
                if (rhttp.error.empty() && rhttp.status_code >= 200 && rhttp.status_code < 300 &&
                    Json::try_parse(rhttp.body, rj) && extract_video_ref(rj, vref, is_b64)) {
                    save_video_ref(vref, is_b64);
                    return res;
                }
            }
            res.error = "video job completed without video URL or payload";
            return res;
        }
    }

    res.error = "video generation timed out waiting for job " + res.job_id;
    return res;
}

std::string normalize_server_base_url(const std::string& raw_url) {
    std::string s = multimodal_detail::trim(raw_url);
    if (s.empty()) return {};

    if (s.find("://") == std::string::npos) {
        const std::string low = multimodal_detail::to_lower(s);
        const bool looks_cloud_https =
            starts_with(low, "openrouter.ai") ||
            starts_with(low, "api.deepinfra.com") ||
            starts_with(low, "api.openai.com") ||
            starts_with(low, "generativelanguage.googleapis.com");
        s = (looks_cloud_https ? "https://" : "http://") + s;
    }

    while (!s.empty() && s.back() == '/') s.pop_back();

    auto strip_suffix = [&](const std::string& sfx) {
        if (ends_with(s, sfx)) {
            s.resize(s.size() - sfx.size());
            while (!s.empty() && s.back() == '/') s.pop_back();
            return true;
        }
        return false;
    };

    strip_suffix("/chat/completions");
    strip_suffix("/images/generations");
    strip_suffix("/models");
    strip_suffix("/api/tags");
    strip_suffix("/status");

    if (ends_with(s, "/v1") && !ends_with(s, "/api/v1")) {
        s.resize(s.size() - 3u);
        while (!s.empty() && s.back() == '/') s.pop_back();
    }

    return s;
}

std::string server_models_url(const std::string& endpoint_or_base) {
    const std::string base = normalize_server_base_url(endpoint_or_base);
    if (base.empty()) return {};
    if (ends_with(base, "/api/v1") ||
        ends_with(base, "/v1/openai") ||
        ends_with(base, "/v1beta/openai") ||
        ends_with(base, "/openai")) {
        return base + "/models";
    }
    return base + "/v1/models";
}

std::string server_chat_url(const std::string& endpoint_or_base) {
    const std::string base = normalize_server_base_url(endpoint_or_base);
    if (base.empty()) return {};
    if (ends_with(base, "/api/v1") ||
        ends_with(base, "/v1/openai") ||
        ends_with(base, "/v1beta/openai") ||
        ends_with(base, "/openai")) {
        return base + "/chat/completions";
    }
    return base + "/v1/chat/completions";
}

RemoteServerProbe probe_remote_models(const std::string& endpoint_or_base,
                                      const std::string& api_key,
                                      const std::string& profile_id,
                                      const std::string& provider_label,
                                      int timeout_ms) {
    RemoteServerProbe probe;
    const std::string base = normalize_server_base_url(endpoint_or_base);
    if (base.empty()) {
        probe.error = "empty server endpoint";
        return probe;
    }

    probe.models_endpoint = server_models_url(base);
    probe.normalized_chat_endpoint = server_chat_url(base);

    const std::string low_base = multimodal_detail::to_lower(base);
    if (low_base.find("openrouter.ai") != std::string::npos) {
        probe.detected_engine = "openrouter";
    } else if (low_base.find("deepinfra.com") != std::string::npos) {
        probe.detected_engine = "deepinfra";
    } else {
        probe.detected_engine = "openai-compat";
    }

    auto infer_vision_from_id = [](const std::string& id) -> bool {
        const std::string low = multimodal_detail::to_lower(id);
        static const char* kVisionHints[] = {
            "-vl", "_vl", "vision", "pixtral", "llava", "internvl", "minicpm-v",
            "gemini-", "claude-3", "claude-4", "claude-sonnet", "claude-opus",
            "gpt-4o", "gpt-4.1", "gpt-5", "gemma-3", "llama-4", "qwen2.5-vl",
            "qwen3-vl", "kimi-vl", "qvq"
        };
        for (const char* h : kVisionHints) {
            if (low.find(h) != std::string::npos) return true;
        }
        return false;
    };

    auto parse_price_per_tok = [](const Json& jv, double& out_val) -> bool {
        if (jv.is_number()) {
            out_val = jv.as_num(0.0);
            return true;
        }
        if (jv.is_string() && !jv.as_str().empty()) {
            try {
                out_val = std::stod(jv.as_str());
                return true;
            } catch (...) {
                return false;
            }
        }
        return false;
    };

    auto format_pricing_hint = [&](const Json& item) -> std::string {
        if (!item.get("pricing").is_object()) return {};
        const Json& pr = item.get("pricing");
        double p_in = 0.0, p_out = 0.0;
        const bool has_in = parse_price_per_tok(pr.get("prompt"), p_in);
        const bool has_out = parse_price_per_tok(pr.get("completion"), p_out);
        if (!has_in && !has_out) return {};
        if (p_in == 0.0 && p_out == 0.0) return "free";
        char buf[64];
        std::snprintf(buf, sizeof(buf), "$%.2f/$%.2f/M", p_in * 1e6, p_out * 1e6);
        return buf;
    };

    auto extract_ctx = [](const Json& item, const std::string& id) -> uint32_t {
        const char* keys[] = {"context_length", "context_window", "max_model_len", "max_context_length"};
        for (const char* k : keys) {
            if (item.get(k).is_number()) {
                int64_t v = item.get(k).as_int(0);
                if (v > 0) return static_cast<uint32_t>(v);
            }
        }
        if (item.get("top_provider").is_object()) {
            int64_t v = item.get("top_provider").get("context_length").as_int(0);
            if (v > 0) return static_cast<uint32_t>(v);
        }
        if (item.get("meta").is_object()) {
            int64_t v = item.get("meta").get("n_ctx_train").as_int(0);
            if (v > 0) return static_cast<uint32_t>(v);
        }
        return lookup_model_spec(id).context_window;
    };

    auto parse_openai_list = [&](const std::string& body) -> bool {
        Json root;
        if (!Json::try_parse(body, root)) return false;

        const std::vector<Json>* arr = nullptr;
        if (root.is_object()) {
            if (root.get("data").is_array())        arr = &root.get("data").as_arr();
            else if (root.get("models").is_array()) arr = &root.get("models").as_arr();
        } else if (root.is_array()) {
            arr = &root.as_arr();
        }
        if (!arr) return false;

        std::set<std::string> seen;
        for (const auto& item : *arr) {
            if (!item.is_object()) continue;
            std::string id = item.get("id").as_str();
            if (id.empty()) id = item.get("name").as_str();
            if (id.empty()) id = item.get("model").as_str();
            if (id.empty() || !seen.insert(id).second) continue;

            if (probe.detected_engine == "openai-compat") {
                const std::string owned = multimodal_detail::to_lower(item.get("owned_by").as_str());
                if (owned == "vllm" || item.has("max_model_len")) {
                    probe.detected_engine = "vllm";
                } else if (owned.find("llama") != std::string::npos || item.get("meta").is_object()) {
                    probe.detected_engine = "llamacpp";
                } else if (owned == "library") {
                    probe.detected_engine = "ollama";
                }
            }

            DiscoveredRemoteModel m;
            m.id = id;
            m.provider_profile_id = profile_id;
            m.provider_label = provider_label;
            m.context_length = extract_ctx(item, id);
            m.output_kind = infer_model_output_kind(id);
            m.supports_vision = false;
            m.pricing_hint = format_pricing_hint(item);

            bool arch_specified_output = false;
            bool arch_specified_input = false;
            if (item.get("architecture").is_object()) {
                const Json& arch = item.get("architecture");
                if (arch.get("output_modalities").is_array()) {
                    arch_specified_output = true;
                    for (const auto& om : arch.get("output_modalities").as_arr()) {
                        const std::string s = multimodal_detail::to_lower(om.as_str());
                        if (s == "video") {
                            m.output_kind = MediaOutputKind::Video;
                            break;
                        }
                        if (s == "image") {
                            m.output_kind = MediaOutputKind::Image;
                        } else if (s == "audio" && m.output_kind == MediaOutputKind::Text) {
                            m.output_kind = MediaOutputKind::Audio;
                        }
                    }
                }
                if (arch.get("input_modalities").is_array()) {
                    arch_specified_input = true;
                    for (const auto& im : arch.get("input_modalities").as_arr()) {
                        const std::string s = multimodal_detail::to_lower(im.as_str());
                        if (s == "image" || s == "video" || s == "vision") {
                            m.supports_vision = true;
                        }
                    }
                }
                if (arch.get("modality").is_string()) {
                    const std::string mod = multimodal_detail::to_lower(arch.get("modality").as_str());
                    const size_t arrow = mod.find("->");
                    const std::string in_part = (arrow == std::string::npos) ? mod : mod.substr(0, arrow);
                    const std::string out_part = (arrow == std::string::npos) ? "" : mod.substr(arrow + 2u);
                    if (!arch_specified_input) {
                        if (in_part.find("image") != std::string::npos ||
                            in_part.find("video") != std::string::npos ||
                            in_part.find("vision") != std::string::npos ||
                            in_part.find("multimodal") != std::string::npos) {
                            m.supports_vision = true;
                        }
                    }
                    if (!arch_specified_output && !out_part.empty()) {
                        if (out_part.find("video") != std::string::npos) {
                            m.output_kind = MediaOutputKind::Video;
                        } else if (out_part.find("image") != std::string::npos) {
                            m.output_kind = MediaOutputKind::Image;
                        } else if (out_part.find("audio") != std::string::npos) {
                            m.output_kind = MediaOutputKind::Audio;
                        }
                    }
                }
            }

            if (item.get("supports_vision").is_bool()) {
                m.supports_vision = item.get("supports_vision").as_bool();
                arch_specified_input = true;
            } else if (item.get("vision").is_bool()) {
                m.supports_vision = item.get("vision").as_bool();
                arch_specified_input = true;
            }
            if (!arch_specified_input && !m.supports_vision && m.output_kind == MediaOutputKind::Text) {
                m.supports_vision = infer_vision_from_id(id);
            }

            probe.models.push_back(std::move(m));
        }
        return true;
    };

    const HttpResponse http = transport_get(probe.models_endpoint, api_key, {}, timeout_ms);
    bool parsed_primary = false;
    if (http.error.empty() && http.status_code >= 200 && http.status_code < 300) {
        parsed_primary = parse_openai_list(http.body);
    } else {
        probe.error = !http.error.empty()
                          ? http.error
                          : ("HTTP " + std::to_string(http.status_code));
    }

    if (parsed_primary && !probe.models.empty()) {
        probe.ok = true;
        probe.error.clear();
        return probe;
    }

    if (probe.detected_engine != "openrouter" && probe.detected_engine != "deepinfra") {
        const std::string origin = extract_origin(base);
        if (!origin.empty()) {
            const HttpResponse ollama_http = transport_get(origin + "/api/tags", api_key, {}, timeout_ms);
            if (ollama_http.error.empty() && ollama_http.status_code >= 200 && ollama_http.status_code < 300) {
                Json oj;
                if (Json::try_parse(ollama_http.body, oj) && oj.is_object() && oj.get("models").is_array()) {
                    probe.detected_engine = "ollama";
                    probe.models.clear();
                    std::set<std::string> seen;
                    for (const auto& item : oj.get("models").as_arr()) {
                        if (!item.is_object()) continue;
                        std::string id = item.get("name").as_str();
                        if (id.empty()) id = item.get("model").as_str();
                        if (id.empty() || !seen.insert(id).second) continue;

                        DiscoveredRemoteModel m;
                        m.id = id;
                        m.provider_profile_id = profile_id;
                        m.provider_label = provider_label;
                        m.context_length = lookup_model_spec(id).context_window;
                        m.output_kind = infer_model_output_kind(id);
                        m.supports_vision = infer_vision_from_id(id);
                        probe.models.push_back(std::move(m));
                    }
                    probe.ok = true;
                    probe.error.clear();
                    return probe;
                }
            }
        }
    }

    if (parsed_primary) {
        probe.ok = true;
        probe.error.clear();
    } else if (probe.error.empty()) {
        probe.error = "unable to parse /v1/models response";
    }
    return probe;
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
