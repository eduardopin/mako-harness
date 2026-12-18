// Comprehensive unit & integration tests for v2.8 Multimodal, Live Model Discovery &
// Easy Secure User Connections Engine (include/harness/multimodal.hpp).
// Pure C++20, zero external dependencies, local POSIX TCP mock HTTP server.

#include "harness/clipboard_drop.hpp"
#include "harness/json.hpp"
#include "harness/multimodal.hpp"
#include "harness/profiles.hpp"
#include "harness/types.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond)                                                                              \
    do {                                                                                         \
        if (cond) {                                                                              \
            ++g_passed;                                                                          \
        } else {                                                                                 \
            ++g_failed;                                                                          \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " (" << #cond << ")\n";     \
        }                                                                                        \
    } while (0)

struct ScopedTempDir {
    std::filesystem::path dir;

    explicit ScopedTempDir(const std::string& tag = "v28") {
        static std::atomic<uint64_t> seq{0};
        dir = std::filesystem::path("/tmp") /
              ("wh_" + tag + "_" + std::to_string(::getpid()) + "_" + std::to_string(seq.fetch_add(1)));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::string write_bytes(const std::string& rel_name, const std::string& bytes) const {
        std::filesystem::path p = dir / rel_name;
        std::error_code ec;
        if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
        std::ofstream ofs(p, std::ios::out | std::ios::binary | std::ios::trunc);
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        return p.string();
    }

    std::string write_executable(const std::string& rel_name, const std::string& content) const {
        std::string p = write_bytes(rel_name, content);
        ::chmod(p.c_str(), 0755);
        return p;
    }
};

struct ScopedEnvVar {
    std::string name;
    bool        had_old = false;
    std::string old_val;

    ScopedEnvVar(std::string n, const std::string& val) : name(std::move(n)) {
        const char* cur = std::getenv(name.c_str());
        if (cur) {
            had_old = true;
            old_val = cur;
        }
        ::setenv(name.c_str(), val.c_str(), 1);
    }

    ~ScopedEnvVar() {
        if (had_old) {
            ::setenv(name.c_str(), old_val.c_str(), 1);
        } else {
            ::unsetenv(name.c_str());
        }
    }
};

std::string read_all_bytes(const std::string& path) {
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) return {};
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

std::string make_sample_png_bytes() {
    // Minimal valid PNG signature + IHDR stub bytes (contains 0x00 and high bytes > 0x7F)
    const uint8_t raw[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
        0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53,
        0xDE, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E,
        0x44, 0xAE, 0x42, 0x60, 0x82
    };
    return std::string(reinterpret_cast<const char*>(raw), sizeof(raw));
}

std::string make_sample_mp4_bytes() {
    // Minimal ISO BMFF MP4 header ('ftypisom') + payload with NUL & binary bytes
    const uint8_t raw[] = {
        0x00, 0x00, 0x00, 0x18, 'f', 't', 'y', 'p',
        'i', 's', 'o', 'm', 0x00, 0x00, 0x02, 0x00,
        'i', 's', 'o', 'm', 'm', 'p', '4', '1',
        0x00, 0x00, 0x00, 0x08, 'f', 'r', 'e', 'e'
    };
    return std::string(reinterpret_cast<const char*>(raw), sizeof(raw));
}

struct MockHttpRequest {
    std::string method;
    std::string path;
    std::map<std::string, std::string> headers;
    std::string body;
};

struct MockHttpResponse {
    int         status = 200;
    std::string content_type = "application/json";
    std::string body;
};

class LoopbackMockServer {
    int               listen_fd_ = -1;
    uint16_t          port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread       worker_;
    std::function<MockHttpResponse(const MockHttpRequest&)> handler_;

    static bool read_http_request(int fd, MockHttpRequest& req) {
        std::string buf;
        char tmp[4096];
        size_t hdr_end = std::string::npos;

        while (hdr_end == std::string::npos) {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            int prc = ::poll(&pfd, 1, 2000);
            if (prc <= 0) return false;
            ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0) return false;
            buf.append(tmp, static_cast<size_t>(n));
            hdr_end = buf.find("\r\n\r\n");
            if (buf.size() > 2u * 1024u * 1024u) return false;
        }

        const std::string hdr_block = buf.substr(0, hdr_end);
        std::string body = buf.substr(hdr_end + 4u);

        std::istringstream iss(hdr_block);
        std::string req_line;
        if (!std::getline(iss, req_line)) return false;
        if (!req_line.empty() && req_line.back() == '\r') req_line.pop_back();
        {
            std::istringstream ls(req_line);
            ls >> req.method >> req.path;
        }

        size_t content_len = 0;
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string k = wh::multimodal_detail::to_lower(wh::multimodal_detail::trim(line.substr(0, colon)));
            std::string v = wh::multimodal_detail::trim(line.substr(colon + 1u));
            req.headers[k] = v;
            if (k == "content-length") {
                try { content_len = static_cast<size_t>(std::stoull(v)); } catch (...) {}
            }
        }

