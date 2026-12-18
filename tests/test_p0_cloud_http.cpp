// Sprint P0 Group B — Cloud HTTP Reliability, Error Exposure, Backoff/Retry-After,
// Google Gemini 3.5+ Multi-Turn (thoughtSignature + grouped Role::Tool), & types.hpp defaults.

#include "harness/cli_providers.hpp"
#include "harness/http_client.hpp"
#include "harness/json.hpp"
#include "harness/protocols.hpp"
#include "harness/provider.hpp"
#include "harness/types.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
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

#define CHECK(cond)                                                                                   \
    do {                                                                                              \
        if (cond) {                                                                                   \
            ++g_passed;                                                                               \
        } else {                                                                                      \
            ++g_failed;                                                                               \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " (" << #cond << ")\n";          \
        }                                                                                             \
    } while (0)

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

struct ScopedTempDir {
    std::filesystem::path dir;

    explicit ScopedTempDir(const std::string& tag) {
        static std::atomic<uint64_t> seq{0};
        dir = std::filesystem::path("/tmp") /
              ("mako_p0_cloud_" + tag + "_" + std::to_string(::getpid()) + "_" +
               std::to_string(seq.fetch_add(1)));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::string write_file(const std::string& name, const std::string& content, bool executable = false) const {
        std::filesystem::path p = dir / name;
        {
            std::ofstream out(p);
            out << content;
        }
        if (executable) ::chmod(p.c_str(), 0755);
        return p.string();
    }
};

std::string chunk_encode(const std::string& s) {
    char hdr[32];
    std::snprintf(hdr, sizeof(hdr), "%zx\r\n", s.size());
    return std::string(hdr) + s + "\r\n";
}

struct CapturedRequest {
    std::string                        method;
    std::string                        path;
    std::map<std::string, std::string> headers_lower;
    std::string                        body;
};

class EphemeralHttpServer {
public:
    using Handler = std::function<void(const CapturedRequest& req, int cfd, int req_index)>;

private:
    int                          listen_fd_ = -1;
    uint16_t                     port_      = 0;
    std::atomic<bool>            stop_{false};
    std::thread                  worker_;
    Handler                      handler_;
    mutable std::mutex           mu_;
    std::vector<CapturedRequest> captured_;

    static bool read_request(int fd, CapturedRequest& out) {
        std::string raw;
        char buf[4096];
        size_t hdr_end = std::string::npos;
        while (hdr_end == std::string::npos) {
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) return false;
            raw.append(buf, static_cast<size_t>(n));
            hdr_end = raw.find("\r\n\r\n");
        }
        std::string hdrs = raw.substr(0, hdr_end);
        out.body = raw.substr(hdr_end + 4);

        size_t first_crlf = hdrs.find("\r\n");
        std::string req_line = (first_crlf == std::string::npos) ? hdrs : hdrs.substr(0, first_crlf);
        auto sp1 = req_line.find(' ');
        if (sp1 == std::string::npos) return false;
        out.method = req_line.substr(0, sp1);
        auto sp2 = req_line.find(' ', sp1 + 1);
        if (sp2 == std::string::npos) return false;
        out.path = req_line.substr(sp1 + 1, sp2 - sp1 - 1);

        size_t content_len = 0;
        std::istringstream iss(first_crlf == std::string::npos ? "" : hdrs.substr(first_crlf + 2));
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string k = line.substr(0, colon);
            for (char& c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            std::string v = line.substr(colon + 1);
            size_t a = 0;
            while (a < v.size() && (v[a] == ' ' || v[a] == '\t')) ++a;
            v = v.substr(a);
            out.headers_lower[k] = v;
            if (k == "content-length") {
                try { content_len = static_cast<size_t>(std::stoull(v)); } catch (...) {}
            }
        }
        while (out.body.size() < content_len) {
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            out.body.append(buf, static_cast<size_t>(n));
        }
        return true;
    }

public:
    static void send_all(int fd, const std::string& s) {
        size_t off = 0;
        while (off < s.size()) {
#ifdef MSG_NOSIGNAL
            int flags = MSG_NOSIGNAL;
#else
            int flags = 0;
#endif
            ssize_t n = ::send(fd, s.data() + off, s.size() - off, flags);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
    }

    static void send_response(int fd, int status, const std::string& reason,
                              const std::string& content_type, const std::string& body,
                              const std::vector<std::pair<std::string, std::string>>& extra_hdrs = {}) {
        std::string resp = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
        resp += "Content-Type: " + content_type + "\r\n";
        for (const auto& [k, v] : extra_hdrs) {
            resp += k + ": " + v + "\r\n";
        }
        resp += "Content-Length: " + std::to_string(body.size()) + "\r\n";
        resp += "Connection: close\r\n\r\n" + body;
        send_all(fd, resp);
    }

    static void send_chunked_error(int fd, int status, const std::string& reason,
                                   const std::string& body) {
        std::string hdr =
            "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n"
            "Content-Type: application/json\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Connection: close\r\n\r\n";
        send_all(fd, hdr);
        send_all(fd, chunk_encode(body));
        send_all(fd, "0\r\n\r\n");
    }

    static void send_sse(int fd, const std::vector<std::string>& chunks) {
        std::string hdr =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Connection: close\r\n\r\n";
        send_all(fd, hdr);
        for (const auto& c : chunks) send_all(fd, chunk_encode(c));
        send_all(fd, "0\r\n\r\n");
    }

    explicit EphemeralHttpServer(Handler h) : handler_(std::move(h)) {}
    ~EphemeralHttpServer() { stop(); }

    bool start() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd_ < 0) return false;
        int opt = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port        = 0;
        if (::bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        socklen_t len = sizeof(addr);
        if (::getsockname(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), &len) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        port_ = ntohs(addr.sin_port);
        if (::listen(listen_fd_, 16) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }

        worker_ = std::thread([this]() {
            int req_idx = 0;
            while (!stop_.load()) {
                struct pollfd pfd{listen_fd_, POLLIN, 0};
                int rc = ::poll(&pfd, 1, 30);
                if (rc <= 0) continue;
                int cfd = ::accept(listen_fd_, nullptr, nullptr);
                if (cfd < 0) continue;
                CapturedRequest req;
                if (read_request(cfd, req)) {
                    int my_idx = req_idx++;
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        captured_.push_back(req);
                    }
                    if (handler_) handler_(req, cfd, my_idx);
                }
                ::close(cfd);
            }
        });
        return true;
    }

    void stop() {
        stop_.store(true);
        if (worker_.joinable()) worker_.join();
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
    }

    std::string base_url() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

    std::vector<CapturedRequest> captured() const {
        std::lock_guard<std::mutex> lk(mu_);
        return captured_;
    }
};

// =============================================================================
// 1. types.hpp defaults & max_output_tokens propagation across all providers
// =============================================================================
void test_types_defaults_and_max_output_tokens() {
    std::cout << "[TEST] 1. types.hpp defaults & max_output_tokens propagation...\n";

    wh::HarnessConfig cfg;
    CHECK(cfg.max_output_tokens == 8192u);
    CHECK(cfg.max_tool_rounds == 32);
    CHECK(cfg.auto_approve == false);
    CHECK(cfg.ctx_hard_limit_explicit == false);
    CHECK(cfg.max_output_tokens_explicit == false);
    CHECK(cfg.resume_session_id.empty());

    wh::ToolCall tc{"c1", "read_file", "{\"path\":\"a.cpp\"}"};
    CHECK(tc.thought_signature.empty());
    tc.thought_signature = "sig_test_1";
    CHECK(tc.thought_signature == "sig_test_1");

    wh::Message u;
    u.role = wh::Role::User;
    u.content = "Hello";

    // Default 8192 respected (no artificial 2048 ceiling)
    {
        wh::Json g = wh::GoogleVertexGeminiNativeProvider::build_generate_content_request_json({u}, {}, cfg);
        CHECK(g.get("generationConfig").get("maxOutputTokens").as_int(0) == 8192);

        wh::Json a = wh::AnthropicNativeProvider::build_messages_request_json({u}, {}, cfg, true);
        CHECK(a.get("max_tokens").as_int(0) == 8192);

        wh::Json o = wh::OpenAIResponsesNativeProvider::build_responses_request_json({u}, {}, cfg, true, false);
        CHECK(o.get("max_output_tokens").as_int(0) == 8192);
    }

    // Explicit higher max_output_tokens (e.g. 16384) respected everywhere
    {
        wh::HarnessConfig big_cfg = cfg;
        big_cfg.max_output_tokens = 16384;
        wh::Json g = wh::GoogleVertexGeminiNativeProvider::build_generate_content_request_json({u}, {}, big_cfg);
        CHECK(g.get("generationConfig").get("maxOutputTokens").as_int(0) == 16384);

        wh::Json a = wh::AnthropicNativeProvider::build_messages_request_json({u}, {}, big_cfg, true);
        CHECK(a.get("max_tokens").as_int(0) == 16384);

        wh::Json o = wh::OpenAIResponsesNativeProvider::build_responses_request_json({u}, {}, big_cfg, true, false);
        CHECK(o.get("max_output_tokens").as_int(0) == 16384);
    }

    // Zero fallback also defaults to 8192 (never 2048)
    {
        wh::HarnessConfig zero_cfg = cfg;
        zero_cfg.max_output_tokens = 0;
        wh::Json g = wh::GoogleVertexGeminiNativeProvider::build_generate_content_request_json({u}, {}, zero_cfg);
        CHECK(g.get("generationConfig").get("maxOutputTokens").as_int(0) == 8192);
        wh::Json a = wh::AnthropicNativeProvider::build_messages_request_json({u}, {}, zero_cfg, true);
        CHECK(a.get("max_tokens").as_int(0) == 8192);
        wh::Json o = wh::OpenAIResponsesNativeProvider::build_responses_request_json({u}, {}, zero_cfg, true, false);
        CHECK(o.get("max_output_tokens").as_int(0) == 8192);
    }
}

