// Comprehensive unit & integration tests for Workstream U2:
//   - OpenRouterProvider & DeepInfraProvider (loopback HTTP SSE, HTTPS curl -K - secret hygiene & headers,
//     env auto-fallback, defaults, poll_status, create_provider_for_profile factory)
//   - ProfileManager::merge_discovered_profiles (single-default promotion & zero clobbering of user TOML)
//   - serialize_profiles_toml category preservation
//   - ThreeTierCompactor::perform_seamless_compaction (AGY++-style seamless compaction preserving recent turns,
//     Ground Truth files/decisions/plans/tests, frozen prefix invariance, exact savings_pct & banner)

#include "harness/cli_providers.hpp"
#include "harness/compactor.hpp"
#include "harness/config.hpp"
#include "harness/json.hpp"
#include "harness/ledger.hpp"
#include "harness/profiles.hpp"
#include "harness/provider.hpp"
#include "harness/types.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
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

    ScopedEnvVar(std::string n, const std::string& new_val) : name(std::move(n)) {
        const char* cur = std::getenv(name.c_str());
        if (cur) {
            had_old = true;
            old_val = cur;
        }
        ::setenv(name.c_str(), new_val.c_str(), 1);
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

    explicit ScopedTempDir(const std::string& tag = "u2") {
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

    std::string write_executable(const std::string& filename, const std::string& content) const {
        std::filesystem::path p = dir / filename;
        {
            std::ofstream out(p);
            out << content;
        }
        ::chmod(p.c_str(), 0755);
        return p.string();
    }
};

std::string chunk_encode(const std::string& s) {
    char hdr[32];
    std::snprintf(hdr, sizeof(hdr), "%zx\r\n", s.size());
    return std::string(hdr) + s + "\r\n";
}

// Loopback POSIX HTTP/1.1 SSE mock server for OpenRouter & DeepInfra tests.
class LoopbackCloudServer {
    int               listen_fd_ = -1;
    uint16_t          port_      = 0;
    std::atomic<bool> stop_{false};
    std::thread       worker_;
    std::string       expected_bearer_;
    std::string       reply_tag_;
    std::atomic<int>  requests_seen_{0};
    std::string       last_auth_header_;
    std::string       last_request_body_;
    std::string       last_request_path_;
    mutable std::mutex mu_;

    static void send_str(int fd, const std::string& s) {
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

    static bool read_http_request(int fd, std::string& method, std::string& path,
                                  std::string& headers, std::string& body) {
        std::string raw;
        char buf[4096];
        size_t hdr_end = std::string::npos;
        while (hdr_end == std::string::npos) {
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) return false;
            raw.append(buf, static_cast<size_t>(n));
            hdr_end = raw.find("\r\n\r\n");
        }
        headers = raw.substr(0, hdr_end);
        body = raw.substr(hdr_end + 4);

        auto sp1 = headers.find(' ');
        if (sp1 == std::string::npos) return false;
        method = headers.substr(0, sp1);
        auto sp2 = headers.find(' ', sp1 + 1);
        if (sp2 == std::string::npos) return false;
        path = headers.substr(sp1 + 1, sp2 - sp1 - 1);

        size_t content_len = 0;
        std::istringstream iss(headers);
        std::string line;
        while (std::getline(iss, line)) {
            std::string lower = line;
            for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lower.rfind("content-length:", 0) == 0) {
                content_len = static_cast<size_t>(std::stoull(line.substr(15)));
            }
        }
        while (body.size() < content_len) {
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            body.append(buf, static_cast<size_t>(n));
        }
        return true;
    }

    void handle_client(int cfd) {
        std::string method, path, headers, body;
        if (!read_http_request(cfd, method, path, headers, body)) {
            ::close(cfd);
            return;
        }
        ++requests_seen_;

        std::string auth_hdr;
        {
            std::istringstream iss(headers);
            std::string line;
            while (std::getline(iss, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                std::string lower = line;
                for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (lower.rfind("authorization:", 0) == 0) {
                    auth_hdr = line;
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            last_auth_header_  = auth_hdr;
            last_request_body_ = body;
            last_request_path_ = path;
        }

        const std::string want = "Authorization: Bearer " + expected_bearer_;
        if (auth_hdr != want) {
            std::string err_json = "{\"error\":{\"message\":\"invalid bearer token\"}}";
            std::string resp =
                "HTTP/1.1 401 Unauthorized\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: " + std::to_string(err_json.size()) + "\r\n"
                "Connection: close\r\n\r\n" + err_json;
            send_str(cfd, resp);
            ::close(cfd);
            return;
        }

        wh::Json req_j;
        bool is_stream = true;
        std::string model = "unknown";
        if (wh::Json::try_parse(body, req_j) && req_j.is_object()) {
            is_stream = req_j.get("stream").as_bool(true);
            if (req_j.get("model").is_string()) model = req_j.get("model").as_str();
        }

        if (!is_stream) {
            std::string payload =
                "{\"id\":\"smol-1\",\"model\":\"" + model + "\","
                "\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
                "\"content\":\"Smol(" + reply_tag_ + "): ok\"},\"finish_reason\":\"stop\"}]}";
            std::string resp =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: " + std::to_string(payload.size()) + "\r\n"
                "Connection: close\r\n\r\n" + payload;
            send_str(cfd, resp);
            ::close(cfd);
            return;
        }

        std::string sse_hdr =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Connection: close\r\n\r\n";
        send_str(cfd, sse_hdr);

        std::string ev1 =
            "data: {\"id\":\"cmpl-1\",\"model\":\"" + model + "\","
            "\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\"Thinking(" + reply_tag_ + ")\","
            "\"content\":\"Hello \"}}]}\n\n";
        std::string ev2 =
            "data: {\"id\":\"cmpl-1\",\"model\":\"" + model + "\","
            "\"choices\":[{\"index\":0,\"delta\":{\"content\":\"from " + reply_tag_ + " [" + model + "]!\"},"
            "\"finish_reason\":\"stop\"}]}\n\n";
        std::string ev3 =
            "data: {\"id\":\"cmpl-1\",\"choices\":[],\"usage\":{\"prompt_tokens\":640,"
            "\"completion_tokens\":29,\"prompt_tokens_details\":{\"cached_tokens\":480}}}\n\n";
        std::string ev4 = "data: [DONE]\n\n";

        send_str(cfd, chunk_encode(ev1));
        send_str(cfd, chunk_encode(ev2));
        send_str(cfd, chunk_encode(ev3));
        send_str(cfd, chunk_encode(ev4));
        send_str(cfd, "0\r\n\r\n");
        ::close(cfd);
    }

public:
    LoopbackCloudServer(std::string expected_bearer, std::string reply_tag)
        : expected_bearer_(std::move(expected_bearer)), reply_tag_(std::move(reply_tag)) {}

    ~LoopbackCloudServer() { stop(); }

    bool start() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd_ < 0) return false;
        int opt = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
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
                int rc = ::poll(&pfd, 1, 50);
                if (rc <= 0) continue;
                int cfd = ::accept(listen_fd_, nullptr, nullptr);
                if (cfd >= 0) handle_client(cfd);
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

    std::string endpoint(const std::string& path) const {
        return "http://127.0.0.1:" + std::to_string(port_) + path;
    }

    std::string last_auth_header() const {
        std::lock_guard<std::mutex> lk(mu_);
        return last_auth_header_;
    }

    std::string last_request_body() const {
        std::lock_guard<std::mutex> lk(mu_);
        return last_request_body_;
    }

    std::string last_request_path() const {
        std::lock_guard<std::mutex> lk(mu_);
        return last_request_path_;
    }

    int requests_seen() const { return requests_seen_.load(); }
};

uint32_t approx_tokens(const std::string& s) {
    if (s.empty()) return 0;
    return static_cast<uint32_t>((s.size() + 3) / 4);
}

// ============================================================================
// 1. OpenRouterProvider & DeepInfraProvider (HTTP SSE + HTTPS curl -K - + Factory)
// ============================================================================
void test_openrouter_and_deepinfra_providers() {
    std::cout << "[TEST] 1. OpenRouterProvider & DeepInfraProvider (loopback HTTP SSE, HTTPS curl -K -, factory)...\n";

    const std::string or_key = "sk-or-v1-test-secret-99887766";
    const std::string di_key = "di-secret-token-55443322";
    ScopedEnvVar env_or("OPENROUTER_API_KEY", or_key);
    ScopedEnvVar env_di("DEEPINFRA_API_KEY", di_key);

    // 1a. Verify default endpoints, default models, and auto env key resolution via apply_profile_to_config.
    {
        wh::AccountProfile or_p;
        or_p.id = "openrouter";
        or_p.kind = wh::ProfileKind::OpenRouter;
        or_p.category = "Nuvem";

        CHECK(wh::resolve_profile_api_key(or_p) == or_key);
        wh::HarnessConfig or_cfg = wh::apply_profile_to_config(wh::HarnessConfig{}, or_p);
        CHECK(or_cfg.provider == "openrouter");
        CHECK(or_cfg.endpoint == wh::kDefaultOpenRouterEndpoint);
        CHECK(or_cfg.model_name == "anthropic/claude-sonnet-4");
        CHECK(or_cfg.api_key == or_key);

        wh::AccountProfile di_p;
        di_p.id = "deepinfra";
        di_p.kind = wh::ProfileKind::DeepInfra;
        di_p.category = "Nuvem";

        CHECK(wh::resolve_profile_api_key(di_p) == di_key);
        wh::HarnessConfig di_cfg = wh::apply_profile_to_config(wh::HarnessConfig{}, di_p);
        CHECK(di_cfg.provider == "deepinfra");
        CHECK(di_cfg.endpoint == wh::kDefaultDeepInfraEndpoint);
        CHECK(di_cfg.model_name == "deepseek-ai/DeepSeek-V3");
        CHECK(di_cfg.api_key == di_key);

        // Verify serialize_profiles_toml preserves category and never leaks resolved secrets!
        std::string toml = wh::serialize_profiles_toml({or_p, di_p}, "openrouter");
        CHECK(toml.find("category = \"Nuvem\"") != std::string::npos);
        CHECK(toml.find("kind = \"openrouter\"") != std::string::npos);
        CHECK(toml.find("kind = \"deepinfra\"") != std::string::npos);
        CHECK(toml.find(or_key) == std::string::npos);
        CHECK(toml.find(di_key) == std::string::npos);

        // Round-trip TOML parsing preserves category and ProfileKind!
        wh::HarnessConfig reparsed = wh::parse_harness_toml(toml);
        CHECK(reparsed.default_profile_id == "openrouter");
        CHECK(reparsed.profiles.size() == 2);
        if (reparsed.profiles.size() == 2) {
            CHECK(reparsed.profiles[0].kind == wh::ProfileKind::OpenRouter);
            CHECK(reparsed.profiles[0].category == "Nuvem");
            CHECK(reparsed.profiles[1].kind == wh::ProfileKind::DeepInfra);
            CHECK(reparsed.profiles[1].category == "Nuvem");
        }
    }

    // 1b. OpenRouterProvider loopback HTTP SSE streaming + Bearer header + usage + smol + factory
    {
        LoopbackCloudServer or_server(or_key, "OpenRouter");
        CHECK(or_server.start());

        wh::AccountProfile prof;
        prof.id = "openrouter-cloud";
        prof.label = "OpenRouter Cloud";
        prof.kind = wh::ProfileKind::OpenRouter;
        prof.endpoint = or_server.endpoint("/api/v1/chat/completions");
        // Deliberately leave api_key_env and model empty to verify auto env fallback & default model!

        auto provider = wh::create_provider_for_profile(prof);
        CHECK(dynamic_cast<wh::OpenRouterProvider*>(provider.get()) != nullptr);

        wh::HarnessConfig cfg;
        std::string status_json;
        CHECK(provider->poll_status(cfg, status_json));
        wh::Json sj;
        CHECK(wh::Json::try_parse(status_json, sj));
        CHECK(sj.get("backend").as_str() == "openrouter");
        CHECK(sj.get("model").as_str() == "anthropic/claude-sonnet-4");
        CHECK(sj.get("profile").as_str() == "openrouter-cloud");

        wh::Message m;
        m.role = wh::Role::User;
        m.content = "Test OpenRouter streaming";

        std::string content, reasoning, finish, err;
        wh::UsageStats usage{};
        bool got_usage = false, got_done = false;

        bool ok = provider->stream_chat(
            {m}, {}, cfg,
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
        CHECK(content == "Hello from OpenRouter [anthropic/claude-sonnet-4]!");
        CHECK(reasoning == "Thinking(OpenRouter)");
        CHECK(finish == "stop");
        CHECK(got_usage);
        CHECK(usage.prompt_tokens == 640u);
        CHECK(usage.cached_tokens == 480u);
        CHECK(usage.completion_tokens == 29u);
        CHECK(got_done);
        CHECK(or_server.last_auth_header() == "Authorization: Bearer " + or_key);
        CHECK(or_server.last_request_path() == "/api/v1/chat/completions");
        CHECK(or_server.last_request_body().find("\"anthropic/claude-sonnet-4\"") != std::string::npos);

        std::string smol = provider->complete_smol("Summarize", cfg, err);
        CHECK(err.empty());
        CHECK(smol == "Smol(OpenRouter): ok");
        CHECK(or_server.requests_seen() == 2);

        or_server.stop();
    }

    // 1c. DeepInfraProvider loopback HTTP SSE streaming + Bearer header + usage + smol + factory
    {
        LoopbackCloudServer di_server(di_key, "DeepInfra");
        CHECK(di_server.start());

        wh::AccountProfile prof;
        prof.id = "deepinfra-cloud";
        prof.label = "DeepInfra Cloud";
        prof.kind = wh::ProfileKind::DeepInfra;
        prof.endpoint = di_server.endpoint("/v1/openai/chat/completions");
        // Deliberately leave api_key_env and model empty to verify auto env fallback & default model!

        auto provider = wh::create_provider_for_profile(prof);
        CHECK(dynamic_cast<wh::DeepInfraProvider*>(provider.get()) != nullptr);

        wh::HarnessConfig cfg;
        std::string status_json;
        CHECK(provider->poll_status(cfg, status_json));
        wh::Json sj;
        CHECK(wh::Json::try_parse(status_json, sj));
        CHECK(sj.get("backend").as_str() == "deepinfra");
        CHECK(sj.get("model").as_str() == "deepseek-ai/DeepSeek-V3");
        CHECK(sj.get("profile").as_str() == "deepinfra-cloud");

        wh::Message m;
        m.role = wh::Role::User;
        m.content = "Test DeepInfra streaming";

        std::string content, reasoning, finish, err;
        wh::UsageStats usage{};
        bool got_usage = false, got_done = false;

        bool ok = provider->stream_chat(
            {m}, {}, cfg,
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
        CHECK(content == "Hello from DeepInfra [deepseek-ai/DeepSeek-V3]!");
        CHECK(reasoning == "Thinking(DeepInfra)");
        CHECK(finish == "stop");
        CHECK(got_usage);
        CHECK(usage.prompt_tokens == 640u);
        CHECK(usage.cached_tokens == 480u);
        CHECK(usage.completion_tokens == 29u);
        CHECK(got_done);
        CHECK(di_server.last_auth_header() == "Authorization: Bearer " + di_key);
        CHECK(di_server.last_request_path() == "/v1/openai/chat/completions");
        CHECK(di_server.last_request_body().find("\"deepseek-ai/DeepSeek-V3\"") != std::string::npos);

        std::string smol = provider->complete_smol("Summarize", cfg, err);
        CHECK(err.empty());
        CHECK(smol == "Smol(DeepInfra): ok");
        CHECK(di_server.requests_seen() == 2);

        di_server.stop();
    }

    // 1d. HTTPS curl -q -K - secret safety + OpenRouter HTTP-Referer / X-Title headers + DeepInfra HTTPS SSE
    {
        ScopedTempDir tmp_or("u2_curl_or");
        tmp_or.write_executable("curl", R"SH(#!/usr/bin/env bash
set -euo pipefail
if [[ "${1:-}" != "-q" ]]; then
  echo "MISSING_DASH_Q_FIRST" >&2
  exit 94
fi
ARGS="$*"
STDIN_CFG="$(cat)"

if [[ "$ARGS" == *"sk-or-v1-test-secret-99887766"* ]]; then
  echo "KEY_LEAKED_IN_ARGV" >&2
  exit 99
fi
if [[ "$ARGS" != *"-K -"* ]]; then
  echo "MISSING_K_STDIN" >&2
  exit 98
fi
if [[ "$STDIN_CFG" != *"Authorization: Bearer sk-or-v1-test-secret-99887766"* ]]; then
  echo "MISSING_BEARER_IN_STDIN" >&2
  exit 97
fi
if [[ "$STDIN_CFG" != *"HTTP-Referer: https://warp-harness.local"* ]]; then
  echo "MISSING_HTTP_REFERER" >&2
  exit 96
fi
if [[ "$STDIN_CFG" != *"X-Title: warp-harness"* ]]; then
  echo "MISSING_X_TITLE" >&2
  exit 95
fi

if [[ "$STDIN_CFG" != *"Accept: text/event-stream"* && "$STDIN_CFG" == *'\"stream\":false'* ]]; then
  printf '{"choices":[{"index":0,"message":{"role":"assistant","content":"OR HTTPS smol ok"}}]}\n'
else
  printf 'data: {"choices":[{"index":0,"delta":{"content":"OR HTTPS "}}]}\n\n'
  printf 'data: {"choices":[{"index":0,"delta":{"content":"SSE ok"},"finish_reason":"stop"}]}\n\n'
  printf 'data: {"choices":[],"usage":{"prompt_tokens":210,"completion_tokens":15,"prompt_tokens_details":{"cached_tokens":90}}}\n\n'
  printf 'data: [DONE]\n\n'
fi
)SH");

        const char* orig_path = std::getenv("PATH");
        ScopedEnvVar path_or("PATH", tmp_or.dir.string() + ":" + (orig_path ? orig_path : "/usr/bin:/bin"));

        wh::AccountProfile or_https;
        or_https.id = "or-https";
        or_https.kind = wh::ProfileKind::OpenRouter;
        or_https.binary_path = "/bin/false"; // H1: untrusted binary_path MUST be ignored!

        wh::OpenRouterProvider provider(or_https);
        wh::HarnessConfig cfg;
        wh::Message m; m.role = wh::Role::User; m.content = "Ping OR HTTPS";
        std::string text, err;
        wh::UsageStats u{};
        bool done = false;
        bool ok = provider.stream_chat(
            {m}, {}, cfg,
            [&](const wh::ProviderChunk& c) {
                text += c.content_delta;
                if (c.has_usage) u = c.usage;
                if (c.done) done = true;
            },
            err);
        CHECK(ok);
        CHECK(err.empty());
        CHECK(text == "OR HTTPS SSE ok");
        CHECK(u.prompt_tokens == 210u);
        CHECK(u.cached_tokens == 90u);
        CHECK(u.completion_tokens == 15u);
        CHECK(done);

        std::string smol = provider.complete_smol("Summarize", cfg, err);
        CHECK(err.empty());
        CHECK(smol == "OR HTTPS smol ok");

        ScopedTempDir tmp_di("u2_curl_di");
        tmp_di.write_executable("curl", R"SH(#!/usr/bin/env bash
set -euo pipefail
if [[ "${1:-}" != "-q" ]]; then
  echo "MISSING_DASH_Q_FIRST" >&2
  exit 94
fi
ARGS="$*"
STDIN_CFG="$(cat)"

if [[ "$ARGS" == *"di-secret-token-55443322"* ]]; then
  echo "KEY_LEAKED_IN_ARGV" >&2
  exit 99
fi
if [[ "$STDIN_CFG" != *"Authorization: Bearer di-secret-token-55443322"* ]]; then
  echo "MISSING_BEARER_IN_STDIN" >&2
  exit 97
fi
if [[ "$STDIN_CFG" != *"https://api.deepinfra.com/v1/openai/chat/completions"* ]]; then
  echo "WRONG_DEEPINFRA_URL" >&2
  exit 96
fi

printf 'data: {"choices":[{"index":0,"delta":{"content":"DeepInfra HTTPS ok"},"finish_reason":"stop"}]}\n\n'
printf 'data: {"choices":[],"usage":{"prompt_tokens":180,"completion_tokens":10}}\n\n'
printf 'data: [DONE]\n\n'
)SH");

        ScopedEnvVar path_di("PATH", tmp_di.dir.string() + ":" + (orig_path ? orig_path : "/usr/bin:/bin"));

        wh::AccountProfile di_https;
        di_https.id = "di-https";
        di_https.kind = wh::ProfileKind::DeepInfra;
        di_https.binary_path = "/bin/false"; // H1: untrusted binary_path MUST be ignored!

        wh::DeepInfraProvider di_prov(di_https);
        std::string di_text;
        wh::UsageStats di_u{};
        bool di_done = false;
        bool di_ok = di_prov.stream_chat(
            {m}, {}, cfg,
            [&](const wh::ProviderChunk& c) {
                di_text += c.content_delta;
                if (c.has_usage) di_u = c.usage;
                if (c.done) di_done = true;
            },
            err);
        CHECK(di_ok);
        CHECK(err.empty());
        CHECK(di_text == "DeepInfra HTTPS ok");
        CHECK(di_u.prompt_tokens == 180u);
        CHECK(di_u.completion_tokens == 10u);
        CHECK(di_done);
    }

    // 1e. Missing API key returns clean error (explicit unset api_key_env)
    {
        wh::AccountProfile missing_or;
        missing_or.id = "or-missing";
        missing_or.kind = wh::ProfileKind::OpenRouter;
        missing_or.api_key_env = "WH_UNSET_OR_KEY_TEST_999";

        wh::OpenRouterProvider p(missing_or);
        std::string err;
        wh::Message m; m.role = wh::Role::User; m.content = "Hi";
        CHECK(!p.stream_chat({m}, {}, wh::HarnessConfig{}, nullptr, err));
        CHECK(!err.empty());

        wh::AccountProfile missing_di;
        missing_di.id = "di-missing";
        missing_di.kind = wh::ProfileKind::DeepInfra;
        missing_di.api_key_env = "WH_UNSET_DI_KEY_TEST_999";

        wh::DeepInfraProvider p2(missing_di);
        err.clear();
        CHECK(!p2.stream_chat({m}, {}, wh::HarnessConfig{}, nullptr, err));
        CHECK(!err.empty());
    }
}

// ============================================================================
// 2. ProfileManager::merge_discovered_profiles
// ============================================================================
void test_merge_discovered_profiles() {
    std::cout << "[TEST] 2. ProfileManager::merge_discovered_profiles (single-default & TOML protection)...\n";

    // 2a. Bare fallback ProfileManager: single ready account auto-becomes Default for all Spaces/Panes/Projects!
    {
        wh::ProfileManager pm;
        CHECK(pm.default_profile_id() == "local-warpgrid");
        CHECK(!pm.has_custom_profiles());

        wh::AccountProfile d_or;
        d_or.id = "openrouter";
        d_or.label = "OpenRouter";
        d_or.category = "Nuvem";
        d_or.kind = wh::ProfileKind::OpenRouter;
        d_or.model = "anthropic/claude-sonnet-4";
        d_or.detected_ready = true;
        d_or.status_hint = "Pronto (OPENROUTER_API_KEY)";

        wh::AccountProfile d_di;
        d_di.id = "deepinfra";
        d_di.label = "DeepInfra";
        d_di.category = "Nuvem";
        d_di.kind = wh::ProfileKind::DeepInfra;
        d_di.detected_ready = false;
        d_di.status_hint = "Defina DEEPINFRA_API_KEY";

        size_t added = pm.merge_discovered_profiles({d_or, d_di}, "openrouter", true);
        CHECK(added == 2u);
        CHECK(pm.default_profile_id() == "openrouter");
        CHECK(pm.resolve_for_pane("space-a", "pane-1").id == "openrouter");
        CHECK(pm.resolve_for_pane("space-b", "pane-2").id == "openrouter");
        CHECK(pm.get("openrouter")->detected_ready);
        CHECK(pm.get("openrouter")->status_hint == "Pronto (OPENROUTER_API_KEY)");
        CHECK(!pm.get("deepinfra")->detected_ready);
    }

    // 2b. Empty recommended_default + apply_single_default=true auto-promotes sole ready profile.
    {
        wh::ProfileManager pm;
        wh::AccountProfile d_di;
        d_di.id = "deepinfra";
        d_di.label = "DeepInfra";
        d_di.kind = wh::ProfileKind::DeepInfra;
        d_di.detected_ready = true;
        d_di.status_hint = "Pronto (DEEPINFRA_API_KEY)";

        wh::AccountProfile d_or;
        d_or.id = "openrouter";
        d_or.label = "OpenRouter";
        d_or.kind = wh::ProfileKind::OpenRouter;
        d_or.detected_ready = false;
        d_or.status_hint = "Defina OPENROUTER_API_KEY";

        pm.merge_discovered_profiles({d_or, d_di}, "", true);
        CHECK(pm.default_profile_id() == "deepinfra");
        CHECK(pm.resolve_for_pane("any-project", "any-pane").id == "deepinfra");
    }

    // 2c. apply_single_default=false still promotes recommended_default when current default is unready bare fallback!
    {
        wh::ProfileManager pm;
        wh::AccountProfile d_claude;
        d_claude.id = "claude-cli";
        d_claude.label = "Claude CLI";
        d_claude.kind = wh::ProfileKind::ClaudeCli;
        d_claude.detected_ready = true;
        d_claude.status_hint = "Conectado (CLI logada)";

        pm.merge_discovered_profiles({d_claude}, "claude-cli", false);
        CHECK(pm.default_profile_id() == "claude-cli");
    }

    // 2d. User-customized TOML profiles are NEVER clobbered; matching profiles only refresh detected_ready/status_hint!
    {
        const std::string toml = R"TOML(
[profiles]
default = "claude-trabalho"

[profiles.claude-trabalho]
label = "Meu Claude Trabalho"
category = "Trabalho"
kind = "claude-cli"
model = "claude-opus-4-6"
config_dir = "~/.claude-trabalho"

[profiles.openrouter]
label = "Meu OpenRouter Custom"
category = "Pessoal"
kind = "openrouter"
model = "openai/gpt-4.1"
api_key_env = "MY_CUSTOM_OR_KEY"
)TOML";

        wh::HarnessConfig cfg = wh::parse_harness_toml(toml);
        wh::ProfileManager pm(cfg);
        CHECK(pm.has_custom_profiles());
        CHECK(pm.default_profile_id() == "claude-trabalho");

        wh::AccountProfile disc_or;
        disc_or.id = "openrouter";
        disc_or.label = "Generic Discovered OpenRouter";
        disc_or.category = "Nuvem";
        disc_or.kind = wh::ProfileKind::OpenRouter;
        disc_or.model = "anthropic/claude-sonnet-4";
        disc_or.api_key_env = "OPENROUTER_API_KEY";
        disc_or.detected_ready = true;
        disc_or.status_hint = "Chave detectada";

        wh::AccountProfile disc_di;
        disc_di.id = "deepinfra";
        disc_di.label = "DeepInfra";
        disc_di.category = "Nuvem";
        disc_di.kind = wh::ProfileKind::DeepInfra;
        disc_di.model = "deepseek-ai/DeepSeek-V3";
        disc_di.detected_ready = true;
        disc_di.status_hint = "Pronto";

        size_t added = pm.merge_discovered_profiles({disc_or, disc_di}, "openrouter", true);
        CHECK(added == 1u); // only deepinfra is newly added!

        // User's default is NOT overwritten!
        CHECK(pm.default_profile_id() == "claude-trabalho");

        // User's customized openrouter fields are preserved 100%, while discovery status IS updated!
        const auto* merged_or = pm.get("openrouter");
        CHECK(merged_or != nullptr);
        if (merged_or) {
            CHECK(merged_or->label == "Meu OpenRouter Custom");
            CHECK(merged_or->category == "Pessoal");
            CHECK(merged_or->model == "openai/gpt-4.1");
            CHECK(merged_or->api_key_env == "MY_CUSTOM_OR_KEY");
            CHECK(merged_or->detected_ready == true);
            CHECK(merged_or->status_hint == "Chave detectada");
        }

        // Newly discovered profile is available!
        const auto* merged_di = pm.get("deepinfra");
        CHECK(merged_di != nullptr);
        if (merged_di) {
            CHECK(merged_di->detected_ready == true);
            CHECK(merged_di->status_hint == "Pronto");
        }
    }
}

// ============================================================================
// 3. ThreeTierCompactor::perform_seamless_compaction
// ============================================================================
void test_seamless_compaction() {
    std::cout << "[TEST] 3. ThreeTierCompactor::perform_seamless_compaction (recent turns kept, GT preserved, banner)...\n";

    ScopedTempDir td("u2_compact");
    wh::GroundTruthLedger ledger;
    CHECK(ledger.open(td.dir.string(), ".harness"));

    ledger.set_plan_steps({
        {"p1", "Add OpenRouter & DeepInfra providers", wh::StepStatus::Done},
        {"p2", "Implement seamless AGY++ compaction", wh::StepStatus::InProgress},
        {"p3", "Run full test suite", wh::StepStatus::Pending}
    });
    ledger.record_edited_file("include/harness/cli_providers.hpp", 1500, 1750, "Add OpenRouter & DeepInfra");
    ledger.record_edited_file("include/harness/compactor.hpp", 285, 450, "Add perform_seamless_compaction");
    ledger.record_decision("Keep API keys out of ps argv via curl -K - stdin config");
    ledger.record_decision("Preserve last 4 messages seamlessly after grounded summary");
    ledger.record_decision("Never overwrite user-customized TOML profiles during discovery");
    ledger.record_test_run("make test-p2", 0, "142/142 passed");

    // Build a large synthetic history:
    //   [0] Frozen system prompt (must remain byte-for-byte identical)
    //   [1..10] Older turns including bulky tool outputs (>1500 tokens each)
    //   [11..14] Last 4 recent user/assistant messages (must stay seamless & verbatim!)
    std::vector<wh::Message> history;
    {
        wh::Message sys;
        sys.role = wh::Role::System;
        sys.turn_index = 0;
        sys.content = "FROZEN_SYSTEM_PREFIX_V1: You are warp-harness sovereign coding agent.";
        sys.token_count = approx_tokens(sys.content);
        history.push_back(sys);
    }

    std::string big_payload;
    for (int i = 1; i <= 260; ++i) {
        big_payload += "build_log line " + std::to_string(i) + ": compiling module_alpha_beta_gamma_0123456789abcdef\n";
    }
    const uint32_t big_tok = approx_tokens(big_payload);
    CHECK(big_tok > 1500u);

    for (uint32_t t = 1; t <= 4; ++t) {
        wh::Message u;
        u.role = wh::Role::User;
        u.turn_index = t;
        u.content = "Older user turn #" + std::to_string(t) + ": investigate compiler trace and logs.";
        u.token_count = approx_tokens(u.content);
        history.push_back(u);

        wh::Message a;
        a.role = wh::Role::Assistant;
        a.turn_index = t;
        a.content = "Running diagnostic build for turn #" + std::to_string(t) + ".";
        a.token_count = approx_tokens(a.content);
        history.push_back(a);

        wh::Message tool;
        tool.role = wh::Role::Tool;
        tool.turn_index = t;
        tool.tool_name = "bash";
        tool.tool_call_id = "call_" + std::to_string(t);
        tool.content = big_payload + "TURN_" + std::to_string(t) + "_END\n";
        tool.token_count = approx_tokens(tool.content);
        history.push_back(tool);
    }

    // Last 4 recent messages (2 user/assistant exchanges)
    std::vector<wh::Message> expected_tail(4);
    expected_tail[0].role = wh::Role::User;
    expected_tail[0].turn_index = 5;
    expected_tail[0].content = "Recent User Exchange 1: Verify banner formatting in Portuguese.";
    expected_tail[1].role = wh::Role::Assistant;
    expected_tail[1].turn_index = 5;
    expected_tail[1].content = "Recent Assistant Exchange 1: Banner uses locale-independent K notation.";
    expected_tail[2].role = wh::Role::User;
    expected_tail[2].turn_index = 6;
    expected_tail[2].content = "Recent User Exchange 2: Now run seamless compaction and check savings.";
    expected_tail[3].role = wh::Role::Assistant;
    expected_tail[3].turn_index = 6;
    expected_tail[3].content = "Recent Assistant Exchange 2: Ready to compact older turns seamlessly.";
    for (auto& m : expected_tail) {
        m.token_count = approx_tokens(m.content);
        history.push_back(m);
    }

    const std::string frozen_sys_before = history[0].content;
    const uint32_t history_tokens_before = wh::ThreeTierCompactor::count_history_tokens(history, approx_tokens);
    CHECK(history_tokens_before > 10000u);

    wh::ThreeTierCompactor compactor(td.dir.string(), ".harness");
    wh::HandoffPacket pkt;
    bool smol_called = false;

    wh::SeamlessCompactionNote note = compactor.perform_seamless_compaction(
        history,
        ledger,
        /*frozen_prefix_tokens=*/0,
        approx_tokens,
        [&](const std::string& prompt) -> std::string {
            smol_called = true;
            // Prompt should include Ground Truth and older turns
            CHECK(prompt.find("include/harness/cli_providers.hpp") != std::string::npos);
            return "Older build logs were externalized; OpenRouter & DeepInfra providers are done; continue verifying seamless compaction.";
        },
        /*keep_recent_messages=*/4,
        &pkt);

    CHECK(smol_called);

    // 1. History shape: [1 frozen system] + [1 seamless handoff summary] + [4 recent intact messages] = 6!
    CHECK(history.size() == 6u);
    CHECK(history[0].role == wh::Role::System);
    CHECK(history[0].content == frozen_sys_before); // byte-for-byte prefix cache invariance!

    // 2. Summary message contains Ground Truth files, decisions, plan steps, test run, and externalized artifacts!
    CHECK(history[1].role == wh::Role::User);
    CHECK(history[1].content.find("[SEAMLESS-COMPACTION #1") != std::string::npos);
    CHECK(history[1].content.find("include/harness/cli_providers.hpp") != std::string::npos);
    CHECK(history[1].content.find("include/harness/compactor.hpp") != std::string::npos);
    CHECK(history[1].content.find("Keep API keys out of ps argv via curl -K - stdin config") != std::string::npos);
    CHECK(history[1].content.find("Preserve last 4 messages seamlessly after grounded summary") != std::string::npos);
    CHECK(history[1].content.find("make test-p2") != std::string::npos);
    CHECK(history[1].content.find("Older build logs were externalized") != std::string::npos);

    // 3. Last 4 messages stayed 100% verbatim and seamless right after the summary!
    for (size_t i = 0; i < 4; ++i) {
        CHECK(history[2 + i].role == expected_tail[i].role);
        CHECK(history[2 + i].content == expected_tail[i].content);
        CHECK(history[2 + i].turn_index == expected_tail[i].turn_index);
    }

    // 4. Artifacts were externalized on disk and are readable!
    CHECK(pkt.artifact_refs.size() == 4u);
    if (!pkt.artifact_refs.empty()) {
        std::string slice = compactor.read_artifact(pkt.artifact_refs[0], 1, 2);
        CHECK(slice.find("build_log line 1:") != std::string::npos);
    }
    CHECK(!pkt.file_path.empty());
    CHECK(std::filesystem::exists(pkt.file_path));

    // 5. Exact token savings & SeamlessCompactionNote metadata!
    CHECK(note.tokens_before == history_tokens_before);
    CHECK(note.tokens_after < note.tokens_before);
    CHECK(note.savings_pct > 70.0f);
    float expected_pct = 100.0f * static_cast<float>(note.tokens_before - note.tokens_after) /
                         static_cast<float>(note.tokens_before);
    CHECK(std::fabs(note.savings_pct - expected_pct) < 0.01f);
    CHECK(note.recent_turns_kept == 4u);
    CHECK(note.edited_files_preserved == 2u);
    CHECK(note.decisions_preserved == 3u);

    // 6. Clean, subtle UI banner reports exact savings, files, and decisions!
    CHECK(note.banner_text.rfind("✦ Contexto compactado automaticamente:", 0) == 0);
    CHECK(note.banner_text.find("->") != std::string::npos);
    CHECK(note.banner_text.find("tok (-") != std::string::npos);
    CHECK(note.banner_text.find("2 arquivos e 3 decisoes preservados") != std::string::npos);
    int pct_round = static_cast<int>(note.savings_pct + 0.5f);
    CHECK(note.banner_text.find("(-" + std::to_string(pct_round) + "%)") != std::string::npos);

    // 7. Deterministic fallback when smol_fn == nullptr + tool-boundary orphan protection!
    {
        std::vector<wh::Message> h2;
        wh::Message s0; s0.role = wh::Role::System; s0.content = "SYS"; h2.push_back(s0);
        for (int i = 0; i < 4; ++i) {
            wh::Message u; u.role = wh::Role::User; u.turn_index = static_cast<uint32_t>(i + 1);
            u.content = "Old prompt " + std::to_string(i) + " " + std::string(400, 'x');
            h2.push_back(u);
        }
        // End with Assistant(tool_call) -> Tool -> User -> Assistant (keep_recent=3 would land on Tool!)
        wh::Message asst_tc;
        asst_tc.role = wh::Role::Assistant;
        asst_tc.turn_index = 5;
        asst_tc.content = "Calling grep";
        asst_tc.tool_calls.push_back({"tc1", "grep", "{}"});
        h2.push_back(asst_tc);

        wh::Message tr;
        tr.role = wh::Role::Tool;
        tr.turn_index = 5;
        tr.tool_call_id = "tc1";
        tr.tool_name = "grep";
        tr.content = "match found at line 10";
        h2.push_back(tr);

        wh::Message u_last; u_last.role = wh::Role::User; u_last.turn_index = 6; u_last.content = "Great!";
        h2.push_back(u_last);
        wh::Message a_last; a_last.role = wh::Role::Assistant; a_last.turn_index = 6; a_last.content = "Done!";
        h2.push_back(a_last);

        wh::SeamlessCompactionNote note2 = compactor.perform_seamless_compaction(
            h2, ledger, 0, approx_tokens, nullptr, /*keep_recent_messages=*/3);
        // Split walked back 1 so Tool message is NOT orphaned (Assistant+Tool+User+Assistant = 4 kept).
        CHECK(note2.recent_turns_kept == 4u);
        CHECK(h2.size() == 6u); // [System] + [Summary] + [4 tail]
        CHECK(h2[2].role == wh::Role::Assistant);
        CHECK(h2[3].role == wh::Role::Tool);
        CHECK(!note2.banner_text.empty());
    }
}

} // namespace

int main() {
    test_openrouter_and_deepinfra_providers();
    test_merge_discovered_profiles();
    test_seamless_compaction();

    std::cout << "\n=== U2 OpenRouter/DeepInfra & Seamless Compaction Tests: "
              << g_passed << " passed, " << g_failed << " failed ===\n";
    return g_failed == 0 ? 0 : 1;
}
