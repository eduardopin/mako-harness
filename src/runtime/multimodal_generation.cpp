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

namespace wh {

namespace {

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
    if (!uri.starts_with("data:")) return false;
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

} // namespace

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

        if (value.starts_with("data:")) {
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
                    obj.get("output").as_str().starts_with("data:"))) {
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

        if (vref.starts_with("data:")) {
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
            low.starts_with("openrouter.ai") ||
            low.starts_with("api.deepinfra.com") ||
            low.starts_with("api.openai.com") ||
            low.starts_with("generativelanguage.googleapis.com");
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

} // namespace wh