// =============================================================================
// 2. Google Gemini 3.5+ Multi-Turn: thoughtSignature + grouped Role::Tool
// =============================================================================
void test_gemini_35_multiturn_thought_signature_and_grouped_tools() {
    std::cout << "[TEST] 2. Google Gemini 3.5+ multi-turn (thoughtSignature preservation + grouped Role::Tool)...\n";

    EphemeralHttpServer srv([](const CapturedRequest& /*req*/, int cfd, int req_idx) {
        if (req_idx == 0) {
            // Turn 1: SSE response with 2 parallel functionCalls; first carries thoughtSignature
            EphemeralHttpServer::send_sse(cfd, {
                "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":["
                "{\"text\":\"Planning parallel reads\",\"thought\":true},"
                "{\"functionCall\":{\"name\":\"read_file\",\"args\":{\"path\":\"a.cpp\"}},\"thoughtSignature\":\"sig_abc_123_xyz\"},"
                "{\"functionCall\":{\"name\":\"grep\",\"args\":{\"pattern\":\"thoughtSignature\"}}}"
                "]},\"finishReason\":\"STOP\"}]}\n\n"
            });
            return;
        }
        if (req_idx == 1) {
            // Turn 2: Final answer after tool execution
            EphemeralHttpServer::send_sse(cfd, {
                "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":["
                "{\"text\":\"Both files inspected cleanly!\"}"
                "]},\"finishReason\":\"STOP\"}]}\n\n"
            });
            return;
        }
        // Turn 3 (sibling thought part carrying snake_case thought_signature fallback)
        EphemeralHttpServer::send_sse(cfd, {
            "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":["
            "{\"text\":\"Deep thinking...\",\"thought\":true,\"thought_signature\":\"sig_sibling_snake_999\"}"
            "]}}]}\n\n",
            "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":["
            "{\"functionCall\":{\"name\":\"list_dir\",\"args\":{\"path\":\".\"}}}"
            "]},\"finishReason\":\"STOP\"}]}\n\n"
        });
    });
    CHECK(srv.start());

    ScopedEnvVar env_key("GEMINI_API_KEY", "AIzaTestGemini35Key");
    wh::AccountProfile prof;
    prof.id          = "gemini-35-test";
    prof.kind        = wh::ProfileKind::GoogleAIStudio;
    prof.model       = "gemini-3.5-pro";
    prof.endpoint    = srv.base_url();
    prof.api_key_env = "GEMINI_API_KEY";

    wh::GoogleVertexGeminiNativeProvider prov(prof, wh::GoogleAuthMode::GeminiApiKey);
    wh::HarnessConfig cfg;
    cfg.model_name = "gemini-3.5-pro";

    wh::Message sys;
    sys.role = wh::Role::System;
    sys.content = "You are a coding agent.";
    wh::Message u1;
    u1.role = wh::Role::User;
    u1.content = "Inspect a.cpp and grep thoughtSignature in parallel.";

    // Turn 1: Capture parallel tool calls & thoughtSignature
    std::vector<wh::ToolCall> turn1_calls;
    std::string turn1_reasoning, turn1_finish, err;
    bool ok1 = prov.stream_chat(
        {sys, u1}, {}, cfg,
        [&](const wh::ProviderChunk& c) {
            turn1_reasoning += c.reasoning_delta;
            for (const auto& tc : c.tool_calls) turn1_calls.push_back(tc);
            if (!c.finish_reason.empty()) turn1_finish = c.finish_reason;
        },
        err);

    CHECK(ok1);
    CHECK(err.empty());
    CHECK(turn1_reasoning == "Planning parallel reads");
    CHECK(turn1_finish == "tool_calls");
    CHECK(turn1_calls.size() == 2u);
    if (turn1_calls.size() == 2u) {
        CHECK(turn1_calls[0].name == "read_file");
        CHECK(turn1_calls[0].thought_signature == "sig_abc_123_xyz");
        CHECK(turn1_calls[1].name == "grep");
        CHECK(turn1_calls[1].thought_signature.empty());
    }

    // Turn 2: Send Assistant(turn1_calls) + 2 consecutive Role::Tool results!
    wh::Message a1;
    a1.role = wh::Role::Assistant;
    a1.tool_calls = turn1_calls;

    wh::Message tr1;
    tr1.role = wh::Role::Tool;
    tr1.tool_call_id = turn1_calls.size() > 0 ? turn1_calls[0].id : "gemini_call_1";
    tr1.tool_name = "read_file";
    tr1.content = "int main() { return 0; }";

    wh::Message tr2;
    tr2.role = wh::Role::Tool;
    tr2.tool_call_id = turn1_calls.size() > 1 ? turn1_calls[1].id : "gemini_call_2";
    tr2.tool_name = ""; // verify fallback lookup from call_id -> "grep"
    tr2.content = "cli_providers_cloud.cpp:1700: thoughtSignature";

    std::string turn2_text;
    bool ok2 = prov.stream_chat(
        {sys, u1, a1, tr1, tr2}, {}, cfg,
        [&](const wh::ProviderChunk& c) { turn2_text += c.content_delta; },
        err);

    CHECK(ok2);
    CHECK(err.empty());
    CHECK(turn2_text == "Both files inspected cleanly!");

    // Turn 3: Sibling thought part across chunks with snake_case thought_signature
    std::vector<wh::ToolCall> turn3_calls;
    bool ok3 = prov.stream_chat(
        {sys, u1}, {}, cfg,
        [&](const wh::ProviderChunk& c) {
            for (const auto& tc : c.tool_calls) turn3_calls.push_back(tc);
        },
        err);
    CHECK(ok3);
    CHECK(turn3_calls.size() == 1u);
    if (turn3_calls.size() == 1u) {
        CHECK(turn3_calls[0].name == "list_dir");
        CHECK(turn3_calls[0].thought_signature == "sig_sibling_snake_999");
    }

    // Inspect incoming Turn 2 HTTP JSON body captured by the server!
    auto reqs = srv.captured();
    CHECK(reqs.size() == 3u);
    if (reqs.size() >= 2u) {
        wh::Json body2;
        CHECK(wh::Json::try_parse(reqs[1].body, body2));
        CHECK(body2.get("generationConfig").get("maxOutputTokens").as_int(0) == 8192);
        CHECK(body2.get("contents").is_array());
        const auto& contents = body2.get("contents").as_arr();
        // MUST be exactly 3 entries: [user, model, user(2 functionResponses grouped)]!
        CHECK(contents.size() == 3u);
        if (contents.size() == 3u) {
            // contents[0]: initial user prompt
            CHECK(contents[0].get("role").as_str() == "user");

            // contents[1]: model turn with 2 functionCalls, first echoing thoughtSignature verbatim!
            CHECK(contents[1].get("role").as_str() == "model");
            const auto& model_parts = contents[1].get("parts").as_arr();
            CHECK(model_parts.size() == 2u);
            if (model_parts.size() == 2u) {
                CHECK(model_parts[0].get("functionCall").get("name").as_str() == "read_file");
                CHECK(model_parts[0].get("thoughtSignature").as_str() == "sig_abc_123_xyz");
                CHECK(model_parts[1].get("functionCall").get("name").as_str() == "grep");
                CHECK(!model_parts[1].has("thoughtSignature"));
            }

            // contents[2]: SINGLE "role": "user" entry containing BOTH functionResponse parts!
            CHECK(contents[2].get("role").as_str() == "user");
            const auto& tool_parts = contents[2].get("parts").as_arr();
            CHECK(tool_parts.size() == 2u);
            if (tool_parts.size() == 2u) {
                CHECK(tool_parts[0].get("functionResponse").get("name").as_str() == "read_file");
                CHECK(tool_parts[0].get("functionResponse").get("response").get("output").as_str() ==
                      "int main() { return 0; }");
                CHECK(tool_parts[1].get("functionResponse").get("name").as_str() == "grep");
                CHECK(tool_parts[1].get("functionResponse").get("response").get("output").as_str() ==
                      "cli_providers_cloud.cpp:1700: thoughtSignature");
            }
        }
    }

    srv.stop();
}

// =============================================================================
// 3. HTTP 401 / 402 / 400 Error Body Exposure (Loopback HTTP + HTTPS curl)
// =============================================================================
void test_http_error_body_exposure_and_no_retry_on_4xx() {
    std::cout << "[TEST] 3. HTTP 401 / 402 / 400 error body exposure (fail-fast, never curl exit 22)...\n";
    ScopedEnvVar fast_retry("MAKO_RETRY_BASE_MS", "10");

    // 3a. HTTP 402 (OpenAI/OpenRouter JSON error) over loopback via OpenRouterProvider
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int) {
            EphemeralHttpServer::send_response(
                cfd, 402, "Payment Required", "application/json",
                R"({"error":{"message":"Insufficient credits: need 1000 tokens","code":402}})");
        });
        CHECK(srv.start());

        ScopedEnvVar key_env("OPENROUTER_API_KEY", "sk-or-test-402");
        wh::AccountProfile prof;
        prof.id          = "or-402";
        prof.kind        = wh::ProfileKind::OpenRouter;
        prof.endpoint    = srv.base_url() + "/v1/chat/completions";
        prof.api_key_env = "OPENROUTER_API_KEY";

        wh::OpenRouterProvider prov(prof);
        wh::Message u; u.role = wh::Role::User; u.content = "Hi";
        std::string err;
        bool ok = prov.stream_chat({u}, {}, wh::HarnessConfig{}, nullptr, err);
        CHECK(!ok);
        CHECK(err.find("402") != std::string::npos);
        CHECK(err.find("Insufficient credits") != std::string::npos);
        CHECK(err.find("curl exited with code 22") == std::string::npos);
        // Must fail fast (1 attempt, zero retries on 402!)
        CHECK(srv.captured().size() == 1u);
        srv.stop();
    }

    // 3b. HTTP 401 (Anthropic JSON error) over loopback via AnthropicNativeProvider
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int) {
            EphemeralHttpServer::send_chunked_error(
                cfd, 401, "Unauthorized",
                R"({"type":"error","error":{"type":"authentication_error","message":"invalid_api_key"}})");
        });
        CHECK(srv.start());

        ScopedEnvVar key_env("ANTHROPIC_API_KEY", "sk-ant-bad-key");
        wh::AccountProfile prof;
        prof.id          = "ant-401";
        prof.kind        = wh::ProfileKind::OpenAICompat;
        prof.endpoint    = srv.base_url() + "/v1/messages";
        prof.api_key_env = "ANTHROPIC_API_KEY";

        wh::AnthropicNativeProvider prov(prof);
        wh::Message u; u.role = wh::Role::User; u.content = "Hi";
        std::string err;
        bool ok = prov.stream_chat({u}, {}, wh::HarnessConfig{}, nullptr, err);
        CHECK(!ok);
        CHECK(err.find("401") != std::string::npos);
        CHECK(err.find("invalid_api_key") != std::string::npos);
        CHECK(err.find("curl exited with code 22") == std::string::npos);
        CHECK(srv.captured().size() == 1u);
        srv.stop();
    }

    // 3c. HTTP 400 (Google Gemini JSON error) over loopback via GoogleVertexGeminiNativeProvider
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int) {
            EphemeralHttpServer::send_response(
                cfd, 400, "Bad Request", "application/json",
                R"([{"error":{"code":400,"message":"Invalid thoughtSignature payload","status":"INVALID_ARGUMENT"}}])");
        });
        CHECK(srv.start());

        ScopedEnvVar key_env("GEMINI_API_KEY", "AIzaTest400");
        wh::AccountProfile prof;
        prof.id          = "gem-400";
        prof.kind        = wh::ProfileKind::GoogleAIStudio;
        prof.endpoint    = srv.base_url();
        prof.api_key_env = "GEMINI_API_KEY";

        wh::GoogleVertexGeminiNativeProvider prov(prof, wh::GoogleAuthMode::GeminiApiKey);
        wh::Message u; u.role = wh::Role::User; u.content = "Hi";
        std::string err;
        bool ok = prov.stream_chat({u}, {}, wh::HarnessConfig{}, nullptr, err);
        CHECK(!ok);
        CHECK(err.find("400") != std::string::npos);
        CHECK(err.find("INVALID_ARGUMENT") != std::string::npos);
        CHECK(err.find("Invalid thoughtSignature payload") != std::string::npos);
        CHECK(srv.captured().size() == 1u);
        srv.stop();
    }

    // 3d. HTTPS curl path: verify -D header capture exposes real HTTP 402 JSON error (NEVER exit 22!)
    {
        ScopedTempDir tmp("curl_402");
        const std::string count_file = (tmp.dir / "calls.txt").string();
        tmp.write_file("curl",
            "#!/usr/bin/env bash\n"
            "set -euo pipefail\n"
            "if [[ \"${1:-}\" != \"-q\" ]]; then echo MISSING_Q >&2; exit 96; fi\n"
            "HDR_FILE=\"\"\n"
            "PREV=\"\"\n"
            "for arg in \"$@\"; do\n"
            "  if [[ \"$arg\" == \"-f\" || \"$arg\" == \"--fail\" || \"$arg\" == \"--fail-with-body\" ]]; then\n"
            "    echo FORBIDDEN_FAIL_FLAG >&2; exit 95\n"
            "  fi\n"
            "  if [[ \"$PREV\" == \"-D\" ]]; then HDR_FILE=\"$arg\"; fi\n"
            "  PREV=\"$arg\"\n"
            "done\n"
            "cat >/dev/null\n"
            "echo 1 >> \"" + count_file + "\"\n"
            "if [[ -n \"$HDR_FILE\" ]]; then\n"
            "  printf 'HTTP/2 402 \\r\\ncontent-type: application/json\\r\\n\\r\\n' > \"$HDR_FILE\"\n"
            "fi\n"
            "printf '{\"error\":{\"message\":\"Insufficient credits: need 1000 tokens\"}}'\n",
            true);

        const char* orig_path = std::getenv("PATH");
        ScopedEnvVar path_guard("PATH", tmp.dir.string() + ":" + (orig_path ? orig_path : "/usr/bin:/bin"));
        ScopedEnvVar or_key("OPENROUTER_API_KEY", "sk-or-https-402");

        wh::AccountProfile prof;
        prof.id          = "or-https-402";
        prof.kind        = wh::ProfileKind::OpenRouter;
        prof.api_key_env = "OPENROUTER_API_KEY";

        wh::OpenRouterProvider prov(prof);
        wh::Message u; u.role = wh::Role::User; u.content = "Test HTTPS 402";
        std::string err;
        bool ok = prov.stream_chat({u}, {}, wh::HarnessConfig{}, nullptr, err);
        CHECK(!ok);
        CHECK(err.find("402") != std::string::npos);
        CHECK(err.find("Insufficient credits: need 1000 tokens") != std::string::npos);
        CHECK(err.find("curl exited with code 22") == std::string::npos);

        // Must have been invoked exactly once (no retries on 402!)
        std::ifstream ifs(count_file);
        int lines = 0;
        std::string ln;
        while (std::getline(ifs, ln)) ++lines;
        CHECK(lines == 1);
    }
}