        while (body.size() < content_len) {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            int prc = ::poll(&pfd, 1, 2000);
            if (prc <= 0) break;
            ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0) break;
            body.append(tmp, static_cast<size_t>(n));
        }
        if (content_len > 0 && body.size() > content_len) {
            body.resize(content_len);
        }
        req.body = std::move(body);
        return true;
    }

    static void send_all(int fd, const std::string& data) {
        size_t off = 0;
        while (off < data.size()) {
#ifdef MSG_NOSIGNAL
            int flags = MSG_NOSIGNAL;
#else
            int flags = 0;
#endif
            ssize_t n = ::send(fd, data.data() + off, data.size() - off, flags);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
    }

public:
    explicit LoopbackMockServer(std::function<MockHttpResponse(const MockHttpRequest&)> handler)
        : handler_(std::move(handler)) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        int opt = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        ::bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
        ::listen(listen_fd_, 16);

        socklen_t len = sizeof(addr);
        ::getsockname(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);

        worker_ = std::thread([this]() {
            while (!stop_.load()) {
                struct pollfd pfd{};
                pfd.fd = listen_fd_;
                pfd.events = POLLIN;
                int prc = ::poll(&pfd, 1, 50);
                if (prc <= 0) continue;
                int cfd = ::accept(listen_fd_, nullptr, nullptr);
                if (cfd < 0) continue;

                MockHttpRequest req;
                if (read_http_request(cfd, req)) {
                    MockHttpResponse resp = handler_ ? handler_(req) : MockHttpResponse{404, "text/plain", "not found"};
                    std::ostringstream oss;
                    oss << "HTTP/1.1 " << resp.status << " "
                        << (resp.status == 200 ? "OK" : (resp.status == 404 ? "Not Found" : "Error")) << "\r\n"
                        << "Content-Type: " << resp.content_type << "\r\n"
                        << "Content-Length: " << resp.body.size() << "\r\n"
                        << "Connection: close\r\n\r\n";
                    std::string wire = oss.str();
                    wire.append(resp.body);
                    send_all(cfd, wire);
                }
                ::close(cfd);
            }
        });
    }

    ~LoopbackMockServer() {
        stop_.store(true);
        if (worker_.joinable()) worker_.join();
        if (listen_fd_ >= 0) ::close(listen_fd_);
    }

    uint16_t port() const { return port_; }
    std::string host_port() const { return "127.0.0.1:" + std::to_string(port_); }
    std::string base_url() const { return "http://127.0.0.1:" + std::to_string(port_); }
};

// ============================================================================
// Test 1: Base64 encode/decode roundtrip & MIME detection
// ============================================================================
void test_base64_and_mime() {
    // Empty
    CHECK(wh::base64_encode(std::string("")) == "");
    CHECK(wh::base64_encode(nullptr, 0) == "");
    {
        std::string dec = "stale";
        CHECK(wh::base64_decode("", dec));
        CHECK(dec.empty());
    }

    // 1, 2, 3 bytes (RFC 4648 test vectors)
    CHECK(wh::base64_encode(std::string("f")) == "Zg==");
    CHECK(wh::base64_encode(std::string("fo")) == "Zm8=");
    CHECK(wh::base64_encode(std::string("foo")) == "Zm9v");
    CHECK(wh::base64_encode(std::string("foobar")) == "Zm9vYmFy");

    for (const std::string& sample : {std::string("f"), std::string("fo"), std::string("foo"),
                                      std::string("foob"), std::string("fooba"), std::string("foobar")}) {
        std::string enc = wh::base64_encode(sample);
        std::string dec;
        CHECK(wh::base64_decode(enc, dec));
        CHECK(dec == sample);
    }

    // Binary PNG header bytes + full 0x00..0xFF byte range
    {
        const std::string png = make_sample_png_bytes();
        const std::string b64 = wh::base64_encode(png);
        CHECK(!b64.empty());
        CHECK(b64.rfind("iVBORw0KGgo", 0) == 0);
        std::string dec;
        CHECK(wh::base64_decode(b64, dec));
        CHECK(dec == png);

        // Whitespace-tolerant decode
        std::string wrapped = b64.substr(0, 8) + "\r\n" + b64.substr(8, 12) + " \n" + b64.substr(20);
        std::string dec2;
        CHECK(wh::base64_decode(wrapped, dec2));
        CHECK(dec2 == png);
    }
    {
        std::string all_bytes(256, '\0');
        for (size_t i = 0; i < 256; ++i) all_bytes[i] = static_cast<char>(i);
        std::string dec;
        CHECK(wh::base64_decode(wh::base64_encode(all_bytes), dec));
        CHECK(dec == all_bytes);
    }

    // Invalid base64 rejection
    {
        std::string dec;
        CHECK(!wh::base64_decode("abc", dec));       // bad length
        CHECK(!wh::base64_decode("@@@@", dec));      // bad chars
        CHECK(!wh::base64_decode("Zg=a", dec));      // bad padding
        CHECK(!wh::base64_decode("Zg==Zg==", dec));  // mid-stream padding
    }

    // MIME detection across all supported formats
    CHECK(wh::detect_media_mime("/tmp/shot.PNG") == "image/png");
    CHECK(wh::detect_media_mime("photo.jpg") == "image/jpeg");
    CHECK(wh::detect_media_mime("photo.JPEG") == "image/jpeg");
    CHECK(wh::detect_media_mime("pic.webp") == "image/webp");
    CHECK(wh::detect_media_mime("anim.gif") == "image/gif");
    CHECK(wh::detect_media_mime("icon.bmp") == "image/bmp");
    CHECK(wh::detect_media_mime("clip.mp4") == "video/mp4");
    CHECK(wh::detect_media_mime("clip.webm") == "video/webm");
    CHECK(wh::detect_media_mime("clip.mov") == "video/quicktime");
    CHECK(wh::detect_media_mime("clip.mkv") == "video/x-matroska");
    CHECK(wh::detect_media_mime("voice.mp3") == "audio/mpeg");
    CHECK(wh::detect_media_mime("voice.wav") == "audio/wav");
    CHECK(wh::detect_media_mime("voice.ogg") == "audio/ogg");
    CHECK(wh::detect_media_mime("voice.m4a") == "audio/mp4");
    CHECK(wh::detect_media_mime("doc.pdf") == "application/pdf");
    CHECK(wh::detect_media_mime("src/main.cpp").empty());

    CHECK(wh::is_image_path("/a/b/c.png"));
    CHECK(!wh::is_image_path("/a/b/c.mp4"));
    CHECK(wh::is_video_path("/a/b/c.mp4"));
    CHECK(!wh::is_video_path("/a/b/c.png"));
}

