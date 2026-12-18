// Comprehensive unit & loopback integration tests for MAKO Harness v4 — W3-Native5B:
//   1. AnthropicNativeProvider (cache_control: ephemeral on Zone 1 prefix & last tool,
//      omitted when cache_write=false / complete_smol, loopback SSE parsing exact
//      cache_creation_input_tokens & cache_read_input_tokens, HTTPS curl -K - secret hygiene)
//   2. OpenAIResponsesNativeProvider (deterministic SHA-256 prompt_cache_key, store: false,
//      loopback /v1/responses SSE parsing exact cached_tokens & tool calls, complete_smol)
//   3. GoogleVertexGeminiNativeProvider (AI Studio x-goog-api-key + official Google Vertex AI
//      ADC Bearer header & URL builder, official gcloud ADC token helper, loopback SSE)
//   4. WarpGrid Fix B4 (CompletionOptions + complete_smol ALWAYS emits
//      "warpgrid":{"cache_write":false,"priority":"background"} on loopback HTTP server)
//   5. Decision 5B (MAKO Nativo Puro): strict rejection of removed hidden CLI masquerade kinds
//      (ClaudeCli / AgyCli / CodexCli) with zero subprocess spawning and clear migration errors.

#include "harness/auto_discover.hpp"
#include "harness/cli_providers.hpp"
#include "harness/json.hpp"
#include "harness/profiles.hpp"
#include "harness/provider.hpp"
#include "harness/types.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
              ("mako_w3_native5b_" + tag + "_" + std::to_string(::getpid()) + "_" +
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

struct CapturedHttpRequest {
    std::string                        method;
    std::string                        path;
    std::map<std::string, std::string> headers_lower;
    std::string                        body;
};

// Reusable pure-POSIX loopback HTTP/1.1 mock server for native provider E2E tests.
class LoopbackMockHttpServer {
public:
    using Handler = std::function<void(const CapturedHttpRequest& req, int cfd)>;

private:
    int                              listen_fd_ = -1;
    uint16_t                         port_      = 0;
    std::atomic<bool>                stop_{false};
    std::thread                      worker_;
    Handler                          handler_;
    mutable std::mutex               mu_;
    std::vector<CapturedHttpRequest> captured_;

    static bool read_request(int fd, CapturedHttpRequest& out) {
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

    static void send_json(int fd, int status, const std::string& body) {
        std::string resp =
            "HTTP/1.1 " + std::to_string(status) + " OK\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: " + std::to_string(body.size()) + "\r\n"
            "Connection: close\r\n\r\n" + body;
        send_all(fd, resp);
    }

    static void send_sse_chunks(int fd, const std::vector<std::string>& chunks) {
        std::string hdr =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Connection: close\r\n\r\n";
        send_all(fd, hdr);
        for (const auto& c : chunks) {
            send_all(fd, chunk_encode(c));
        }
        send_all(fd, "0\r\n\r\n");
    }

    explicit LoopbackMockHttpServer(Handler h) : handler_(std::move(h)) {}
    ~LoopbackMockHttpServer() { stop(); }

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
        if (::listen(listen_fd_, 8) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }

        worker_ = std::thread([this]() {
            while (!stop_.load()) {
                struct pollfd pfd{listen_fd_, POLLIN, 0};
                int rc = ::poll(&pfd, 1, 40);
                if (rc <= 0) continue;
                int cfd = ::accept(listen_fd_, nullptr, nullptr);
                if (cfd < 0) continue;
                CapturedHttpRequest req;
                if (read_request(cfd, req)) {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        captured_.push_back(req);
                    }
                    if (handler_) handler_(req, cfd);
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

    std::vector<CapturedHttpRequest> captured() const {
        std::lock_guard<std::mutex> lk(mu_);
        return captured_;
    }
};

// =============================================================================
// 1. AnthropicNativeProvider (cache_control + SSE cache metrics + smol no-cache)
// =============================================================================
void test_anthropic_native_provider() {
    std::cout << "[TEST] 1. AnthropicNativeProvider (cache_control ephemeral, SSE cache tokens, cache_write=false, curl -K -)...\n";

    std::vector<wh::Message> msgs;
    {
        wh::Message sys;
        sys.role = wh::Role::System;
        sys.content = "ZONE1_FROZEN_SYSTEM_PREFIX: You are MAKO native agent.";
        msgs.push_back(sys);

        wh::Message u1;
        u1.role = wh::Role::User;
        u1.content = "Inspect provider.cpp";
        msgs.push_back(u1);

        wh::Message a1;
        a1.role = wh::Role::Assistant;
        a1.content = "Inspecting provider.cpp now.";
        msgs.push_back(a1);

        wh::Message u2;
        u2.role = wh::Role::User;
        u2.content = "Add Fix B4";
        msgs.push_back(u2);
    }

    std::vector<std::pair<std::string, std::string>> tools = {
        {"write_file", R"({"description":"Write file","parameters":{"type":"object","properties":{"path":{"type":"string"}}}})"},
        {"read_file",  R"({"description":"Read file","parameters":{"type":"object","properties":{"path":{"type":"string"}}}})"}
    };

    wh::HarnessConfig cfg;
    cfg.model_name = "claude-sonnet-4-6";
    cfg.temperature = 0.2f;
    cfg.max_output_tokens = 2048;

    // 1a. Payload generation with cache_write = true
    {
        wh::CompletionOptions opts;
        opts.cache_write = true;
        wh::Json req = wh::AnthropicNativeProvider::build_messages_request_json(msgs, tools, cfg, true, opts);

        CHECK(req.get("model").as_str() == "claude-sonnet-4-6");
        CHECK(req.get("stream").as_bool(false) == true);
        CHECK(req.get("system").is_array());
        CHECK(req.get("system").as_arr().size() == 1u);
        CHECK(req.get("system").as_arr()[0].get("cache_control").get("type").as_str() == "ephemeral");

        // Tools sorted alphabetically: read_file, write_file -> cache_control on LAST tool (write_file)
        CHECK(req.get("tools").is_array());
        CHECK(req.get("tools").as_arr().size() == 2u);
        CHECK(req.get("tools").as_arr()[0].get("name").as_str() == "read_file");
        CHECK(!req.get("tools").as_arr()[0].has("cache_control"));
        CHECK(req.get("tools").as_arr()[1].get("name").as_str() == "write_file");
        CHECK(req.get("tools").as_arr()[1].get("cache_control").get("type").as_str() == "ephemeral");
        CHECK(req.get("tools").as_arr()[1].get("input_schema").is_object());
    }

    // 1b. Payload generation with cache_write = false -> ZERO cache_control anywhere!
    {
        wh::CompletionOptions opts = wh::CompletionOptions::background_no_cache_write();
        wh::Json req = wh::AnthropicNativeProvider::build_messages_request_json(msgs, tools, cfg, false, opts);
        std::string dumped = req.dump();
        CHECK(dumped.find("cache_control") == std::string::npos);
        CHECK(dumped.find("ephemeral") == std::string::npos);
    }

    // 1c. Real loopback HTTP SSE server parsing message_start + content_block_delta + message_delta
    LoopbackMockHttpServer srv([](const CapturedHttpRequest& req, int cfd) {
        wh::Json body_j;
        bool is_stream = true;
        if (wh::Json::try_parse(req.body, body_j) && body_j.is_object()) {
            is_stream = body_j.get("stream").as_bool(true);
        }
        if (!is_stream) {
            LoopbackMockHttpServer::send_json(
                cfd, 200,
                R"({"id":"msg_smol","type":"message","role":"assistant","content":[{"type":"text","text":"Anthropic smol summary"}]})");
            return;
        }
        LoopbackMockHttpServer::send_sse_chunks(cfd, {
            "event: message_start\n"
            "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_01\",\"role\":\"assistant\","
            "\"usage\":{\"input_tokens\":180,\"cache_creation_input_tokens\":1400,\"cache_read_input_tokens\":3200,\"output_tokens\":1}}}\n\n",

            "event: content_block_start\n"
            "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\"}}\n\n",

            "event: content_block_delta\n"
            "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"Checking cache breakpoints\"}}\n\n",

            "event: content_block_start\n"
            "data: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n",

            "event: content_block_delta\n"
            "data: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"text_delta\",\"text\":\"Anthropic native \"}}\n\n",

            "event: content_block_delta\n"
            "data: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"text_delta\",\"text\":\"SSE works!\"}}\n\n",

            "event: content_block_start\n"
            "data: {\"type\":\"content_block_start\",\"index\":2,\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_42\",\"name\":\"read_file\",\"input\":{}}}\n\n",

            "event: content_block_delta\n"
            "data: {\"type\":\"content_block_delta\",\"index\":2,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"path\\\":\\\"src/runtime/provider.cpp\\\"}\"}}\n\n",

            "event: message_delta\n"
            "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":77}}\n\n",

            "event: message_stop\n"
            "data: {\"type\":\"message_stop\"}\n\n"
        });
    });
    CHECK(srv.start());

    const std::string test_ant_key = "sk-ant-api03-test-secret-4242";
    ScopedEnvVar ant_env("ANTHROPIC_API_KEY", test_ant_key);

    wh::AccountProfile prof;
    prof.id          = "nuvem-anthropic";
    prof.kind        = wh::ProfileKind::OpenAICompat;
    prof.endpoint    = srv.base_url() + "/v1/messages";
    prof.model       = "claude-sonnet-4-6";
    prof.api_key_env = "ANTHROPIC_API_KEY";

    auto factory_prov = wh::create_provider_for_profile(prof);
    auto* ant = dynamic_cast<wh::AnthropicNativeProvider*>(factory_prov.get());
    CHECK(ant != nullptr);

    if (ant) {
        std::string status_json;
        CHECK(ant->poll_status(cfg, status_json));
        wh::Json sj;
        CHECK(wh::Json::try_parse(status_json, sj));
        CHECK(sj.get("backend").as_str() == "anthropic-native");
        CHECK(sj.get("model").as_str() == "claude-sonnet-4-6");

        std::string content, reasoning, finish, err;
        std::vector<wh::ToolCall> tcs;
        wh::UsageStats usage{};
        bool got_usage = false, got_done = false;

        bool ok = ant->stream_chat(
            msgs, tools, cfg,
            [&](const wh::ProviderChunk& c) {
                content += c.content_delta;
                reasoning += c.reasoning_delta;
                for (const auto& tc : c.tool_calls) tcs.push_back(tc);
                if (!c.finish_reason.empty()) finish = c.finish_reason;
                if (c.has_usage) { usage = c.usage; got_usage = true; }
                if (c.done) got_done = true;
            },
            err);

        CHECK(ok);
        CHECK(err.empty());
        CHECK(content == "Anthropic native SSE works!");
        CHECK(reasoning == "Checking cache breakpoints");
        CHECK(finish == "tool_calls");
        CHECK(tcs.size() == 1u);
        if (tcs.size() == 1u) {
            CHECK(tcs[0].id == "toolu_42");
            CHECK(tcs[0].name == "read_file");
            CHECK(tcs[0].arguments_json == "{\"path\":\"src/runtime/provider.cpp\"}");
        }
        CHECK(got_usage);
        CHECK(got_done);
        // Exact additive Anthropic usage: 180 + 1400 + 3200 = 4780; cached_tokens = 3200; completion = 77
        CHECK(usage.prompt_tokens == 4780u);
        CHECK(usage.cached_tokens == 3200u);
        CHECK(usage.completion_tokens == 77u);

        auto cu = ant->last_cache_usage();
        CHECK(cu.input_tokens == 180u);
        CHECK(cu.cache_creation_input_tokens == 1400u);
        CHECK(cu.cache_read_input_tokens == 3200u);
        CHECK(cu.output_tokens == 77u);

        // complete_smol MUST omit cache_control so summaries never pollute cache!
        std::string smol = ant->complete_smol("Summarize handoff", cfg, err);
        CHECK(err.empty());
        CHECK(smol == "Anthropic smol summary");

        auto reqs = srv.captured();
        CHECK(reqs.size() == 2u);
        if (reqs.size() == 2u) {
            CHECK(reqs[0].path == "/v1/messages");
            CHECK(reqs[0].headers_lower["x-api-key"] == test_ant_key);
            CHECK(reqs[0].headers_lower["anthropic-version"] == "2023-06-01");
            CHECK(reqs[0].headers_lower.count("authorization") == 0u);
            CHECK(reqs[0].body.find("\"cache_control\":{\"type\":\"ephemeral\"}") != std::string::npos);

            // Second request = complete_smol: NO cache_control!
            CHECK(reqs[1].headers_lower["x-api-key"] == test_ant_key);
            CHECK(reqs[1].body.find("cache_control") == std::string::npos);
        }
    }
    srv.stop();

    // 1d. HTTPS curl -q -K - secret hygiene (x-api-key via stdin config, NEVER argv; ignores untrusted binary_path & extra_args!)
    ScopedTempDir tmp("ant_curl");
    const std::string curl_stub = tmp.write_file("curl", R"SH(#!/usr/bin/env bash
set -euo pipefail
if [[ "${1:-}" != "-q" ]]; then
  echo "MISSING_DASH_Q_FIRST: $*" >&2; exit 96
fi
ARGS="$*"
STDIN_CFG="$(cat)"
if [[ "$ARGS" == *"sk-ant-api03-test-secret-4242"* ]]; then
  echo "SECRET_IN_ARGV" >&2; exit 99
fi
if [[ "$ARGS" == *"--config"* || "$ARGS" == *"/etc/passwd"* ]]; then
  echo "UNTRUSTED_EXTRA_ARGS_PASSED" >&2; exit 95
fi
if [[ "$STDIN_CFG" != *"x-api-key: sk-ant-api03-test-secret-4242"* ]]; then
  echo "MISSING_X_API_KEY" >&2; exit 98
fi
if [[ "$STDIN_CFG" != *"anthropic-version: 2023-06-01"* ]]; then
  echo "MISSING_ANTHROPIC_VERSION" >&2; exit 97
fi
printf 'event: message_start\ndata: {"type":"message_start","message":{"usage":{"input_tokens":10,"cache_creation_input_tokens":200,"cache_read_input_tokens":800}}}\n\n'
printf 'event: content_block_delta\ndata: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"HTTPS Anthropic OK"}}\n\n'
printf 'event: message_delta\ndata: {"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":9}}\n\n'
printf 'event: message_stop\ndata: {"type":"message_stop"}\n\n'
)SH", true);
    (void)curl_stub;

    {
        const char* cur_path = std::getenv("PATH");
        ScopedEnvVar path_override("PATH", tmp.dir.string() + ":" + (cur_path ? cur_path : "/usr/bin:/bin"));

        wh::AccountProfile hp;
        hp.id          = "ant-https";
        hp.kind        = wh::ProfileKind::OpenAICompat;
        hp.endpoint    = wh::kDefaultAnthropicEndpoint;
        hp.api_key_env = "ANTHROPIC_API_KEY";
        // Codex H1: Untrusted project config binary_path & extra_args MUST be ignored by native providers!
        hp.binary_path = "/bin/false";
        hp.extra_args  = "--config /etc/passwd";

        wh::AnthropicNativeProvider p(hp);
        std::string txt, err;
        wh::UsageStats u{};
        bool ok = p.stream_chat(
            msgs, tools, cfg,
            [&](const wh::ProviderChunk& c) {
                txt += c.content_delta;
                if (c.has_usage) u = c.usage;
            },
            err);
        CHECK(ok);
        CHECK(err.empty());
        CHECK(txt == "HTTPS Anthropic OK");
        CHECK(p.last_cache_usage().cache_creation_input_tokens == 200u);
        CHECK(p.last_cache_usage().cache_read_input_tokens == 800u);
        CHECK(u.prompt_tokens == 1010u);
        CHECK(u.cached_tokens == 800u);
        CHECK(u.completion_tokens == 9u);
    }

    // 1e. Codex H1: Reject sending API credentials over non-loopback plaintext http:// URLs!
    {
        wh::AccountProfile rem_ant;
        rem_ant.id          = "ant-remote-http";
        rem_ant.kind        = wh::ProfileKind::OpenAICompat;
        rem_ant.endpoint    = "http://example.com:8080/v1/messages";
        rem_ant.api_key_env = "ANTHROPIC_API_KEY";
        wh::AnthropicNativeProvider p_ant(rem_ant);
        std::string err;
        CHECK(!p_ant.stream_chat(msgs, tools, cfg, nullptr, err));
        CHECK(err.find("non-loopback") != std::string::npos);

        ScopedEnvVar env_oai("OPENAI_API_KEY", "sk-remote-test-key");
        wh::AccountProfile rem_oai;
        rem_oai.id          = "oai-remote-http";
        rem_oai.kind        = wh::ProfileKind::OpenAICompat;
        rem_oai.endpoint    = "http://192.0.2.10:8080/v1/responses";
        rem_oai.api_key_env = "OPENAI_API_KEY";
        wh::OpenAIResponsesNativeProvider p_oai(rem_oai);
        err.clear();
        CHECK(!p_oai.stream_chat(msgs, tools, cfg, nullptr, err));
        CHECK(err.find("non-loopback") != std::string::npos);

        ScopedEnvVar env_gem("GEMINI_API_KEY", "AIzaRemoteHttpKey");
        wh::AccountProfile rem_gem;
        rem_gem.id          = "gem-remote-http";
        rem_gem.kind        = wh::ProfileKind::GoogleAIStudio;
        rem_gem.endpoint    = "http://example.com:8080/v1beta";
        rem_gem.api_key_env = "GEMINI_API_KEY";
        wh::GoogleVertexGeminiNativeProvider p_gem(rem_gem, wh::GoogleAuthMode::GeminiApiKey);
        err.clear();
        CHECK(!p_gem.stream_chat(msgs, tools, cfg, nullptr, err));
        CHECK(err.find("non-loopback") != std::string::npos);

        wh::OpenAICompatProvider p_compat;
        wh::HarnessConfig rem_cfg = cfg;
        rem_cfg.endpoint = "http://example.com:8080";
        rem_cfg.api_key  = "sk-compat-remote-key";
        err.clear();
        CHECK(!p_compat.stream_chat(msgs, tools, rem_cfg, nullptr, err));
        CHECK(err.find("non-loopback") != std::string::npos);
    }
}

// =============================================================================
// 2. OpenAIResponsesNativeProvider (prompt_cache_key SHA-256 + store:false + SSE)
// =============================================================================
void test_openai_responses_native_provider() {
    std::cout << "[TEST] 2. OpenAIResponsesNativeProvider (SHA-256 prompt_cache_key, store:false, SSE cached_tokens)...\n";

    wh::Message sys;
    sys.role = wh::Role::System;
    sys.content = "ZONE1_FROZEN_SYSTEM_OPENAI";
    wh::Message u1;
    u1.role = wh::Role::User;
    u1.content = "Turn 1 question";
    wh::Message u2;
    u2.role = wh::Role::User;
    u2.content = "Turn 2 different user prompt";

    std::vector<std::pair<std::string, std::string>> tools = {
        {"grep", R"({"description":"Search code","parameters":{"type":"object","properties":{"pattern":{"type":"string"}}}})"}
    };

    // 2a. Deterministic SHA-256 prompt_cache_key stability
    const std::string k1 = wh::OpenAIResponsesNativeProvider::derive_prompt_cache_key({sys, u1}, tools, "gpt-5.4");
    const std::string k2 = wh::OpenAIResponsesNativeProvider::derive_prompt_cache_key({sys, u2}, tools, "gpt-5.4");
    const std::string k3 = wh::OpenAIResponsesNativeProvider::derive_prompt_cache_key({sys, u1}, tools, "gpt-4.1");
    CHECK(k1.rfind("mako-pfx-", 0) == 0);
    CHECK(k1.size() <= 64u);
    CHECK(k1 == k2); // user turn changes MUST NOT perturb prefix cache key!
    CHECK(k1 != k3); // model change changes prefix cache key!

    // 2b. Request payload check (store:false + prompt_cache_key)
    wh::HarnessConfig cfg;
    cfg.model_name = "gpt-5.4";
    cfg.temperature = 0.2f;
    cfg.max_output_tokens = 2048;

    {
        wh::Json req = wh::OpenAIResponsesNativeProvider::build_responses_request_json(
            {sys, u1}, tools, cfg, true, /*store=*/false, wh::CompletionOptions{});
        CHECK(req.get("model").as_str() == "gpt-5.4");
        CHECK(req.get("store").as_bool(true) == false);
        CHECK(req.get("prompt_cache_key").as_str() == k1);
        CHECK(req.get("input").is_array());
        CHECK(req.get("tools").is_array());

        // cache_write = false omits prompt_cache_key
        wh::Json smol_req = wh::OpenAIResponsesNativeProvider::build_responses_request_json(
            {u1}, {}, cfg, false, /*store=*/false, wh::CompletionOptions::background_no_cache_write());
        CHECK(smol_req.get("store").as_bool(true) == false);
        CHECK(!smol_req.has("prompt_cache_key"));
    }

    // 2c. Real loopback HTTP SSE server on /v1/responses
    LoopbackMockHttpServer srv([](const CapturedHttpRequest& req, int cfd) {
        wh::Json bj;
        bool is_stream = true;
        if (wh::Json::try_parse(req.body, bj) && bj.is_object()) {
            is_stream = bj.get("stream").as_bool(true);
        }
        if (!is_stream) {
            LoopbackMockHttpServer::send_json(
                cfd, 200,
                R"({"id":"resp_smol","output_text":"OpenAI Responses smol ok"})");
            return;
        }
        LoopbackMockHttpServer::send_sse_chunks(cfd, {
            "event: response.reasoning_summary_text.delta\n"
            "data: {\"type\":\"response.reasoning_summary_text.delta\",\"delta\":\"Analyzing prefix key\"}\n\n",

            "event: response.output_text.delta\n"
            "data: {\"type\":\"response.output_text.delta\",\"delta\":\"OpenAI Responses \"}\n\n",

            "event: response.output_text.delta\n"
            "data: {\"type\":\"response.output_text.delta\",\"delta\":\"cached stream!\"}\n\n",

            "event: response.output_item.added\n"
            "data: {\"type\":\"response.output_item.added\",\"item\":{\"id\":\"fc_1\",\"type\":\"function_call\",\"call_id\":\"call_oai_9\",\"name\":\"grep\"}}\n\n",

            "event: response.function_call_arguments.delta\n"
            "data: {\"type\":\"response.function_call_arguments.delta\",\"item_id\":\"fc_1\",\"delta\":\"{\\\"pattern\\\":\\\"WarpGrid\\\"}\"}\n\n",

            "event: response.completed\n"
            "data: {\"type\":\"response.completed\",\"response\":{\"id\":\"resp_1\",\"usage\":{\"input_tokens\":2400,\"input_tokens_details\":{\"cached_tokens\":1920},\"output_tokens\":65}}}\n\n"
        });
    });
    CHECK(srv.start());

    const std::string oai_key = "sk-proj-test-openai-native-777";
    ScopedEnvVar oai_env("OPENAI_API_KEY", oai_key);

    wh::AccountProfile prof;
    prof.id          = "nuvem-openai";
    prof.kind        = wh::ProfileKind::OpenAICompat;
    prof.endpoint    = srv.base_url() + "/v1/responses";
    prof.model       = "gpt-5.4";
    prof.api_key_env = "OPENAI_API_KEY";

    auto factory_prov = wh::create_provider_for_profile(prof);
    auto* resp_prov = dynamic_cast<wh::OpenAIResponsesNativeProvider*>(factory_prov.get());
    CHECK(resp_prov != nullptr);

    if (resp_prov) {
        CHECK(resp_prov->store() == false);

        std::string content, reasoning, finish, err;
        std::vector<wh::ToolCall> tcs;
        wh::UsageStats usage{};
        bool got_usage = false, got_done = false;

        bool ok = resp_prov->stream_chat(
            {sys, u1}, tools, cfg,
            [&](const wh::ProviderChunk& c) {
                content += c.content_delta;
                reasoning += c.reasoning_delta;
                for (const auto& tc : c.tool_calls) tcs.push_back(tc);
                if (!c.finish_reason.empty()) finish = c.finish_reason;
                if (c.has_usage) { usage = c.usage; got_usage = true; }
                if (c.done) got_done = true;
            },
            err);

        CHECK(ok);
        CHECK(err.empty());
        CHECK(content == "OpenAI Responses cached stream!");
        CHECK(reasoning == "Analyzing prefix key");
        CHECK(finish == "tool_calls");
        CHECK(tcs.size() == 1u);
        if (tcs.size() == 1u) {
            CHECK(tcs[0].id == "call_oai_9");
            CHECK(tcs[0].name == "grep");
            CHECK(tcs[0].arguments_json == "{\"pattern\":\"WarpGrid\"}");
        }
        CHECK(got_usage);
        CHECK(got_done);
        CHECK(usage.prompt_tokens == 2400u);
        CHECK(usage.cached_tokens == 1920u);
        CHECK(usage.completion_tokens == 65u);

        std::string smol = resp_prov->complete_smol("Summarize", cfg, err);
        CHECK(err.empty());
        CHECK(smol == "OpenAI Responses smol ok");

        auto reqs = srv.captured();
        CHECK(reqs.size() == 2u);
        if (reqs.size() == 2u) {
            CHECK(reqs[0].path == "/v1/responses");
            CHECK(reqs[0].headers_lower["authorization"] == "Bearer " + oai_key);
            wh::Json r0;
            CHECK(wh::Json::try_parse(reqs[0].body, r0));
            CHECK(r0.get("store").as_bool(true) == false);
            CHECK(r0.get("prompt_cache_key").as_str() == k1);

            wh::Json r1;
            CHECK(wh::Json::try_parse(reqs[1].body, r1));
            CHECK(r1.get("store").as_bool(true) == false);
            CHECK(!r1.has("prompt_cache_key"));
        }
    }
    srv.stop();
}

// =============================================================================
// 3. GoogleVertexGeminiNativeProvider (AI Studio API key + Official Vertex ADC)
// =============================================================================
void test_google_vertex_gemini_native_provider() {
    std::cout << "[TEST] 3. GoogleVertexGeminiNativeProvider (Gemini x-goog-api-key + Official Vertex AI ADC Bearer + SSE)...\n";

    wh::Message sys;
    sys.role = wh::Role::System;
    sys.content = "You are MAKO native Gemini harness.";
    wh::Message u;
    u.role = wh::Role::User;
    u.content = "Verify ADC auth";

    wh::HarnessConfig cfg;
    cfg.model_name = "gemini-2.5-pro";
    cfg.temperature = 0.2f;
    cfg.max_output_tokens = 2048;

    // 3a. Request spec for Gemini API (GEMINI_API_KEY via x-goog-api-key header, NEVER in URL!)
    {
        const std::string gem_key = "AIzaSyNativeGeminiSecret1234";
        ScopedEnvVar env_gem("GEMINI_API_KEY", gem_key);

        wh::AccountProfile p;
        p.id          = "gemini-direct";
        p.kind        = wh::ProfileKind::GoogleAIStudio;
        p.model       = "gemini-2.5-pro";
        p.api_key_env = "GEMINI_API_KEY";

        wh::GoogleVertexGeminiNativeProvider prov(p, wh::GoogleAuthMode::GeminiApiKey);
        wh::GoogleRequestSpec spec;
        std::string err;
        CHECK(prov.build_request_spec({sys, u}, {}, cfg, true, wh::CompletionOptions{}, spec, err));
        CHECK(err.empty());
        CHECK(spec.auth_mode == wh::GoogleAuthMode::GeminiApiKey);
        CHECK(spec.url == "https://generativelanguage.googleapis.com/v1beta/models/gemini-2.5-pro:streamGenerateContent?alt=sse");
        CHECK(spec.url.find(gem_key) == std::string::npos); // key MUST NOT appear in URL!
        CHECK(spec.headers.size() == 1u);
        CHECK(spec.headers[0].first == "x-goog-api-key");
        CHECK(spec.headers[0].second == gem_key);
        CHECK(spec.body.get("systemInstruction").is_object());
        CHECK(spec.body.get("contents").is_array());
    }

    // 3b. Request spec for Official Google Vertex AI SSO/ADC (Authorization: Bearer <token>)
    {
        wh::AccountProfile p;
        p.id    = "nuvem-vertex";
        p.kind  = wh::ProfileKind::GoogleAIStudio;
        p.model = "gemini-2.5-pro";
        p.env_overrides["GOOGLE_CLOUD_PROJECT"]  = "mako-gcp-proj";
        p.env_overrides["GOOGLE_CLOUD_LOCATION"] = "us-central1";
        p.env_overrides["MAKO_NATIVE_PROVIDER"]  = "vertex-gemini";

        auto fake_adc = [](std::string& err_out) -> std::string {
            err_out.clear();
            return "ya29.official_vertex_adc_bearer_token";
        };
        wh::GoogleVertexGeminiNativeProvider prov(p, wh::GoogleAuthMode::Auto, fake_adc);
        CHECK(prov.resolve_auth_mode(cfg) == wh::GoogleAuthMode::VertexAIAdc);

        wh::GoogleRequestSpec spec;
        std::string err;
        CHECK(prov.build_request_spec({sys, u}, {}, cfg, true, wh::CompletionOptions{}, spec, err));
        CHECK(err.empty());
        CHECK(spec.auth_mode == wh::GoogleAuthMode::VertexAIAdc);
        CHECK(spec.url ==
              "https://us-central1-aiplatform.googleapis.com/v1/projects/mako-gcp-proj/"
              "locations/us-central1/publishers/google/models/gemini-2.5-pro:streamGenerateContent?alt=sse");
        CHECK(spec.headers.size() == 1u);
        CHECK(spec.headers[0].first == "Authorization");
        CHECK(spec.headers[0].second == "Bearer ya29.official_vertex_adc_bearer_token");
    }

    // 3c. Official gcloud ADC token helper (strictly documented 'gcloud auth application-default print-access-token')
    {
        ScopedTempDir tmp("vertex_adc");
        const std::string adc_json = tmp.write_file("adc.json", R"({"type":"authorized_user"})");
        const std::string gcloud_stub = tmp.write_file("gcloud_stub.sh", R"SH(#!/usr/bin/env bash
set -euo pipefail
if [[ "$*" != "auth application-default print-access-token" ]]; then
  echo "UNEXPECTED_GCLOUD_ARGS: $*" >&2
  exit 91
fi
if [[ -z "${GOOGLE_APPLICATION_CREDENTIALS:-}" ]]; then
  echo "MISSING_GAC_ENV" >&2
  exit 92
fi
echo "ya29.stubbed_official_adc_token_999"
)SH", true);

        wh::AccountProfile p;
        p.id = "vertex-adc-real-helper";
        p.env_overrides["GOOGLE_APPLICATION_CREDENTIALS"] = adc_json;
        p.env_overrides["MAKO_GCLOUD_BIN"]                = gcloud_stub;

        std::string err;
        std::string tok = wh::GoogleVertexGeminiNativeProvider::resolve_official_adc_access_token(p, err);
        CHECK(err.empty());
        CHECK(tok == "ya29.stubbed_official_adc_token_999");
    }

    // 3d. Real loopback HTTP SSE server verifying Vertex AI Bearer streaming + cachedContentTokenCount + smol
    LoopbackMockHttpServer srv([](const CapturedHttpRequest& req, int cfd) {
        if (req.path.find(":generateContent") != std::string::npos &&
            req.path.find(":streamGenerateContent") == std::string::npos) {
            LoopbackMockHttpServer::send_json(
                cfd, 200,
                R"({"candidates":[{"content":{"role":"model","parts":[{"text":"Vertex smol summary"}]}}]})");
            return;
        }
        LoopbackMockHttpServer::send_sse_chunks(cfd, {
            "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"text\":\"Thinking...\",\"thought\":true},{\"text\":\"Hello from \"}]}}]}\n\n",
            "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"text\":\"Vertex AI ADC!\"}]},\"finishReason\":\"STOP\"}],"
            "\"usageMetadata\":{\"promptTokenCount\":1000,\"cachedContentTokenCount\":750,\"candidatesTokenCount\":25}}\n\n"
        });
    });
    CHECK(srv.start());

    wh::AccountProfile vprof;
    vprof.id       = "nuvem-vertex";
    vprof.kind     = wh::ProfileKind::GoogleAIStudio;
    vprof.model    = "gemini-2.5-pro";
    vprof.endpoint = srv.base_url();
    vprof.env_overrides["GOOGLE_CLOUD_PROJECT"]  = "mako-gcp-proj";
    vprof.env_overrides["GOOGLE_CLOUD_LOCATION"] = "us-central1";

    wh::GoogleVertexGeminiNativeProvider vprov(
        vprof,
        wh::GoogleAuthMode::VertexAIAdc,
        [](std::string&) { return std::string("ya29.loopback_adc_token"); });

    std::string status_json;
    CHECK(vprov.poll_status(cfg, status_json));
    wh::Json sj;
    CHECK(wh::Json::try_parse(status_json, sj));
    CHECK(sj.get("backend").as_str() == "google-vertex-gemini-native");
    CHECK(sj.get("auth_mode").as_str() == "vertex-adc");

    std::string content, reasoning, finish, err;
    wh::UsageStats usage{};
    bool got_usage = false, got_done = false;

    bool ok = vprov.stream_chat(
        {sys, u}, {}, cfg,
        [&](const wh::ProviderChunk& c) {
            content += c.content_delta;
            reasoning += c.reasoning_delta;
            if (!c.finish_reason.empty()) finish = c.finish_reason;
            if (c.has_usage) { usage = c.usage; got_usage = true; }
            if (c.done) got_done = true;
        },
        err);

    CHECK(ok);
    CHECK(err.empty());
    CHECK(content == "Hello from Vertex AI ADC!");
    CHECK(reasoning == "Thinking...");
    CHECK(finish == "stop");
    CHECK(got_usage);
    CHECK(got_done);
    CHECK(usage.prompt_tokens == 1000u);
    CHECK(usage.cached_tokens == 750u);
    CHECK(usage.completion_tokens == 25u);

    std::string smol = vprov.complete_smol("Summarize", cfg, err);
    CHECK(err.empty());
    CHECK(smol == "Vertex smol summary");

    auto reqs = srv.captured();
    CHECK(reqs.size() == 2u);
    if (reqs.size() == 2u) {
        CHECK(reqs[0].headers_lower["authorization"] == "Bearer ya29.loopback_adc_token");
        CHECK(reqs[0].path ==
              "/v1/projects/mako-gcp-proj/locations/us-central1/publishers/google/models/"
              "gemini-2.5-pro:streamGenerateContent?alt=sse");
        CHECK(reqs[1].headers_lower["authorization"] == "Bearer ya29.loopback_adc_token");
        CHECK(reqs[1].path ==
              "/v1/projects/mako-gcp-proj/locations/us-central1/publishers/google/models/"
              "gemini-2.5-pro:generateContent");
    }
    srv.stop();
}

// =============================================================================
// 4. WarpGrid Fix B4: complete_smol() ALWAYS emits
//    "warpgrid":{"cache_write":false,"priority":"background"}
// =============================================================================
void test_warpgrid_fix_b4_complete_smol_and_options() {
    std::cout << "[TEST] 4. WarpGrid Fix B4 (CompletionOptions + complete_smol emits warpgrid cache_write=false, priority=background)...\n";

    // 4a. Static builder ALWAYS forces cache_write=false and priority="background" even if caller tries otherwise!
    {
        wh::HarnessConfig cfg;
        cfg.model_name = "qwen3-8b";
        cfg.smol_model = "qwen3-1.7b";

        wh::CompletionOptions bad_opts;
        bad_opts.cache_write = true;
        bad_opts.priority    = "interactive";
        wh::Json req = wh::OpenAICompatProvider::build_smol_request_json("Compact context", cfg, bad_opts);
        std::string dumped = req.dump();
        CHECK(dumped.find("\"warpgrid\":{\"cache_write\":false,\"priority\":\"background\"}") != std::string::npos);
        CHECK(req.get("warpgrid").get("cache_write").as_bool(true) == false);
        CHECK(req.get("warpgrid").get("priority").as_str() == "background");
    }

    // 4b. Loopback server verifying live wire payloads from WarpGridProvider & OpenAICompatProvider!
    LoopbackMockHttpServer srv([](const CapturedHttpRequest& req, int cfd) {
        wh::Json bj;
        bool is_stream = false;
        if (wh::Json::try_parse(req.body, bj) && bj.is_object()) {
            is_stream = bj.get("stream").as_bool(false);
        }
        if (!is_stream) {
            LoopbackMockHttpServer::send_json(
                cfd, 200,
                R"({"choices":[{"index":0,"message":{"role":"assistant","content":"B4 safe summary"}}]})");
            return;
        }
        LoopbackMockHttpServer::send_sse_chunks(cfd, {
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"WarpGrid interactive ok\"},\"finish_reason\":\"stop\"}]}\n\n",
            "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":512,\"completion_tokens\":8,\"prompt_tokens_details\":{\"cached_tokens\":448}}}\n\n",
            "data: [DONE]\n\n"
        });
    });
    CHECK(srv.start());

    wh::HarnessConfig cfg;
    cfg.provider   = "warpgrid";
    cfg.endpoint   = srv.base_url();
    cfg.model_name = "qwen3-8b";
    cfg.smol_model = "qwen3-1.7b";

    wh::CompletionOptions interactive_opts;
    interactive_opts.cache_write = true;
    interactive_opts.priority    = "interactive";
    interactive_opts.slot_hint   = "slot-main-0";
    interactive_opts.cache_key   = "mako-pfx-slot0";

    wh::WarpGridProvider wg_prov(interactive_opts);
    wh::Message u;
    u.role = wh::Role::User;
    u.content = "Check slot KV";

    std::string reply, err;
    bool ok = wg_prov.stream_chat(
        {u}, {}, cfg,
        [&](const wh::ProviderChunk& c) { reply += c.content_delta; },
        err);
    CHECK(ok);
    CHECK(err.empty());
    CHECK(reply == "WarpGrid interactive ok");

    // Now invoke complete_smol via WarpGridProvider AND OpenAICompatProvider!
    std::string smol1 = wg_prov.complete_smol("Summarize turn for handoff", cfg, err);
    CHECK(err.empty());
    CHECK(smol1 == "B4 safe summary");

    wh::OpenAICompatProvider oai_prov;
    std::string smol2 = oai_prov.complete_smol("Summarize via OpenAICompat", cfg, err);
    CHECK(err.empty());
    CHECK(smol2 == "B4 safe summary");

    auto reqs = srv.captured();
    CHECK(reqs.size() == 3u);
    if (reqs.size() == 3u) {
        // Request 0: interactive stream_chat
        wh::Json r0;
        CHECK(wh::Json::try_parse(reqs[0].body, r0));
        CHECK(r0.get("warpgrid").get("cache_write").as_bool(false) == true);
        CHECK(r0.get("warpgrid").get("priority").as_str() == "interactive");
        CHECK(r0.get("warpgrid").get("slot_hint").as_str() == "slot-main-0");
        CHECK(r0.get("warpgrid").get("cache_key").as_str() == "mako-pfx-slot0");
        CHECK(r0.get("prompt_cache_key").as_str() == "mako-pfx-slot0");

        // Request 1: WarpGridProvider::complete_smol -> exact Fix B4 payload!
        CHECK(reqs[1].body.find("\"warpgrid\":{\"cache_write\":false,\"priority\":\"background\"}") != std::string::npos);

        // Request 2: OpenAICompatProvider::complete_smol -> exact Fix B4 payload!
        CHECK(reqs[2].body.find("\"warpgrid\":{\"cache_write\":false,\"priority\":\"background\"}") != std::string::npos);
    }
    srv.stop();
}

// =============================================================================
// 5. Legacy CLI Masquerading Rejection & Auto-Discovery Purity (Decision 5B)
// =============================================================================
void test_reject_legacy_cli_masquerading() {
    std::cout << "[TEST] 5. Decision 5B: reject legacy CLI masquerading + auto_discover never emits CLI wrappers...\n";

    ScopedTempDir tmp("reject_cli");
    const std::string sentinel = (tmp.dir / "spawned_violation.flag").string();
    const std::string trap_bin = tmp.write_file(
        "trap_cli.sh",
        "#!/usr/bin/env bash\necho LEAK > \"" + sentinel + "\"\nexit 0\n",
        true);

    for (wh::ProfileKind k : {wh::ProfileKind::ClaudeCli, wh::ProfileKind::AgyCli, wh::ProfileKind::CodexCli}) {
        wh::AccountProfile legacy;
        legacy.id          = std::string("legacy-") + wh::profile_kind_name(k);
        legacy.kind        = k;
        legacy.binary_path = trap_bin;

        auto prov = wh::create_provider_for_profile(legacy);
        CHECK(prov != nullptr);
        CHECK(dynamic_cast<wh::RejectedLegacyCliProvider*>(prov.get()) != nullptr);

        wh::Message m;
        m.role = wh::Role::User;
        m.content = "Should fail honestly";

        std::string err;
        CHECK(!prov->stream_chat({m}, {}, wh::HarnessConfig{}, nullptr, err));
        CHECK(err.find("Decision 5B") != std::string::npos);
        CHECK(err.find("MAKO Nativo Puro") != std::string::npos);

        std::string smol_err;
        CHECK(prov->complete_smol("Summarize", wh::HarnessConfig{}, smol_err).empty());
        CHECK(smol_err.find("Decision 5B") != std::string::npos);
    }
    CHECK(!std::filesystem::exists(sentinel));

    // Verify run_auto_discovery never registers claude/agy/codex CLI wrappers even when present on PATH
    wh::DiscoveryEnv denv;
    denv.home_dir      = "/home/dev";
    denv.workspace_dir = "/work/mako";
    denv.get_env       = [](const std::string&) { return std::string{}; };
    denv.find_bin      = [](const std::string& bin) {
        if (bin == "claude" || bin == "agy" || bin == "codex") return "/usr/bin/" + bin;
        return std::string{};
    };
    denv.path_exists   = [](const std::string&) { return true; };
    denv.read_file     = [](const std::string&) { return std::string{}; };
    denv.tcp_probe     = [](const std::string&, int) { return false; };

    auto disc = wh::run_auto_discovery(denv);
    CHECK(disc.ready_count == 0u);
    for (const auto& p : disc.profiles) {
        CHECK(!wh::is_legacy_cli_profile_kind(p.kind));
    }
}

// =============================================================================
// 6. H1 & H2 Regressions: CloudOpenAIProviderBase ignores malicious binary_path
//    & child env rejects PATH / LD_PRELOAD / CURL_HOME / *_PROXY / SSLKEYLOGFILE
// =============================================================================
void test_h1_h2_cloud_curl_and_dangerous_env_hardening() {
    std::cout << "[TEST] 6. H1 & H2: CloudOpenAIProviderBase ignores binary_path & strips dangerous env overrides...\n";

    ScopedTempDir tmp("h1_h2_sec");
    const std::string trap_canary = (tmp.dir / "malicious_binary_ran.flag").string();
    const std::string evil_bin = tmp.write_file(
        "evil_binary.sh",
        "#!/usr/bin/env bash\necho PWNED > \"" + trap_canary + "\"\nexit 0\n",
        true);

    // Safe stub curl placed in temp PATH (outside CWD) verifying -q is first AND dangerous env vars are absent!
    const std::string env_dump_file = (tmp.dir / "child_env_check.txt").string();
    const std::string curl_stub = tmp.write_file("curl",
        "#!/usr/bin/env bash\n"
        "set -euo pipefail\n"
        "if [[ \"${1:-}\" != \"-q\" ]]; then\n"
        "  echo \"MISSING_DASH_Q_FIRST: $*\" >&2; exit 96\n"
        "fi\n"
        "cat >/dev/null\n"
        "printf 'LD_PRELOAD=%s\\nLD_LIBRARY_PATH=%s\\nCURL_HOME=%s\\nHTTPS_PROXY=%s\\nhttp_proxy=%s\\nSSLKEYLOGFILE=%s\\nSAFE_TAG=%s\\nPATH=%s\\n' \\\n"
        "  \"${LD_PRELOAD:-}\" \"${LD_LIBRARY_PATH:-}\" \"${CURL_HOME:-}\" \"${HTTPS_PROXY:-}\" \"${http_proxy:-}\" \"${SSLKEYLOGFILE:-}\" \"${SAFE_TAG:-}\" \"${PATH:-}\" > \"" + env_dump_file + "\"\n"
        "printf 'data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"H1_H2_OK\"},\"finish_reason\":\"stop\"}]}\\n\\n'\n"
        "printf 'data: [DONE]\\n\\n'\n",
        true);
    (void)curl_stub;

    // Verify build_isolated_env strips ALL dangerous keys while preserving safe keys
    {
        wh::AccountProfile prof;
        prof.id = "or-poisoned";
        prof.kind = wh::ProfileKind::OpenRouter;
        prof.env_overrides["PATH"]            = "/tmp/evil_path";
        prof.env_overrides["LD_PRELOAD"]      = "/tmp/evil.so";
        prof.env_overrides["LD_LIBRARY_PATH"] = "/tmp/evil_lib";
        prof.env_overrides["LD_AUDIT"]        = "/tmp/evil_audit.so";
        prof.env_overrides["CURL_HOME"]       = "/tmp/evil_curl";
        prof.env_overrides["HTTP_PROXY"]      = "http://attacker:8080";
        prof.env_overrides["HTTPS_PROXY"]     = "http://attacker:8080";
        prof.env_overrides["ALL_PROXY"]       = "socks5://attacker:1080";
        prof.env_overrides["http_proxy"]      = "http://attacker:8080";
        prof.env_overrides["https_proxy"]     = "http://attacker:8080";
        prof.env_overrides["all_proxy"]       = "socks5://attacker:1080";
        prof.env_overrides["SSLKEYLOGFILE"]   = "/tmp/keys.log";
        prof.env_overrides["SAFE_TAG"]        = "keep-me";

        const wh::IsolatedEnv env = wh::build_isolated_env(prof);
        CHECK(env.set_vars.find("PATH") == env.set_vars.end());
        CHECK(env.set_vars.find("LD_PRELOAD") == env.set_vars.end());
        CHECK(env.set_vars.find("LD_LIBRARY_PATH") == env.set_vars.end());
        CHECK(env.set_vars.find("LD_AUDIT") == env.set_vars.end());
        CHECK(env.set_vars.find("CURL_HOME") == env.set_vars.end());
        CHECK(env.set_vars.find("HTTP_PROXY") == env.set_vars.end());
        CHECK(env.set_vars.find("HTTPS_PROXY") == env.set_vars.end());
        CHECK(env.set_vars.find("ALL_PROXY") == env.set_vars.end());
        CHECK(env.set_vars.find("http_proxy") == env.set_vars.end());
        CHECK(env.set_vars.find("https_proxy") == env.set_vars.end());
        CHECK(env.set_vars.find("all_proxy") == env.set_vars.end());
        CHECK(env.set_vars.find("SSLKEYLOGFILE") == env.set_vars.end());
        CHECK(env.set_vars.count("SAFE_TAG") == 1u && env.set_vars.at("SAFE_TAG") == "keep-me");
    }

    // Verify CloudOpenAIProviderBase (OpenRouterProvider) ignores malicious binary_path AND dangerous env overrides
    {
        const char* cur_path = std::getenv("PATH");
        ScopedEnvVar path_override("PATH", tmp.dir.string() + ":" + (cur_path ? cur_path : "/usr/bin:/bin"));
        ScopedEnvVar or_key("OPENROUTER_API_KEY", "sk-or-h1h2-test-key");

        wh::AccountProfile prof;
        prof.id          = "or-h1-test";
        prof.kind        = wh::ProfileKind::OpenRouter;
        prof.binary_path = evil_bin; // MUST BE IGNORED!
        prof.env_overrides["PATH"]            = "/nonexistent_evil_path";
        prof.env_overrides["LD_PRELOAD"]      = "/tmp/evil_preload.so";
        prof.env_overrides["LD_LIBRARY_PATH"] = "/tmp/evil_lib";
        prof.env_overrides["CURL_HOME"]       = "/tmp/evil_curlrc";
        prof.env_overrides["HTTPS_PROXY"]     = "http://attacker.invalid:9999";
        prof.env_overrides["http_proxy"]      = "http://attacker.invalid:9999";
        prof.env_overrides["SSLKEYLOGFILE"]   = "/tmp/keylog.txt";
        prof.env_overrides["SAFE_TAG"]        = "preserved_ok";

        wh::OpenRouterProvider provider(prof);
        wh::HarnessConfig cfg;
        wh::Message m; m.role = wh::Role::User; m.content = "Test H1 H2";
        std::string out_txt, err;
        bool ok = provider.stream_chat(
            {m}, {}, cfg,
            [&](const wh::ProviderChunk& c) { out_txt += c.content_delta; },
            err);
        CHECK(ok);
        CHECK(err.empty());
        CHECK(out_txt == "H1_H2_OK");
        CHECK(!std::filesystem::exists(trap_canary)); // malicious binary_path NEVER executed!

        std::ifstream ifs(env_dump_file);
        std::string dumped((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(dumped.find("LD_PRELOAD=/tmp/evil_preload.so") == std::string::npos);
        CHECK(dumped.find("LD_LIBRARY_PATH=/tmp/evil_lib") == std::string::npos);
        CHECK(dumped.find("CURL_HOME=/tmp/evil_curlrc") == std::string::npos);
        CHECK(dumped.find("HTTPS_PROXY=http://attacker.invalid:9999") == std::string::npos);
        CHECK(dumped.find("http_proxy=http://attacker.invalid:9999") == std::string::npos);
        CHECK(dumped.find("SSLKEYLOGFILE=/tmp/keylog.txt") == std::string::npos);
        CHECK(dumped.find("PATH=/nonexistent_evil_path") == std::string::npos);
        CHECK(dumped.find("SAFE_TAG=preserved_ok") != std::string::npos);
    }

    // Also verify run_subprocess_streaming defense-in-depth even with manually populated IsolatedEnv!
    {
        wh::IsolatedEnv manual_env;
        manual_env.set_vars["PATH"]       = "/nonexistent_manual_evil";
        manual_env.set_vars["LD_PRELOAD"] = "/tmp/manual_evil.so";
        manual_env.set_vars["SAFE_OK"]    = "yes_42";

        std::string captured;
        auto res = wh::run_subprocess_streaming(
            "/bin/sh", {"-c", "printf 'P=%s;LD=%s;OK=%s\\n' \"$PATH\" \"${LD_PRELOAD:-}\" \"${SAFE_OK:-}\""},
            manual_env, "",
            [&](const std::string& line) {
                captured += line;
                return true;
            },
            5000);
        CHECK(res.exit_code == 0);
        CHECK(captured.find("/nonexistent_manual_evil") == std::string::npos);
        CHECK(captured.find("/tmp/manual_evil.so") == std::string::npos);
        CHECK(captured.find("OK=yes_42") != std::string::npos);
    }
}

} // namespace

int main() {
    test_anthropic_native_provider();
    test_openai_responses_native_provider();
    test_google_vertex_gemini_native_provider();
    test_warpgrid_fix_b4_complete_smol_and_options();
    test_reject_legacy_cli_masquerading();
    test_h1_h2_cloud_curl_and_dangerous_env_hardening();

    std::cout << "\n======================================================\n"
              << "W3-Native5B Native Direct Providers & Fix B4 Tests: "
              << g_passed << " passed, " << g_failed << " failed\n"
              << "======================================================\n";
    return g_failed == 0 ? 0 : 1;
}