// =============================================================================
// 4. HTTP 429 Retry + Retry-After Header (Loopback HTTP + HTTPS curl)
// =============================================================================
void test_http_429_retry_with_retry_after() {
    std::cout << "[TEST] 4. HTTP 429 Retry + Retry-After header (loopback HTTP + HTTPS curl)...\n";
    ScopedEnvVar fast_retry("MAKO_RETRY_BASE_MS", "10");

    // Unit checks on retry helpers
    CHECK(wh::is_retryable_http_status(429));
    CHECK(wh::is_retryable_http_status(500));
    CHECK(wh::is_retryable_http_status(502));
    CHECK(wh::is_retryable_http_status(503));
    CHECK(wh::is_retryable_http_status(504));
    CHECK(!wh::is_retryable_http_status(400));
    CHECK(!wh::is_retryable_http_status(401));
    CHECK(!wh::is_retryable_http_status(402));
    CHECK(!wh::is_retryable_http_status(403));
    CHECK(!wh::is_retryable_http_status(404));
    CHECK(!wh::is_retryable_http_status(422));

    CHECK(wh::parse_retry_after_seconds("0") == 0);
    CHECK(wh::parse_retry_after_seconds("5") == 5);
    CHECK(wh::parse_retry_after_seconds("120") == 60); // clamped to 60s
    CHECK(wh::parse_retry_after_seconds("invalid") == -1);
    CHECK(wh::compute_retry_backoff_ms(0, 0) == 0);
    CHECK(wh::compute_retry_backoff_ms(0, 2) == 2000);
    CHECK(wh::compute_retry_backoff_ms(0, -1) >= 10);
    CHECK(wh::compute_retry_backoff_ms(1, -1) >= 20);
    CHECK(wh::compute_retry_backoff_ms(2, -1) >= 40);

    // 4a. Loopback server returns 429 + Retry-After: 0 twice, then 200 OK on attempt 3
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int req_idx) {
            if (req_idx < 2) {
                EphemeralHttpServer::send_response(
                    cfd, 429, "Too Many Requests", "application/json",
                    R"({"error":{"message":"Rate limit exceeded, slow down"}})",
                    {{"Retry-After", "0"}});
                return;
            }
            EphemeralHttpServer::send_sse(cfd, {
                "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"text\":\"Recovered after 429!\"}]},\"finishReason\":\"STOP\"}]}\n\n"
            });
        });
        CHECK(srv.start());

        ScopedEnvVar key_env("GEMINI_API_KEY", "AIzaTest429");
        wh::AccountProfile prof;
        prof.id          = "gem-429";
        prof.kind        = wh::ProfileKind::GoogleAIStudio;
        prof.endpoint    = srv.base_url();
        prof.api_key_env = "GEMINI_API_KEY";

        wh::GoogleVertexGeminiNativeProvider prov(prof, wh::GoogleAuthMode::GeminiApiKey);
        wh::Message u; u.role = wh::Role::User; u.content = "Retry me";
        std::string out, err;
        bool ok = prov.stream_chat(
            {u}, {}, wh::HarnessConfig{},
            [&](const wh::ProviderChunk& c) { out += c.content_delta; },
            err);
        CHECK(ok);
        CHECK(err.empty());
        CHECK(out == "Recovered after 429!");
        CHECK(srv.captured().size() == 3u);
        srv.stop();
    }

    // 4b. HTTPS curl path: 429 + Retry-After: 0 twice, then 200 OK on attempt 3
    {
        ScopedTempDir tmp("curl_429");
        const std::string state_file = (tmp.dir / "attempt.txt").string();
        tmp.write_file("curl",
            "#!/usr/bin/env bash\n"
            "set -euo pipefail\n"
            "HDR_FILE=\"\"\n"
            "PREV=\"\"\n"
            "for arg in \"$@\"; do\n"
            "  if [[ \"$PREV\" == \"-D\" ]]; then HDR_FILE=\"$arg\"; fi\n"
            "  PREV=\"$arg\"\n"
            "done\n"
            "cat >/dev/null\n"
            "N=0\n"
            "if [[ -f \"" + state_file + "\" ]]; then N=$(cat \"" + state_file + "\"); fi\n"
            "N=$((N + 1))\n"
            "echo \"$N\" > \"" + state_file + "\"\n"
            "if [[ \"$N\" -le 2 ]]; then\n"
            "  printf 'HTTP/2 429 \\r\\nretry-after: 0\\r\\ncontent-type: application/json\\r\\n\\r\\n' > \"$HDR_FILE\"\n"
            "  printf '{\"error\":{\"message\":\"Too many requests\"}}'\n"
            "  exit 0\n"
            "fi\n"
            "printf 'HTTP/2 200 \\r\\ncontent-type: text/event-stream\\r\\n\\r\\n' > \"$HDR_FILE\"\n"
            "printf 'data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"HTTPS 429 recovered!\"},\"finish_reason\":\"stop\"}]}\\n\\n'\n"
            "printf 'data: [DONE]\\n\\n'\n",
            true);

        const char* orig_path = std::getenv("PATH");
        ScopedEnvVar path_guard("PATH", tmp.dir.string() + ":" + (orig_path ? orig_path : "/usr/bin:/bin"));
        ScopedEnvVar or_key("OPENROUTER_API_KEY", "sk-or-https-429");

        wh::AccountProfile prof;
        prof.id          = "or-https-429";
        prof.kind        = wh::ProfileKind::OpenRouter;
        prof.api_key_env = "OPENROUTER_API_KEY";

        wh::OpenRouterProvider prov(prof);
        wh::Message u; u.role = wh::Role::User; u.content = "Retry HTTPS 429";
        std::string out, err;
        bool ok = prov.stream_chat(
            {u}, {}, wh::HarnessConfig{},
            [&](const wh::ProviderChunk& c) { out += c.content_delta; },
            err);
        CHECK(ok);
        CHECK(err.empty());
        CHECK(out == "HTTPS 429 recovered!");

        std::ifstream ifs(state_file);
        int final_n = 0;
        ifs >> final_n;
        CHECK(final_n == 3);
    }
}