// ============================================================================
// Test 2: extract_media_refs_from_text & build_multimodal_user_content
// ============================================================================
void test_multimodal_content_builder() {
    ScopedTempDir tmp("mm_content");
    const std::string png_path = tmp.write_bytes("screen.png", make_sample_png_bytes());
    const std::string mp4_path = tmp.write_bytes("demo.mp4", make_sample_mp4_bytes());
    const std::string cpp_path = tmp.write_bytes("main.cpp", "int main() { return 0; }\n");

    // Plain text with no media -> stays plain Json string (backward compatible)
    {
        auto refs = wh::extract_media_refs_from_text("Explain RAII in C++20.");
        CHECK(refs.empty());
        wh::Json content = wh::build_multimodal_user_content("Explain RAII in C++20.", refs);
        CHECK(content.is_string());
        CHECK(content.as_str() == "Explain RAII in C++20.");
    }

    // clipboard_drop.hpp format_attachments_for_prompt integration
    {
        wh::Attachment img_att;
        img_att.kind = wh::AttachmentKind::Image;
        img_att.display_name = "screen.png";
        img_att.path = png_path;
        img_att.mime_type = "image/png";
        img_att.size_bytes = make_sample_png_bytes().size();

        wh::Attachment code_att;
        code_att.kind = wh::AttachmentKind::FileCode;
        code_att.display_name = "main.cpp";
        code_att.path = cpp_path;
        code_att.mime_type = "text/x-c++";
        code_att.text_content = "int main() { return 0; }\n";

        std::string prompt = wh::format_attachments_for_prompt({img_att, code_att}, "What bug is in this screenshot?");
        auto refs = wh::extract_media_refs_from_text(prompt);
        CHECK(refs.size() == 1u);
        if (refs.size() == 1u) {
            CHECK(refs[0].path == png_path);
            CHECK(refs[0].kind == "image");
            CHECK(refs[0].mime == "image/png");
        }

        wh::Json content = wh::build_multimodal_user_content(prompt, refs);
        CHECK(content.is_array());
        CHECK(content.as_arr().size() == 2u);
        if (content.as_arr().size() == 2u) {
            CHECK(content.as_arr()[0].get("type").as_str() == "text");
            CHECK(content.as_arr()[1].get("type").as_str() == "image_url");
            std::string uri = content.as_arr()[1].get("image_url").get("url").as_str();
            CHECK(uri.rfind("data:image/png;base64,iVBORw0KGgo", 0) == 0);
        }
    }

    // Explicit [Video: ...] + [File: <mp4>] + standalone existing path on disk
    {
        std::string prompt = "Analyze this clip " + mp4_path + " and [Image: " + png_path + "]";
        auto refs = wh::extract_media_refs_from_text(prompt);
        CHECK(refs.size() == 2u);

        wh::Json content = wh::build_multimodal_user_content(prompt, refs, true);
        CHECK(content.is_array());
        CHECK(content.as_arr().size() == 3u);
        bool saw_img = false, saw_vid = false;
        for (const auto& part : content.as_arr()) {
            if (part.get("type").as_str() == "image_url") {
                saw_img = part.get("image_url").get("url").as_str().rfind("data:image/png;base64,", 0) == 0;
            } else if (part.get("type").as_str() == "video_url") {
                saw_vid = part.get("video_url").get("url").as_str().rfind("data:video/mp4;base64,", 0) == 0;
            }
        }
        CHECK(saw_img);
        CHECK(saw_vid);

        // When allow_video_url == false, only image_url is emitted
        wh::Json no_vid = wh::build_multimodal_user_content(prompt, refs, false);
        CHECK(no_vid.is_array());
        CHECK(no_vid.as_arr().size() == 2u);
    }

    // max_bytes enforcement
    {
        std::string uri, err;
        CHECK(!wh::file_to_data_uri(png_path, uri, &err, 8u));
        CHECK(!err.empty());
    }
}