// =============================================================================
// 5. HTTP 503 Retry Recovery & Exhaustion Cap (Max 3 Retries = 4 Total Attempts)
// =============================================================================
void test_http_503_retry_and_exhaustion() {
    std::cout << "[TEST] 5. HTTP 503 retry recovery & max-retry exhaustion cap...\n";
    ScopedEnvVar fast_retry("MAKO_RETRY_BASE_MS", "10");

    // 5a. SSE 503 once -> 200 OK on attempt 2 (OpenAI Responses provider)
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int req_idx) {
            if (req_idx == 0) {
                EphemeralHttpServer::send_response(
                    cfd, 503, "Service Unavailable", "application/json",
                    R"({"error":{"message":"Upstream temporarily overloaded"}})");
                return;
            }
            EphemeralHttpServer::send_sse(cfd, {
                "event: response.output_text.delta\n"
                "data: {\"type\":\"response.output_text.delta\",\"delta\":\"Recovered from 503!\"}\n\n",
                "event: response.completed\n"
                "data: {\"type\":\"response.completed\",\"response\":{\"id\":\"r1\"}}\n\n"
            });
        });
        CHECK(srv.start());

        ScopedEnvVar key_env("OPENAI_API_KEY", "sk-oai-503");
        wh::AccountProfile prof;
        prof.id          = "oai-503";
        prof.kind        = wh::ProfileKind::OpenAICompat;
        prof.endpoint    = srv.base_url() + "/v1/responses";
        prof.api_key_env = "OPENAI_API_KEY";

        wh::OpenAIResponsesNativeProvider prov(prof);
        wh::Message u; u.role = wh::Role::User; u.content = "Hi";
        std::string out, err;
        bool ok = prov.stream_chat(
            {u}, {}, wh::HarnessConfig{},
            [&](const wh::ProviderChunk& c) { out += c.content_delta; },
            err);
        CHECK(ok);
        CHECK(err.empty());
        CHECK(out == "Recovered from 503!");
        CHECK(srv.captured().size() == 2u);
        srv.stop();
    }

    // 5b. Persistent 503 -> exactly 4 total attempts (1 initial + 3 retries), clear error body!
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int) {
            EphemeralHttpServer::send_response(
                cfd, 503, "Service Unavailable", "application/json",
                R"({"error":{"message":"Backend down persistently"}})");
        });
        CHECK(srv.start());

        ScopedEnvVar key_env("OPENAI_API_KEY", "sk-oai-503-all");
        wh::AccountProfile prof;
        prof.id          = "oai-503-exhaust";
        prof.kind        = wh::ProfileKind::OpenAICompat;
        prof.endpoint    = srv.base_url() + "/v1/responses";
        prof.api_key_env = "OPENAI_API_KEY";

        wh::OpenAIResponsesNativeProvider prov(prof);
        wh::Message u; u.role = wh::Role::User; u.content = "Hi";
        std::string err;
        bool ok = prov.stream_chat({u}, {}, wh::HarnessConfig{}, nullptr, err);
        CHECK(!ok);
        CHECK(err.find("503") != std::string::npos);
        CHECK(err.find("Backend down persistently") != std::string::npos);
        CHECK(srv.captured().size() == 4u);
        srv.stop();
    }

    // 5c. Non-streaming JSON POST (complete_smol) 503 once -> recovers on attempt 2
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int req_idx) {
            if (req_idx == 0) {
                EphemeralHttpServer::send_response(
                    cfd, 503, "Service Unavailable", "application/json",
                    R"({"error":{"message":"Transient smol 503"}})");
                return;
            }
            EphemeralHttpServer::send_response(
                cfd, 200, "OK", "application/json",
                R"({"candidates":[{"content":{"role":"model","parts":[{"text":"Smol 503 recovered"}]}}]})");
        });
        CHECK(srv.start());

        ScopedEnvVar key_env("GEMINI_API_KEY", "AIzaTestSmol503");
        wh::AccountProfile prof;
        prof.id          = "gem-smol-503";
        prof.kind        = wh::ProfileKind::GoogleAIStudio;
        prof.endpoint    = srv.base_url();
        prof.api_key_env = "GEMINI_API_KEY";

        wh::GoogleVertexGeminiNativeProvider prov(prof, wh::GoogleAuthMode::GeminiApiKey);
        std::string err;
        std::string smol = prov.complete_smol("Summarize", wh::HarnessConfig{}, err);
        CHECK(err.empty());
        CHECK(smol == "Smol 503 recovered");
        CHECK(srv.captured().size() == 2u);
        srv.stop();
    }

    // 5d. HTTPS curl transient network error (exit 56) before streaming -> retries and succeeds
    {
        ScopedTempDir tmp("curl_exit56");
        const std::string state_file = (tmp.dir / "attempt.txt").string();
        tmp.write_file("curl",
            "#!/usr/bin/env bash\n"
            "set -euo pipefail\n"
            "HDR_FILE=\"\"\n"
            "PREV=\"\"\n"
            "for arg in \"$@\"; do\n"
            "  if [[ \"$PREV\" == \"-D\" ]]; then HDR_FILE=\"$arg\"; fi\n"
            "  PREV=\"$arg\"\n"
            "done\n"
            "cat >/dev/null\n"
            "N=0\n"
            "if [[ -f \"" + state_file + "\" ]]; then N=$(cat \"" + state_file + "\"); fi\n"
            "N=$((N + 1))\n"
            "echo \"$N\" > \"" + state_file + "\"\n"
            "if [[ \"$N\" -eq 1 ]]; then\n"
            "  echo 'curl: (56) Recv failure: Connection reset by peer' >&2\n"
            "  exit 56\n"
            "fi\n"
            "printf 'HTTP/2 200 \\r\\ncontent-type: text/event-stream\\r\\n\\r\\n' > \"$HDR_FILE\"\n"
            "printf 'data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Exit56 recovered!\"},\"finish_reason\":\"stop\"}]}\\n\\n'\n"
            "printf 'data: [DONE]\\n\\n'\n",
            true);

        const char* orig_path = std::getenv("PATH");
        ScopedEnvVar path_guard("PATH", tmp.dir.string() + ":" + (orig_path ? orig_path : "/usr/bin:/bin"));
        ScopedEnvVar or_key("OPENROUTER_API_KEY", "sk-or-https-56");

        wh::AccountProfile prof;
        prof.id          = "or-https-56";
        prof.kind        = wh::ProfileKind::OpenRouter;
        prof.api_key_env = "OPENROUTER_API_KEY";

        wh::OpenRouterProvider prov(prof);
        wh::Message u; u.role = wh::Role::User; u.content = "Retry exit 56";
        std::string out, err;
        bool ok = prov.stream_chat(
            {u}, {}, wh::HarnessConfig{},
            [&](const wh::ProviderChunk& c) { out += c.content_delta; },
            err);
        CHECK(ok);
        CHECK(err.empty());
        CHECK(out == "Exit56 recovered!");

        std::ifstream ifs(state_file);
        int final_n = 0;
        ifs >> final_n;
        CHECK(final_n == 2);
    }
}