// ============================================================================
// Test 3: infer_model_output_kind across image, video, audio & text models
// ============================================================================
void test_model_modality_classification() {
    // Image generation models
    CHECK(wh::infer_model_output_kind("black-forest-labs/FLUX-1-schnell") == wh::MediaOutputKind::Image);
    CHECK(wh::infer_model_output_kind("stabilityai/sdxl-turbo") == wh::MediaOutputKind::Image);
    CHECK(wh::infer_model_output_kind("stabilityai/stable-diffusion-3.5-large") == wh::MediaOutputKind::Image);
    CHECK(wh::infer_model_output_kind("google/gemini-2.5-flash-image-preview") == wh::MediaOutputKind::Image);
    CHECK(wh::infer_model_output_kind("google/gemini-3-pro-image") == wh::MediaOutputKind::Image);
    CHECK(wh::infer_model_output_kind("google/imagen-4") == wh::MediaOutputKind::Image);
    CHECK(wh::infer_model_output_kind("openai/gpt-image-1") == wh::MediaOutputKind::Image);
    CHECK(wh::infer_model_output_kind("openai/dall-e-3") == wh::MediaOutputKind::Image);
    CHECK(wh::infer_model_output_kind("nano-banana-pro") == wh::MediaOutputKind::Image);
    CHECK(wh::infer_model_output_kind("recraft-v3") == wh::MediaOutputKind::Image);
    CHECK(wh::infer_model_output_kind("ideogram-v3") == wh::MediaOutputKind::Image);
    CHECK(wh::infer_model_output_kind("bytedance/seedream-3") == wh::MediaOutputKind::Image);
    CHECK(wh::infer_model_output_kind("Qwen/Qwen-Image") == wh::MediaOutputKind::Image);
    CHECK(wh::infer_model_output_kind("bria/fibo") == wh::MediaOutputKind::Image);

    // Video generation models
    CHECK(wh::infer_model_output_kind("google/veo-3") == wh::MediaOutputKind::Video);
    CHECK(wh::infer_model_output_kind("Wan-AI/Wan2.2-T2V-A14B") == wh::MediaOutputKind::Video);
    CHECK(wh::infer_model_output_kind("wan-2.1-i2v") == wh::MediaOutputKind::Video);
    CHECK(wh::infer_model_output_kind("kuaishou/kling-v2-master") == wh::MediaOutputKind::Video);
    CHECK(wh::infer_model_output_kind("openai/sora-2") == wh::MediaOutputKind::Video);
    CHECK(wh::infer_model_output_kind("bytedance/seedance-1-pro") == wh::MediaOutputKind::Video);
    CHECK(wh::infer_model_output_kind("minimax/video-01") == wh::MediaOutputKind::Video);
    CHECK(wh::infer_model_output_kind("luma/ray-2") == wh::MediaOutputKind::Video);
    CHECK(wh::infer_model_output_kind("runway/gen-4") == wh::MediaOutputKind::Video);
    CHECK(wh::infer_model_output_kind("THUDM/CogVideoX-5B") == wh::MediaOutputKind::Video);
    CHECK(wh::infer_model_output_kind("tencent/hunyuan-video") == wh::MediaOutputKind::Video);
    CHECK(wh::infer_model_output_kind("genmo/mochi-1") == wh::MediaOutputKind::Video);

    // Audio models
    CHECK(wh::infer_model_output_kind("openai/whisper-large-v3-turbo") == wh::MediaOutputKind::Audio);
    CHECK(wh::infer_model_output_kind("hexgrad/Kokoro-82M") == wh::MediaOutputKind::Audio);
    CHECK(wh::infer_model_output_kind("openai/tts-1-hd") == wh::MediaOutputKind::Audio);
    CHECK(wh::infer_model_output_kind("suno/bark") == wh::MediaOutputKind::Audio);

    // Text / code / reasoning models
    CHECK(wh::infer_model_output_kind("deepseek-ai/DeepSeek-V3.2") == wh::MediaOutputKind::Text);
    CHECK(wh::infer_model_output_kind("Qwen/Qwen3-Coder-480B-A35B-Instruct") == wh::MediaOutputKind::Text);
    CHECK(wh::infer_model_output_kind("anthropic/claude-opus-4-6") == wh::MediaOutputKind::Text);
    CHECK(wh::infer_model_output_kind("google/gemini-2.5-pro") == wh::MediaOutputKind::Text);
    CHECK(wh::infer_model_output_kind("meta-llama/Llama-4-Maverick-17B-128E-Instruct") == wh::MediaOutputKind::Text);
}