// =============================================================================
// 6. H5 — Wire Tool-Argument Sanitization Across ALL Request Builders
// =============================================================================
void test_h5_wire_tool_arg_sanitization() {
    std::cout << "[TEST] 6. H5 — Wire tool-argument sanitization across all request builders...\n";

    wh::HarnessConfig cfg;
    cfg.model_name = "anthropic/claude-sonnet-4";
    cfg.max_output_tokens = 4096;

    wh::Message u;
    u.role = wh::Role::User;
    u.content = "Edit calc.py";

    wh::Message asst;
    asst.role = wh::Role::Assistant;
    asst.tool_calls = {
        wh::ToolCall{"tc_trunc", "edit_file", "__MAKO_TRUNCATED_TOOL_CALL__:{bad"},
        wh::ToolCall{"tc_raw_bad", "write_file", "{not_valid_json"},
        wh::ToolCall{"tc_ok", "read_file", R"({"path":"calc.py"})"},
    };

    wh::Message tr1;
    tr1.role = wh::Role::Tool;
    tr1.tool_call_id = "tc_trunc";
    tr1.tool_name = "edit_file";
    tr1.content = "Error: truncated";

    std::vector<wh::Message> msgs = {u, asst, tr1};

    // 6a. protocols.cpp: build_anthropic_cached_chat_request (OpenRouter anthropic/*)
    {
        wh::Json req = wh::build_anthropic_cached_chat_request(msgs, {}, cfg);
        CHECK(req.get("messages").is_array());
        const auto& m_arr = req.get("messages").as_arr();
        CHECK(m_arr.size() >= 2u);
        if (m_arr.size() >= 2u) {
            const auto& tcs = m_arr[1].get("tool_calls").as_arr();
            CHECK(tcs.size() == 3u);
            if (tcs.size() == 3u) {
                wh::Json p0, p1, p2;
                CHECK(wh::Json::try_parse(tcs[0].get("function").get("arguments").as_str(), p0));
                CHECK(p0.is_object() && p0.get("_truncated_or_invalid_arguments").as_bool(false));
                CHECK(wh::Json::try_parse(tcs[1].get("function").get("arguments").as_str(), p1));
                CHECK(p1.is_object() && p1.get("_truncated_or_invalid_arguments").as_bool(false));
                CHECK(wh::Json::try_parse(tcs[2].get("function").get("arguments").as_str(), p2));
                CHECK(p2.is_object() && p2.get("path").as_str() == "calc.py");
            }
        }
    }

    // 6b. cli_providers_cloud.cpp: OpenAIResponsesNativeProvider::build_responses_request_json
    {
        wh::HarnessConfig oai_cfg = cfg;
        oai_cfg.model_name = "gpt-5";
        wh::Json req = wh::OpenAIResponsesNativeProvider::build_responses_request_json(msgs, {}, oai_cfg, true, false);
        CHECK(req.get("input").is_array());
        std::vector<wh::Json> fc_items;
        for (const auto& item : req.get("input").as_arr()) {
            if (item.get("type").as_str() == "function_call") fc_items.push_back(item);
        }
        CHECK(fc_items.size() == 3u);
        if (fc_items.size() == 3u) {
            wh::Json p0, p1, p2;
            CHECK(wh::Json::try_parse(fc_items[0].get("arguments").as_str(), p0));
            CHECK(p0.is_object() && p0.get("_truncated_or_invalid_arguments").as_bool(false));
            CHECK(wh::Json::try_parse(fc_items[1].get("arguments").as_str(), p1));
            CHECK(p1.is_object() && p1.get("_truncated_or_invalid_arguments").as_bool(false));
            CHECK(wh::Json::try_parse(fc_items[2].get("arguments").as_str(), p2));
            CHECK(p2.is_object() && p2.get("path").as_str() == "calc.py");
        }
    }

    // 6c. cli_providers_cloud.cpp: AnthropicNativeProvider::build_messages_request_json
    {
        wh::Json req = wh::AnthropicNativeProvider::build_messages_request_json(msgs, {}, cfg, true);
        const auto& m_arr = req.get("messages").as_arr();
        CHECK(m_arr.size() >= 2u);
        if (m_arr.size() >= 2u) {
            const auto& blocks = m_arr[1].get("content").as_arr();
            CHECK(blocks.size() == 3u);
            if (blocks.size() == 3u) {
                CHECK(blocks[0].get("input").is_object());
                CHECK(blocks[0].get("input").get("_truncated_or_invalid_arguments").as_bool(false));
                CHECK(blocks[1].get("input").is_object());
                CHECK(blocks[1].get("input").get("_truncated_or_invalid_arguments").as_bool(false));
                CHECK(blocks[2].get("input").get("path").as_str() == "calc.py");
            }
        }
    }

    // 6d. cli_providers_cloud.cpp: GoogleVertexGeminiNativeProvider::build_generate_content_request_json
    {
        wh::Json req = wh::GoogleVertexGeminiNativeProvider::build_generate_content_request_json(msgs, {}, cfg);
        const auto& contents = req.get("contents").as_arr();
        CHECK(contents.size() >= 2u);
        if (contents.size() >= 2u) {
            const auto& parts = contents[1].get("parts").as_arr();
            CHECK(parts.size() == 3u);
            if (parts.size() == 3u) {
                CHECK(parts[0].get("functionCall").get("args").get("_truncated_or_invalid_arguments").as_bool(false));
                CHECK(parts[1].get("functionCall").get("args").get("_truncated_or_invalid_arguments").as_bool(false));
                CHECK(parts[2].get("functionCall").get("args").get("path").as_str() == "calc.py");
            }
        }
    }

    // 6e. provider.cpp: OpenAICompatProvider::build_chat_request_json
    {
        wh::Json req = wh::OpenAICompatProvider::build_chat_request_json(msgs, {}, cfg, true);
        const auto& tcs = req.get("messages").as_arr()[1].get("tool_calls").as_arr();
        CHECK(tcs.size() == 3u);
        if (tcs.size() == 3u) {
            wh::Json p0;
            CHECK(wh::Json::try_parse(tcs[0].get("function").get("arguments").as_str(), p0));
            CHECK(p0.is_object() && p0.get("_truncated_or_invalid_arguments").as_bool(false));
        }
    }
}

// =============================================================================
// 7. H6 — NEVER Silently Drop Truncated Tool Calls in Native/Cloud Providers
// =============================================================================
void test_h6_preserve_truncated_tool_calls_all_providers() {
    std::cout << "[TEST] 7. H6 — Preserve truncated tool calls across Anthropic, OpenAI Responses, Gemini, Cloud OpenAI...\n";

    wh::Message u;
    u.role = wh::Role::User;
    u.content = "Write a long file";

    // 7a. Anthropic Native: stop_reason == "max_tokens" preserves tool call tagged with __MAKO_TRUNCATED_TOOL_CALL__:
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int) {
            EphemeralHttpServer::send_sse(cfd, {
                "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":50}}}\n\n",
                "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_trunc_1\",\"name\":\"write_file\"}}\n\n",
                "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"path\\\":\\\"big.cpp\\\",\\\"content\\\":\\\"int x\"}}\n\n",
                "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"max_tokens\"},\"usage\":{\"output_tokens\":8192}}\n\n",
                "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n"
            });
        });
        CHECK(srv.start());

        ScopedEnvVar key_env("ANTHROPIC_API_KEY", "sk-ant-h6");
        wh::AccountProfile prof;
        prof.id          = "ant-h6";
        prof.kind        = wh::ProfileKind::OpenAICompat;
        prof.endpoint    = srv.base_url() + "/v1/messages";
        prof.api_key_env = "ANTHROPIC_API_KEY";

        wh::AnthropicNativeProvider prov(prof);
        std::vector<wh::ToolCall> calls;
        std::string finish, err;
        bool ok = prov.stream_chat(
            {u}, {}, wh::HarnessConfig{},
            [&](const wh::ProviderChunk& c) {
                for (const auto& tc : c.tool_calls) calls.push_back(tc);
                if (!c.finish_reason.empty()) finish = c.finish_reason;
            },
            err);
        CHECK(ok);
        CHECK(err.empty());
        CHECK(finish == "max_tokens");
        CHECK(calls.size() == 1u);
        if (calls.size() == 1u) {
            CHECK(calls[0].id == "toolu_trunc_1");
            CHECK(calls[0].name == "write_file");
            CHECK(calls[0].arguments_json.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0);
        }
        srv.stop();
    }

    // 7b. OpenAI Responses Native: response.incomplete preserves tool call tagged + finish_reason="length"
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int) {
            EphemeralHttpServer::send_sse(cfd, {
                "event: response.output_item.added\ndata: {\"type\":\"response.output_item.added\",\"item\":{\"id\":\"fc_item_1\",\"type\":\"function_call\",\"call_id\":\"call_oai_trunc\",\"name\":\"edit_file\"}}\n\n",
                "event: response.function_call_arguments.delta\ndata: {\"type\":\"response.function_call_arguments.delta\",\"item_id\":\"fc_item_1\",\"delta\":\"{\\\"path\\\":\\\"a.cpp\\\",\\\"target\\\":\\\"old\"}\n\n",
                "event: response.incomplete\ndata: {\"type\":\"response.incomplete\",\"response\":{\"id\":\"resp_inc\",\"status\":\"incomplete\",\"incomplete_details\":{\"reason\":\"max_output_tokens\"}}}\n\n"
            });
        });
        CHECK(srv.start());

        ScopedEnvVar key_env("OPENAI_API_KEY", "sk-oai-h6");
        wh::AccountProfile prof;
        prof.id          = "oai-h6";
        prof.kind        = wh::ProfileKind::OpenAICompat;
        prof.endpoint    = srv.base_url() + "/v1/responses";
        prof.api_key_env = "OPENAI_API_KEY";

        wh::OpenAIResponsesNativeProvider prov(prof);
        std::vector<wh::ToolCall> calls;
        std::string finish, err;
        bool ok = prov.stream_chat(
            {u}, {}, wh::HarnessConfig{},
            [&](const wh::ProviderChunk& c) {
                for (const auto& tc : c.tool_calls) calls.push_back(tc);
                if (!c.finish_reason.empty()) finish = c.finish_reason;
            },
            err);
        CHECK(ok);
        CHECK(err.empty());
        CHECK(finish == "length");
        CHECK(calls.size() == 1u);
        if (calls.size() == 1u) {
            CHECK(calls[0].id == "call_oai_trunc");
            CHECK(calls[0].name == "edit_file");
            CHECK(calls[0].arguments_json.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0);
        }
        srv.stop();
    }

    // 7c. Gemini Native: finishReason == "MAX_TOKENS" preserves functionCall tagged + finish_reason="length"
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int) {
            EphemeralHttpServer::send_sse(cfd, {
                "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":["
                "{\"functionCall\":{\"name\":\"write_file\",\"args\":{\"path\":\"out.py\"}}}"
                "]},\"finishReason\":\"MAX_TOKENS\"}]}\n\n"
            });
        });
        CHECK(srv.start());

        ScopedEnvVar key_env("GEMINI_API_KEY", "AIzaTestH6");
        wh::AccountProfile prof;
        prof.id          = "gem-h6";
        prof.kind        = wh::ProfileKind::GoogleAIStudio;
        prof.endpoint    = srv.base_url();
        prof.api_key_env = "GEMINI_API_KEY";

        wh::GoogleVertexGeminiNativeProvider prov(prof, wh::GoogleAuthMode::GeminiApiKey);
        std::vector<wh::ToolCall> calls;
        std::string finish, err;
        bool ok = prov.stream_chat(
            {u}, {}, wh::HarnessConfig{},
            [&](const wh::ProviderChunk& c) {
                for (const auto& tc : c.tool_calls) calls.push_back(tc);
                if (!c.finish_reason.empty()) finish = c.finish_reason;
            },
            err);
        CHECK(ok);
        CHECK(err.empty());
        CHECK(finish == "length");
        CHECK(calls.size() == 1u);
        if (calls.size() == 1u) {
            CHECK(calls[0].name == "write_file");
            CHECK(calls[0].arguments_json.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0);
        }
        srv.stop();
    }

    // 7d. Cloud OpenAI premature EOF without [DONE] (HTTPS curl path via OpenRouterProvider)
    {
        ScopedTempDir tmp("curl_h6_eof");
        tmp.write_file("curl",
            "#!/usr/bin/env bash\n"
            "set -euo pipefail\n"
            "HDR_FILE=\"\"\n"
            "PREV=\"\"\n"
            "for arg in \"$@\"; do\n"
            "  if [[ \"$PREV\" == \"-D\" ]]; then HDR_FILE=\"$arg\"; fi\n"
            "  PREV=\"$arg\"\n"
            "done\n"
            "cat >/dev/null\n"
            "if [[ -n \"$HDR_FILE\" ]]; then\n"
            "  printf 'HTTP/2 200 \\r\\ncontent-type: text/event-stream\\r\\n\\r\\n' > \"$HDR_FILE\"\n"
            "fi\n"
            "printf 'data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_eof_1\",\"function\":{\"name\":\"edit_file\",\"arguments\":\"{\\\\\"path\\\\\":\\\\\"broken\"}}]}}]}\\n\\n'\n",
            true);

        const char* orig_path = std::getenv("PATH");
        ScopedEnvVar path_guard("PATH", tmp.dir.string() + ":" + (orig_path ? orig_path : "/usr/bin:/bin"));
        ScopedEnvVar or_key("OPENROUTER_API_KEY", "sk-or-h6-eof");

        wh::AccountProfile prof;
        prof.id          = "or-h6-eof";
        prof.kind        = wh::ProfileKind::OpenRouter;
        prof.api_key_env = "OPENROUTER_API_KEY";

        wh::OpenRouterProvider prov(prof);
        std::vector<wh::ToolCall> calls;
        std::string finish, err;
        bool ok = prov.stream_chat(
            {u}, {}, wh::HarnessConfig{},
            [&](const wh::ProviderChunk& c) {
                for (const auto& tc : c.tool_calls) calls.push_back(tc);
                if (!c.finish_reason.empty()) finish = c.finish_reason;
            },
            err);
        CHECK(ok);
        CHECK(err.empty());
        CHECK(finish == "length");
        CHECK(calls.size() == 1u);
        if (calls.size() == 1u) {
            CHECK(calls[0].id == "call_eof_1");
            CHECK(calls[0].name == "edit_file");
            CHECK(calls[0].arguments_json.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0);
        }
    }

    // 7e. Loopback OpenAI premature EOF without [DONE] (OpenAICompatProvider path)
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int) {
            EphemeralHttpServer::send_sse(cfd, {
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_local_eof\",\"function\":{\"name\":\"write_file\",\"arguments\":\"{\\\"path\\\":\\\"x\"}}]}}]}\n\n"
            });
        });
        CHECK(srv.start());

        wh::OpenAICompatProvider prov;
        wh::HarnessConfig cfg;
        cfg.endpoint = srv.base_url() + "/v1";
        std::vector<wh::ToolCall> calls;
        std::string finish, err;
        bool ok = prov.stream_chat(
            {u}, {}, cfg,
            [&](const wh::ProviderChunk& c) {
                for (const auto& tc : c.tool_calls) calls.push_back(tc);
                if (!c.finish_reason.empty()) finish = c.finish_reason;
            },
            err);
        CHECK(ok);
        CHECK(err.empty());
        CHECK(finish == "length");
        CHECK(calls.size() == 1u);
        if (calls.size() == 1u) {
            CHECK(calls[0].id == "call_local_eof");
            CHECK(calls[0].name == "write_file");
            CHECK(calls[0].arguments_json.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0);
        }
        srv.stop();
    }
}