// ============================================================================
// Test 4: Mock HTTP OpenRouter modalities: ["image","text"] image generation
// ============================================================================
void test_openrouter_image_generation() {
    ScopedTempDir tmp("or_img");
    const std::string png = make_sample_png_bytes();
    const std::string png_data_uri = "data:image/png;base64," + wh::base64_encode(png);

    std::mutex mu;
    std::string seen_path;
    std::string seen_auth;
    std::string seen_body;

    LoopbackMockServer srv([&](const MockHttpRequest& req) -> MockHttpResponse {
        {
            std::lock_guard<std::mutex> lk(mu);
            seen_path = req.path;
            auto it = req.headers.find("authorization");
            seen_auth = (it != req.headers.end()) ? it->second : "";
            seen_body = req.body;
        }
        wh::Json resp = wh::Json::object();
        wh::Json choices = wh::Json::array();
        wh::Json c0 = wh::Json::object();
        wh::Json msg = wh::Json::object();
        msg["role"] = "assistant";
        msg["content"] = "Here is your cyberpunk cat.";
        wh::Json imgs = wh::Json::array();
        wh::Json img0 = wh::Json::object();
        img0["type"] = "image_url";
        wh::Json iurl = wh::Json::object();
        iurl["url"] = png_data_uri;
        img0["image_url"] = std::move(iurl);
        imgs.push(std::move(img0));
        msg["images"] = std::move(imgs);
        c0["message"] = std::move(msg);
        choices.push(std::move(c0));
        resp["choices"] = std::move(choices);
        return {200, "application/json", resp.dump()};
    });

    wh::AccountProfile prof;
    prof.id = "nuvem-openrouter";
    prof.kind = wh::ProfileKind::OpenRouter;
    prof.endpoint = srv.base_url() + "/api/v1/chat/completions";
    prof.model = "google/gemini-2.5-flash-image";
    prof.api_key = "sk-or-test-key-999";

    const std::string out_dir = (tmp.dir / "outputs").string();
    auto res = wh::generate_image_via_provider(prof, "cyberpunk cat in neon rain", out_dir);

    CHECK(res.ok);
    CHECK(res.kind == wh::MediaOutputKind::Image);
    CHECK(res.saved_paths.size() == 1u);
    CHECK(res.text_reply == "Here is your cyberpunk cat.");
    if (!res.saved_paths.empty()) {
        CHECK(std::filesystem::exists(res.saved_paths[0]));
        CHECK(wh::is_image_path(res.saved_paths[0]));
        CHECK(read_all_bytes(res.saved_paths[0]) == png);
    }

    {
        std::lock_guard<std::mutex> lk(mu);
        CHECK(seen_path == "/api/v1/chat/completions");
        CHECK(seen_auth == "Bearer sk-or-test-key-999");
        wh::Json req_j;
        CHECK(wh::Json::try_parse(seen_body, req_j));
        CHECK(req_j.get("model").as_str() == "google/gemini-2.5-flash-image");
        CHECK(req_j.get("modalities").is_array());
        CHECK(req_j.get("modalities").as_arr().size() == 2u);
        if (req_j.get("modalities").as_arr().size() == 2u) {
            CHECK(req_j.get("modalities").as_arr()[0].as_str() == "image");
            CHECK(req_j.get("modalities").as_arr()[1].as_str() == "text");
        }
    }
}

// ============================================================================
// Test 5: Mock HTTP DeepInfra /v1/openai/images/generations b64_json + native images[]
// ============================================================================
void test_deepinfra_image_generation() {
    ScopedTempDir tmp("di_img");
    const std::string png = make_sample_png_bytes();
    const std::string png_b64 = wh::base64_encode(png);

    std::mutex mu;
    std::string seen_path;
    std::string seen_auth;
    std::string seen_body;

    LoopbackMockServer srv([&](const MockHttpRequest& req) -> MockHttpResponse {
        {
            std::lock_guard<std::mutex> lk(mu);
            seen_path = req.path;
            auto it = req.headers.find("authorization");
            seen_auth = (it != req.headers.end()) ? it->second : "";
            seen_body = req.body;
        }
        wh::Json resp = wh::Json::object();
        wh::Json data = wh::Json::array();
        wh::Json d0 = wh::Json::object();
        d0["b64_json"] = png_b64;
        d0["revised_prompt"] = "photorealistic mountain cabin";
        data.push(std::move(d0));
        resp["data"] = std::move(data);
        return {200, "application/json", resp.dump()};
    });

    wh::AccountProfile prof;
    prof.id = "nuvem-deepinfra";
    prof.kind = wh::ProfileKind::DeepInfra;
    prof.endpoint = srv.base_url();
    prof.model = "black-forest-labs/FLUX-1-schnell";
    prof.api_key = "di-secret-token-42";

    const std::string out_dir = (tmp.dir / "outputs").string();
    auto res = wh::generate_image_via_provider(prof, "mountain cabin at sunrise", out_dir, "1024x1024");

    CHECK(res.ok);
    CHECK(res.saved_paths.size() == 1u);
    CHECK(res.text_reply == "photorealistic mountain cabin");
    if (!res.saved_paths.empty()) {
        CHECK(read_all_bytes(res.saved_paths[0]) == png);
    }

    {
        std::lock_guard<std::mutex> lk(mu);
        CHECK(seen_path == "/v1/openai/images/generations");
        CHECK(seen_auth == "Bearer di-secret-token-42");
        wh::Json req_j;
        CHECK(wh::Json::try_parse(seen_body, req_j));
        CHECK(req_j.get("model").as_str() == "black-forest-labs/FLUX-1-schnell");
        CHECK(req_j.get("size").as_str() == "1024x1024");
    }

    // Also verify DeepInfra native inference images[] format parser
    {
        wh::Json native = wh::Json::object();
        wh::Json imgs = wh::Json::array();
        imgs.push(png_b64);
        native["images"] = std::move(imgs);
        auto parsed = wh::parse_and_save_image_response(native.dump(), out_dir, "native");
        CHECK(parsed.ok);
        CHECK(parsed.saved_paths.size() == 1u);
        if (!parsed.saved_paths.empty()) {
            CHECK(read_all_bytes(parsed.saved_paths[0]) == png);
        }
    }
}

// ============================================================================
// Test 6: Mock HTTP async video generation (PENDING -> COMPLETED -> download .mp4)
// ============================================================================
void test_async_video_generation() {
    ScopedTempDir tmp("vid_async");
    const std::string mp4 = make_sample_mp4_bytes();

    std::atomic<int> poll_count{0};
    std::mutex mu;
    std::string post_path;
    bool downloaded_mp4 = false;

    LoopbackMockServer srv([&](const MockHttpRequest& req) -> MockHttpResponse {
        if (req.method == "POST" && req.path == "/v1/inference/Wan-AI/Wan2.2-T2V-A14B") {
            {
                std::lock_guard<std::mutex> lk(mu);
                post_path = req.path;
            }
            wh::Json r = wh::Json::object();
            r["request_id"] = "job-wan-777";
            r["status"] = "PENDING";
            r["status_url"] = "/v1/inference/status/job-wan-777";
            return {200, "application/json", r.dump()};
        }
        if (req.method == "GET" && req.path == "/v1/inference/status/job-wan-777") {
            int n = poll_count.fetch_add(1) + 1;
            wh::Json r = wh::Json::object();
            r["request_id"] = "job-wan-777";
            if (n < 2) {
                r["status"] = "PENDING";
            } else {
                r["status"] = "COMPLETED";
                wh::Json out = wh::Json::object();
                out["video_url"] = "/downloads/wan_clip.mp4";
                r["output"] = std::move(out);
            }
            return {200, "application/json", r.dump()};
        }
        if (req.method == "GET" && req.path == "/downloads/wan_clip.mp4") {
            {
                std::lock_guard<std::mutex> lk(mu);
                downloaded_mp4 = true;
            }
            return {200, "video/mp4", mp4};
        }
        return {404, "text/plain", "not found: " + req.method + " " + req.path};
    });

    wh::AccountProfile prof;
    prof.id = "nuvem-deepinfra";
    prof.kind = wh::ProfileKind::DeepInfra;
    prof.endpoint = srv.base_url() + "/v1/openai/chat/completions";
    prof.model = "Wan-AI/Wan2.2-T2V-A14B";
    prof.api_key = "di-vid-key";

    const std::string out_dir = (tmp.dir / "videos").string();
    auto res = wh::generate_video_via_provider(prof, "drone shot over misty fjords", out_dir, 5000, 30);

    CHECK(res.ok);
    CHECK(res.kind == wh::MediaOutputKind::Video);
    CHECK(res.job_id == "job-wan-777");
    CHECK(poll_count.load() >= 2);
    CHECK(res.saved_paths.size() == 1u);
    if (!res.saved_paths.empty()) {
        CHECK(wh::is_video_path(res.saved_paths[0]));
        CHECK(read_all_bytes(res.saved_paths[0]) == mp4);
    }
    {
        std::lock_guard<std::mutex> lk(mu);
        CHECK(post_path == "/v1/inference/Wan-AI/Wan2.2-T2V-A14B");
        CHECK(downloaded_mp4);
    }
}