// =============================================================================
// 8. H11 — Multi-Chunk Parallel SSE tool_calls Reassembly with Repeated index:0
// =============================================================================
void test_h11_parallel_sse_tool_calls_repeated_index() {
    std::cout << "[TEST] 8. H11 — Multi-chunk parallel SSE tool_calls reassembly with repeated index: 0...\n";

    // 8a. Sequential repeated index: 0 across 4 events (parse_openai_sse_data_line)
    {
        std::map<int, wh::ToolCall> pending;
        bool emitted_done = false;
        std::vector<wh::ToolCall> calls;
        auto cb = [&](const wh::ProviderChunk& c) {
            for (const auto& tc : c.tool_calls) calls.push_back(tc);
        };

        wh::cli_detail::parse_openai_sse_data_line(
            R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"call_a","function":{"name":"read_file","arguments":"{\"path\":"}}]}}]})",
            pending, emitted_done, cb);
        wh::cli_detail::parse_openai_sse_data_line(
            R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"\"calc.py\"}"}}]}}]})",
            pending, emitted_done, cb);
        wh::cli_detail::parse_openai_sse_data_line(
            R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"call_b","function":{"name":"read_file","arguments":"{\"path\":"}}]}}]})",
            pending, emitted_done, cb);
        wh::cli_detail::parse_openai_sse_data_line(
            R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"\"test_calc.py\"}"}}]}}]})",
            pending, emitted_done, cb);
        wh::cli_detail::parse_openai_sse_data_line(
            R"({"choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}]})",
            pending, emitted_done, cb);
        wh::cli_detail::parse_openai_sse_data_line("[DONE]", pending, emitted_done, cb);

        CHECK(calls.size() == 2u);
        if (calls.size() == 2u) {
            CHECK(calls[0].id == "call_a");
            CHECK(calls[0].name == "read_file");
            CHECK(calls[0].arguments_json == R"({"path":"calc.py"})");
            CHECK(calls[1].id == "call_b");
            CHECK(calls[1].name == "read_file");
            CHECK(calls[1].arguments_json == R"({"path":"test_calc.py"})");
        }
    }

    // 8b. Multi-item array in Event 1 (index:0 x2) + Event 2 (index:0 x2, no id/name) via parse_openai_sse_data_line
    {
        std::map<int, wh::ToolCall> pending;
        bool emitted_done = false;
        std::vector<wh::ToolCall> calls;
        auto cb = [&](const wh::ProviderChunk& c) {
            for (const auto& tc : c.tool_calls) calls.push_back(tc);
        };

        wh::cli_detail::parse_openai_sse_data_line(
            R"({"choices":[{"index":0,"delta":{"tool_calls":[)"
            R"({"index":0,"id":"call_1","function":{"name":"read_file","arguments":"{\"path\":"}},)"
            R"({"index":0,"id":"call_2","function":{"name":"grep","arguments":"{\"pattern\":"}})"
            R"(]}}]})",
            pending, emitted_done, cb);
        wh::cli_detail::parse_openai_sse_data_line(
            R"({"choices":[{"index":0,"delta":{"tool_calls":[)"
            R"({"index":0,"function":{"arguments":"\"calc.py\"}"}},)"
            R"({"index":0,"function":{"arguments":"\"main\"}"}})"
            R"(]}}]})",
            pending, emitted_done, cb);
        wh::cli_detail::parse_openai_sse_data_line(
            R"({"choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}]})",
            pending, emitted_done, cb);
        wh::cli_detail::parse_openai_sse_data_line("[DONE]", pending, emitted_done, cb);

        CHECK(calls.size() == 2u);
        if (calls.size() == 2u) {
            CHECK(calls[0].id == "call_1");
            CHECK(calls[0].name == "read_file");
            CHECK(calls[0].arguments_json == R"({"path":"calc.py"})");
            CHECK(calls[1].id == "call_2");
            CHECK(calls[1].name == "grep");
            CHECK(calls[1].arguments_json == R"({"pattern":"main"})");
        }
    }

    // 8c. OpenAICompatProvider::stream_chat over loopback SSE for BOTH sequential and multi-item repeated index: 0
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int req_idx) {
            if (req_idx == 0) {
                EphemeralHttpServer::send_sse(cfd, {
                    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_a\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\"}}]}}]}\n\n",
                    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"calc.py\\\"}\"}}]}}]}\n\n",
                    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_b\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\"}}]}}]}\n\n",
                    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"test_calc.py\\\"}\"}}]}}]}\n\n",
                    "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n",
                    "data: [DONE]\n\n"
                });
                return;
            }
            EphemeralHttpServer::send_sse(cfd, {
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":["
                "{\"index\":0,\"id\":\"call_1\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\"}},"
                "{\"index\":0,\"id\":\"call_2\",\"function\":{\"name\":\"grep\",\"arguments\":\"{\\\"pattern\\\":\"}}"
                "]}}]}\n\n",
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":["
                "{\"index\":0,\"function\":{\"arguments\":\"\\\"calc.py\\\"}\"}},"
                "{\"index\":0,\"function\":{\"arguments\":\"\\\"foo\\\"}\"}}"
                "]}}]}\n\n",
                "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n",
                "data: [DONE]\n\n"
            });
        });
        CHECK(srv.start());

        wh::OpenAICompatProvider prov;
        wh::HarnessConfig cfg;
        cfg.endpoint = srv.base_url() + "/v1";
        wh::Message u;
        u.role = wh::Role::User;
        u.content = "Read files";

        std::vector<wh::ToolCall> seq_calls;
        std::string err;
        bool ok1 = prov.stream_chat(
            {u}, {}, cfg,
            [&](const wh::ProviderChunk& c) {
                for (const auto& tc : c.tool_calls) seq_calls.push_back(tc);
            },
            err);
        CHECK(ok1);
        CHECK(seq_calls.size() == 2u);
        if (seq_calls.size() == 2u) {
            CHECK(seq_calls[0].id == "call_a");
            CHECK(seq_calls[0].arguments_json == R"({"path":"calc.py"})");
            CHECK(seq_calls[1].id == "call_b");
            CHECK(seq_calls[1].arguments_json == R"({"path":"test_calc.py"})");
        }

        std::vector<wh::ToolCall> par_calls;
        bool ok2 = prov.stream_chat(
            {u}, {}, cfg,
            [&](const wh::ProviderChunk& c) {
                for (const auto& tc : c.tool_calls) par_calls.push_back(tc);
            },
            err);
        CHECK(ok2);
        CHECK(par_calls.size() == 2u);
        if (par_calls.size() == 2u) {
            CHECK(par_calls[0].id == "call_1");
            CHECK(par_calls[0].name == "read_file");
            CHECK(par_calls[0].arguments_json == R"({"path":"calc.py"})");
            CHECK(par_calls[1].id == "call_2");
            CHECK(par_calls[1].name == "grep");
            CHECK(par_calls[1].arguments_json == R"({"pattern":"foo"})");
        }
        srv.stop();
    }
}

// =============================================================================
// 9. H12 — Inactivity/Stall SSE Timeout + Full 5xx Retry + HTTP-date Retry-After
// =============================================================================
void test_h12_inactivity_sse_timeout_5xx_and_http_date_retry_after() {
    std::cout << "[TEST] 9. H12 — Inactivity/stall SSE timeout, curl stall flags, HTTP 507 retry & HTTP-date Retry-After...\n";
    ScopedEnvVar fast_retry("MAKO_RETRY_BASE_MS", "10");

    // 9a. Full 5xx retryable status range (Codex M2)
    CHECK(wh::is_retryable_http_status(429));
    CHECK(wh::is_retryable_http_status(500));
    CHECK(wh::is_retryable_http_status(507));
    CHECK(wh::is_retryable_http_status(599));
    CHECK(!wh::is_retryable_http_status(499));
    CHECK(!wh::is_retryable_http_status(600));

    // 9b. IMF-fixdate HTTP-date Retry-After parsing
    {
        CHECK(wh::parse_retry_after_seconds("Sun, 06 Nov 1994 08:49:37 GMT") == 0);
        CHECK(wh::parse_retry_after_seconds("Sun, 99 Foo 2026 03:30:00 GMT") == -1);

        auto format_imf_offset = [](int offset_sec) -> std::string {
            std::time_t target = std::time(nullptr) + offset_sec;
            struct tm gmt{};
            ::gmtime_r(&target, &gmt);
            static const char* kDays[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
            static const char* kMons[12] = {
                "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
            };
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%s, %02d %s %04d %02d:%02d:%02d GMT",
                          kDays[gmt.tm_wday], gmt.tm_mday, kMons[gmt.tm_mon],
                          gmt.tm_year + 1900, gmt.tm_hour, gmt.tm_min, gmt.tm_sec);
            return std::string(buf);
        };

        int sec12 = wh::parse_retry_after_seconds(format_imf_offset(12));
        CHECK(sec12 >= 10 && sec12 <= 13);
        int sec_clamped = wh::parse_retry_after_seconds(format_imf_offset(300));
        CHECK(sec_clamped == 60);
    }

    // 9c. Mock slow SSE server sending chunks spaced 60ms apart (>280ms total) with timeout_ms = 180 -> SUCCEEDS!
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int) {
            std::string hdr =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: text/event-stream\r\n"
                "Transfer-Encoding: chunked\r\n"
                "Connection: close\r\n\r\n";
            EphemeralHttpServer::send_all(cfd, hdr);
            for (int i = 0; i < 5; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                std::string ev = "data: chunk_" + std::to_string(i) + "\n\n";
                EphemeralHttpServer::send_all(cfd, chunk_encode(ev));
            }
            EphemeralHttpServer::send_all(cfd, chunk_encode("data: [DONE]\n\n"));
            EphemeralHttpServer::send_all(cfd, "0\r\n\r\n");
        });
        CHECK(srv.start());

        std::vector<std::string> got;
        std::string err;
        auto t0 = std::chrono::steady_clock::now();
        bool ok = wh::http_post_sse(
            srv.base_url() + "/v1/chat/completions", "{}",
            [&](const std::string& data_line) -> bool {
                if (data_line == "[DONE]") return false;
                got.push_back(data_line);
                return true;
            },
            err, 180);
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        CHECK(ok);
        CHECK(err.empty());
        CHECK(got.size() == 5u);
        CHECK(elapsed_ms >= 250);
        srv.stop();
    }

    // 9d. Stalled SSE server sending 0 bytes for >180ms after first chunk -> TIMES OUT cleanly!
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int) {
            std::string hdr =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: text/event-stream\r\n"
                "Transfer-Encoding: chunked\r\n"
                "Connection: close\r\n\r\n";
            EphemeralHttpServer::send_all(cfd, hdr);
            EphemeralHttpServer::send_all(cfd, chunk_encode("data: first_chunk\n\n"));
            std::this_thread::sleep_for(std::chrono::milliseconds(420));
            EphemeralHttpServer::send_all(cfd, "0\r\n\r\n");
        });
        CHECK(srv.start());

        int received = 0;
        std::string err;
        bool ok = wh::http_post_sse(
            srv.base_url() + "/v1/chat/completions", "{}",
            [&](const std::string&) -> bool {
                ++received;
                return true;
            },
            err, 180);
        CHECK(!ok);
        CHECK(received == 1);
        CHECK(err.find("timed out") != std::string::npos);
        srv.stop();
    }

    // 9e. HTTP 507 retry + HTTP-date Retry-After on loopback SSE
    {
        EphemeralHttpServer srv([](const CapturedRequest&, int cfd, int req_idx) {
            if (req_idx == 0) {
                EphemeralHttpServer::send_response(
                    cfd, 507, "Insufficient Storage", "application/json",
                    R"({"error":{"message":"Transient 507 storage pressure"}})",
                    {{"Retry-After", "Sun, 06 Nov 1994 08:49:37 GMT"}});
                return;
            }
            EphemeralHttpServer::send_sse(cfd, {
                "data: recovered_507\n\n",
                "data: [DONE]\n\n"
            });
        });
        CHECK(srv.start());

        std::string got, err;
        bool ok = wh::http_post_sse(
            srv.base_url() + "/v1/chat/completions", "{}",
            [&](const std::string& d) -> bool {
                if (d == "[DONE]") return false;
                got = d;
                return true;
            },
            err, 2000);
        CHECK(ok);
        CHECK(err.empty());
        CHECK(got == "recovered_507");
        CHECK(srv.captured().size() == 2u);
        srv.stop();
    }

    // 9f. HTTPS curl SSE args use --connect-timeout 30 --speed-time 120 --speed-limit 1 --max-time 1800
    {
        ScopedTempDir tmp("curl_h12_flags");
        const std::string argv_file = (tmp.dir / "curl_argv.txt").string();
        tmp.write_file("curl",
            "#!/usr/bin/env bash\n"
            "set -euo pipefail\n"
            "HDR_FILE=\"\"\n"
            "PREV=\"\"\n"
            "printf '%s\\n' \"$*\" > \"" + argv_file + "\"\n"
            "for arg in \"$@\"; do\n"
            "  if [[ \"$PREV\" == \"-D\" ]]; then HDR_FILE=\"$arg\"; fi\n"
            "  PREV=\"$arg\"\n"
            "done\n"
            "cat >/dev/null\n"
            "if [[ -n \"$HDR_FILE\" ]]; then\n"
            "  printf 'HTTP/2 200 \\r\\ncontent-type: text/event-stream\\r\\n\\r\\n' > \"$HDR_FILE\"\n"
            "fi\n"
            "printf 'data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"H12_CURL_OK\"},\"finish_reason\":\"stop\"}]}\\n\\n'\n"
            "printf 'data: [DONE]\\n\\n'\n",
            true);

        const char* orig_path = std::getenv("PATH");
        ScopedEnvVar path_guard("PATH", tmp.dir.string() + ":" + (orig_path ? orig_path : "/usr/bin:/bin"));
        ScopedEnvVar or_key("OPENROUTER_API_KEY", "sk-or-h12");

        wh::AccountProfile prof;
        prof.id          = "or-h12";
        prof.kind        = wh::ProfileKind::OpenRouter;
        prof.api_key_env = "OPENROUTER_API_KEY";

        wh::OpenRouterProvider prov(prof);
        wh::Message u; u.role = wh::Role::User; u.content = "Check curl flags";
        std::string out, err;
        bool ok = prov.stream_chat(
            {u}, {}, wh::HarnessConfig{},
            [&](const wh::ProviderChunk& c) { out += c.content_delta; },
            err);
        CHECK(ok);
        CHECK(out == "H12_CURL_OK");

        std::ifstream ifs(argv_file);
        std::string argv_line;
        std::getline(ifs, argv_line);
        CHECK(argv_line.find("--connect-timeout 30") != std::string::npos);
        CHECK(argv_line.find("--speed-time 120") != std::string::npos);
        CHECK(argv_line.find("--speed-limit 1") != std::string::npos);
        CHECK(argv_line.find("--max-time 1800") != std::string::npos);
    }
}

} // namespace

int main() {
    test_types_defaults_and_max_output_tokens();
    test_gemini_35_multiturn_thought_signature_and_grouped_tools();
    test_http_error_body_exposure_and_no_retry_on_4xx();
    test_http_429_retry_with_retry_after();
    test_http_503_retry_and_exhaustion();
    test_h5_wire_tool_arg_sanitization();
    test_h6_preserve_truncated_tool_calls_all_providers();
    test_h11_parallel_sse_tool_calls_repeated_index();
    test_h12_inactivity_sse_timeout_5xx_and_http_date_retry_after();

    std::cout << "\n======================================================\n"
              << "P0 Cloud HTTP & Gemini 3.5+ Multi-Turn Tests: "
              << g_passed << " passed, " << g_failed << " failed\n"
              << "======================================================\n";
    return g_failed == 0 ? 0 : 1;
}