// ============================================================================
// Test 7: Live Model Discovery (DGX Spark /v1/models + URL normalization + Ollama fallback)
// ============================================================================
void test_live_model_discovery() {
    // URL normalization across user-friendly inputs
    CHECK(wh::normalize_server_base_url("dgx-spark:8000") == "http://dgx-spark:8000");
    CHECK(wh::normalize_server_base_url("192.168.1.50:8000") == "http://192.168.1.50:8000");
    CHECK(wh::normalize_server_base_url("http://spark.tail.ts.net:8000/") == "http://spark.tail.ts.net:8000");
    CHECK(wh::normalize_server_base_url("http://spark:8000/v1") == "http://spark:8000");
    CHECK(wh::normalize_server_base_url("http://spark:8000/v1/chat/completions") == "http://spark:8000");
    CHECK(wh::normalize_server_base_url("https://openrouter.ai/api/v1") == "https://openrouter.ai/api/v1");
    CHECK(wh::server_models_url("dgx-spark:8000") == "http://dgx-spark:8000/v1/models");
    CHECK(wh::server_chat_url("dgx-spark:8000") == "http://dgx-spark:8000/v1/chat/completions");
    CHECK(wh::server_models_url("https://openrouter.ai/api/v1") == "https://openrouter.ai/api/v1/models");
    CHECK(wh::server_chat_url("https://openrouter.ai/api/v1") == "https://openrouter.ai/api/v1/chat/completions");

    // Mock DGX Spark vLLM server with text, vision, image-gen, video-gen models
    LoopbackMockServer spark_srv([](const MockHttpRequest& req) -> MockHttpResponse {
        if (req.method == "GET" && req.path == "/v1/models") {
            const std::string body = R"({
                "object": "list",
                "data": [
                    {
                        "id": "Qwen/Qwen2.5-VL-72B-Instruct",
                        "owned_by": "vllm",
                        "max_model_len": 131072,
                        "architecture": {
                            "modality": "text+image->text",
                            "input_modalities": ["text", "image"],
                            "output_modalities": ["text"]
                        },
                        "pricing": { "prompt": "0", "completion": "0" }
                    },
                    {
                        "id": "black-forest-labs/FLUX-1-dev",
                        "owned_by": "vllm",
                        "context_length": 4096,
                        "architecture": {
                            "modality": "text->image",
                            "output_modalities": ["image"]
                        }
                    },
                    {
                        "id": "Wan-AI/Wan2.2-T2V-A14B",
                        "owned_by": "vllm",
                        "context_length": 4096,
                        "architecture": {
                            "modality": "text->video",
                            "output_modalities": ["video"]
                        }
                    },
                    {
                        "id": "deepseek-ai/DeepSeek-V3.2",
                        "owned_by": "vllm",
                        "context_length": 163840,
                        "pricing": { "prompt": "0.00000028", "completion": "0.00000042" }
                    }
                ]
            })";
            return {200, "application/json", body};
        }
        return {404, "text/plain", "not found"};
    });

    // Pass bare "127.0.0.1:<port>" without scheme!
    auto probe = wh::probe_remote_models(spark_srv.host_port(), "", "dgx-spark", "DGX Spark", 3000);
    CHECK(probe.ok);
    CHECK(probe.normalized_chat_endpoint == spark_srv.base_url() + "/v1/chat/completions");
    CHECK(probe.models_endpoint == spark_srv.base_url() + "/v1/models");
    CHECK(probe.detected_engine == "vllm");
    CHECK(probe.models.size() == 4u);

    if (probe.models.size() == 4u) {
        CHECK(probe.models[0].id == "Qwen/Qwen2.5-VL-72B-Instruct");
        CHECK(probe.models[0].provider_profile_id == "dgx-spark");
        CHECK(probe.models[0].provider_label == "DGX Spark");
        CHECK(probe.models[0].context_length == 131072u);
        CHECK(probe.models[0].output_kind == wh::MediaOutputKind::Text);
        CHECK(probe.models[0].supports_vision);
        CHECK(probe.models[0].pricing_hint == "free");

        CHECK(probe.models[1].id == "black-forest-labs/FLUX-1-dev");
        CHECK(probe.models[1].output_kind == wh::MediaOutputKind::Image);

        CHECK(probe.models[2].id == "Wan-AI/Wan2.2-T2V-A14B");
        CHECK(probe.models[2].output_kind == wh::MediaOutputKind::Video);

        CHECK(probe.models[3].id == "deepseek-ai/DeepSeek-V3.2");
        CHECK(probe.models[3].output_kind == wh::MediaOutputKind::Text);
        CHECK(!probe.models[3].supports_vision);
        CHECK(probe.models[3].pricing_hint == "$0.28/$0.42/M");
    }

    // Ollama /api/tags fallback when /v1/models returns empty
    LoopbackMockServer ollama_srv([](const MockHttpRequest& req) -> MockHttpResponse {
        if (req.path == "/v1/models") {
            return {200, "application/json", R"({"object":"list","data":[]})"};
        }
        if (req.path == "/api/tags") {
            return {200, "application/json",
                    R"({"models":[{"name":"qwen3:14b"},{"name":"gemma3:27b"}]})"};
        }
        return {404, "text/plain", "not found"};
    });

    auto oprobe = wh::probe_remote_models(ollama_srv.host_port(), "", "local-ollama", "Ollama", 3000);
    CHECK(oprobe.ok);
    CHECK(oprobe.detected_engine == "ollama");
    CHECK(oprobe.models.size() == 2u);
    if (oprobe.models.size() == 2u) {
        CHECK(oprobe.models[0].id == "qwen3:14b");
        CHECK(oprobe.models[1].id == "gemma3:27b");
    }
}

// ============================================================================
// Test 8: Secure User Connections Persistence (~/.config/cg-har/connections.toml, 0600)
// ============================================================================
void test_secure_user_connections_persistence() {
    ScopedTempDir tmp("conn_toml");
    const std::string conn_file = (tmp.dir / "cfg" / "connections.toml").string();
    ScopedEnvVar env_guard("CG_HAR_CONNECTIONS_FILE", conn_file);

    CHECK(wh::user_connections_path() == conn_file);

    wh::AccountProfile spark;
    spark.id = "dgx-spark";
    spark.label = "DGX Spark GB10";
    spark.category = "Local";
    spark.kind = wh::ProfileKind::OpenAICompat;
    spark.endpoint = "http://dgx-spark:8000/v1/chat/completions";
    spark.model = "Qwen/Qwen3-Coder-480B-A35B-Instruct";
    spark.ctx_hard_limit = 262144;
    spark.ctx_effective_limit = 98304;
    spark.env_overrides["CUDA_VISIBLE_DEVICES"] = "0";

    CHECK(wh::save_user_connection_profile(spark));

    // Verify POSIX 0600 file permissions immediately after save
    {
        struct stat st{};
        CHECK(::stat(conn_file.c_str(), &st) == 0);
        CHECK((st.st_mode & 0777) == 0600);
    }

    // Save OpenRouter API key via convenience wrapper (includes special chars to test escaping)
    CHECK(wh::save_profile_api_key(
        "nuvem-openrouter",
        wh::ProfileKind::OpenRouter,
        "OpenRouter Cloud",
        "https://openrouter.ai/api/v1/chat/completions",
        "google/gemini-2.5-flash-image",
        "sk-or-v1-secret-\"quoted\"\\key#123"));

    // Verify 0600 preserved after second upsert
    {
        struct stat st{};
        CHECK(::stat(conn_file.c_str(), &st) == 0);
        CHECK((st.st_mode & 0777) == 0600);
    }

    // Upsert existing profile to update model without duplicating entries
    spark.model = "deepseek-ai/DeepSeek-V3.2";
    CHECK(wh::save_user_connection_profile(spark));

    auto loaded = wh::load_user_connection_profiles();
    CHECK(loaded.size() == 2u);
    if (loaded.size() == 2u) {
        CHECK(loaded[0].id == "dgx-spark");
        CHECK(loaded[0].label == "DGX Spark GB10");
        CHECK(loaded[0].category == "Local");
        CHECK(loaded[0].kind == wh::ProfileKind::OpenAICompat);
        CHECK(loaded[0].endpoint == "http://dgx-spark:8000/v1/chat/completions");
        CHECK(loaded[0].model == "deepseek-ai/DeepSeek-V3.2");
        CHECK(loaded[0].ctx_hard_limit == 262144u);
        CHECK(loaded[0].ctx_effective_limit == 98304u);
        CHECK(loaded[0].env_overrides["CUDA_VISIBLE_DEVICES"] == "0");

        CHECK(loaded[1].id == "nuvem-openrouter");
        CHECK(loaded[1].label == "OpenRouter Cloud");
        CHECK(loaded[1].category == "Nuvem");
        CHECK(loaded[1].kind == wh::ProfileKind::OpenRouter);
        CHECK(loaded[1].model == "google/gemini-2.5-flash-image");
        CHECK(loaded[1].api_key == "sk-or-v1-secret-\"quoted\"\\key#123");
    }

    // Verify HTTPS curl -q -K - secret hygiene (API key passed via stdin, NEVER argv; binary_path ignored!)
    {
        const std::string argv_log = (tmp.dir / "curl_argv.txt").string();
        const std::string stdin_log = (tmp.dir / "curl_stdin.txt").string();
        const std::string fake_png_b64 = wh::base64_encode(make_sample_png_bytes());

        std::ostringstream script;
        script << "#!/bin/sh\n"
               << "printf '%s\\n' \"$@\" > \"" << argv_log << "\"\n"
               << "cat > \"" << stdin_log << "\"\n"
               << "printf '{\"data\":[{\"b64_json\":\"" << fake_png_b64 << "\"}]}'\n";
        (void)tmp.write_executable("curl", script.str());

        const char* orig_path = std::getenv("PATH");
        const std::string saved_path = orig_path ? orig_path : "";
        const bool had_path = (orig_path != nullptr);
        ::setenv("PATH", (tmp.dir.string() + ":" + (orig_path ? orig_path : "/usr/bin:/bin")).c_str(), 1);

        wh::AccountProfile https_prof;
        https_prof.id = "https-test";
        https_prof.kind = wh::ProfileKind::DeepInfra;
        https_prof.endpoint = "https://api.deepinfra.com/v1/openai/images/generations";
        https_prof.model = "black-forest-labs/FLUX-1-schnell";
        https_prof.api_key = "SUPER_SECRET_KEY_NEVER_IN_ARGV";
        https_prof.binary_path = "/bin/false"; // H1: MUST be ignored!

        auto res = wh::generate_image_via_provider(https_prof, "a glowing nebula", (tmp.dir / "https_out").string());

        if (had_path) ::setenv("PATH", saved_path.c_str(), 1);
        else ::unsetenv("PATH");

        CHECK(res.ok);
        CHECK(res.saved_paths.size() == 1u);

        const std::string argv_txt = read_all_bytes(argv_log);
        const std::string stdin_txt = read_all_bytes(stdin_log);
        CHECK(argv_txt.rfind("-q\n", 0) == 0); // H1: -q MUST be first arg!
        CHECK(argv_txt.find("SUPER_SECRET_KEY_NEVER_IN_ARGV") == std::string::npos);
        CHECK(argv_txt.find("-K") != std::string::npos);
        CHECK(stdin_txt.find("Authorization: Bearer SUPER_SECRET_KEY_NEVER_IN_ARGV") != std::string::npos);
    }
}

} // namespace

int main() {
    test_base64_and_mime();
    test_multimodal_content_builder();
    test_model_modality_classification();
    test_openrouter_image_generation();
    test_deepinfra_image_generation();
    test_async_video_generation();
    test_live_model_discovery();
    test_secure_user_connections_persistence();

    std::cout << "test_v28_multimodal: " << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
