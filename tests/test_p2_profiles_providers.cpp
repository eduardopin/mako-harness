// Comprehensive unit & integration tests for Workstream P2 (updated for MAKO Nativo Puro / Decision 5B):
// Multi-Account ProfileManager, Strict Credential Isolation, Legacy Hidden CLI Masquerade Rejection,
// Native Direct-API Providers (Anthropic, OpenAI Responses, Google Vertex/Gemini, Google AI Studio),
// and create_provider_for_profile factory.

#include "harness/cli_providers.hpp"
#include "harness/config.hpp"
#include "harness/json.hpp"
#include "harness/profiles.hpp"
#include "harness/provider.hpp"
#include "harness/types.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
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

    ScopedTempDir() {
        dir = std::filesystem::path("/tmp") / ("wh_p2_stubs_" + std::to_string(::getpid()));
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

// Loopback POSIX HTTP/1.1 SSE server simulating Google AI Studio's OpenAI-compatible endpoint.
class LoopbackAIStudioServer {
    int               listen_fd_ = -1;
    uint16_t          port_      = 0;
    std::atomic<bool> stop_{false};
    std::thread       worker_;
    std::string       expected_bearer_;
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
            last_auth_header_ = auth_hdr;
            last_request_body_ = body;
            last_request_path_ = path;
        }

        const std::string want = "Authorization: Bearer " + expected_bearer_;
        if (auth_hdr != want) {
            std::string err_json = "{\"error\":{\"message\":\"unauthorized\"}}";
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
        std::string model = "gemini-2.5-pro";
        if (wh::Json::try_parse(body, req_j) && req_j.is_object()) {
            is_stream = req_j.get("stream").as_bool(true);
            if (req_j.get("model").is_string()) model = req_j.get("model").as_str();
        }

        if (!is_stream) {
            std::string payload =
                "{\"id\":\"chatcmpl-smol\",\"model\":\"" + model + "\","
                "\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
                "\"content\":\"Smol summary from AI Studio\"},\"finish_reason\":\"stop\"}]}";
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
            "data: {\"id\":\"g-1\",\"model\":\"" + model + "\","
            "\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":\"Planning...\",\"content\":\"Hello from \"}}]}\n\n";
        std::string ev2 =
            "data: {\"id\":\"g-1\",\"model\":\"" + model + "\","
            "\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Google AI Studio!\"},\"finish_reason\":\"stop\"}]}\n\n";
        std::string ev3 =
            "data: {\"id\":\"g-1\",\"choices\":[],\"usage\":{\"prompt_tokens\":320,"
            "\"completion_tokens\":18,\"prompt_tokens_details\":{\"cached_tokens\":160}}}\n\n";
        std::string ev4 = "data: [DONE]\n\n";

        send_str(cfd, chunk_encode(ev1));
        send_str(cfd, chunk_encode(ev2));
        send_str(cfd, chunk_encode(ev3));
        send_str(cfd, chunk_encode(ev4));
        send_str(cfd, "0\r\n\r\n");
        ::close(cfd);
    }

public:
    explicit LoopbackAIStudioServer(std::string expected_bearer)
        : expected_bearer_(std::move(expected_bearer)) {}

    ~LoopbackAIStudioServer() { stop(); }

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

    std::string endpoint() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/v1beta/openai/chat/completions";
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

void test_toml_and_profile_manager() {
    std::cout << "[TEST] TOML multi-project profiles + ProfileManager CRUD & bindings...\n";

    // Default ProfileManager ensures fallback local-warpgrid exists.
    {
        wh::ProfileManager empty_pm;
        CHECK(empty_pm.default_profile_id() == "local-warpgrid");
        const auto* fb = empty_pm.get("local-warpgrid");
        CHECK(fb != nullptr);
        CHECK(fb->kind == wh::ProfileKind::WarpGrid);
        CHECK(fb->endpoint == "http://127.0.0.1:8080");
        CHECK(empty_pm.list().size() == 1);
    }

    const std::string toml = R"TOML(
[model]
provider = "warpgrid"
endpoint = "http://127.0.0.1:8080"
name = "qwen3-8b"
ctx_hard_limit = 65536
ctx_effective_limit = 32768

[profiles]
default = "local-warpgrid"

[profiles.aistudio-api]
label = "Google AI Studio API"
kind = "google-aistudio"
model = "gemini-2.5-pro"
api_key_env = "GEMINI_API_KEY"
ctx_hard_limit = 1048576
ctx_effective_limit = 131072

[profiles.google-pessoal]
label = "Google Personal (Neon)"
kind = "agy-cli"
model = "gemini-4-neon"
config_dir = "~/.config/warp-harness/profiles/google-pessoal"
extra_args = "--thinking high"
env.CUSTOM_AGY_TAG = "pessoal-42"

[profiles.gpt-pessoal]
label = "GPT Personal"
kind = "codex-cli"
model = "gpt-5.4"
config_dir = "~/.codex-pessoal"

[profiles.claude-trabalho]
label = "Claude Work"
kind = "claude-cli"
model = "claude-opus-4-6"
config_dir = "~/.claude-trabalho"

[profiles.local-warpgrid]
label = "Local WarpGrid"
kind = "warpgrid"
endpoint = "http://127.0.0.1:8080"
model = "qwen3-8b"

[spaces.projeto1]
path = "/work/projeto1"
profile = "aistudio-api"

[spaces.projeto2]
path = "/work/projeto2"
profile = "google-pessoal"

[spaces.projeto3]
path = "/work/projeto3"
profile = "gpt-pessoal"

[spaces.projeto4]
path = "/work/projeto4"
profile = "claude-trabalho"

[spaces.projeto5]
path = "/work/projeto5"
profile = "local-warpgrid"
)TOML";

    wh::HarnessConfig cfg = wh::parse_harness_toml(toml);
    CHECK(cfg.default_profile_id == "local-warpgrid");
    CHECK(cfg.profiles.size() == 5);
    CHECK(cfg.space_bindings.size() == 5);

    wh::ProfileManager pm(cfg);
    CHECK(pm.list().size() == 5);
    CHECK(pm.default_profile_id() == "local-warpgrid");

    // Verify all 5 project spaces resolve to their exact profile.
    CHECK(pm.resolve_for_pane("projeto1", "p1").id == "aistudio-api");
    CHECK(pm.resolve_for_pane("projeto1", "p1").kind == wh::ProfileKind::GoogleAIStudio);
    CHECK(pm.resolve_for_pane("projeto2", "p2").id == "google-pessoal");
    CHECK(pm.resolve_for_pane("projeto2", "p2").kind == wh::ProfileKind::AgyCli);
    CHECK(pm.resolve_for_pane("projeto2", "p2").model == "gemini-4-neon");
    CHECK(pm.resolve_for_pane("projeto3", "p3").id == "gpt-pessoal");
    CHECK(pm.resolve_for_pane("projeto3", "p3").kind == wh::ProfileKind::CodexCli);
    CHECK(pm.resolve_for_pane("projeto4", "p4").id == "claude-trabalho");
    CHECK(pm.resolve_for_pane("projeto4", "p4").kind == wh::ProfileKind::ClaudeCli);
    CHECK(pm.resolve_for_pane("projeto5", "p5").id == "local-warpgrid");
    CHECK(pm.resolve_for_pane("projeto5", "p5").kind == wh::ProfileKind::WarpGrid);

    // Unbound space falls back to default profile.
    CHECK(pm.resolve_for_pane("unbound-space", "px").id == "local-warpgrid");

    // Precedence: pane override > space binding > default profile.
    pm.bind_pane("projeto4:pane-review", "gpt-pessoal");
    CHECK(pm.resolve_for_pane("projeto4", "projeto4:pane-review").id == "gpt-pessoal");
    CHECK(pm.resolve_for_pane("projeto4", "projeto4:pane-main").id == "claude-trabalho");

    // set_default & cycle_profile_id
    CHECK(!pm.set_default("nonexistent"));
    CHECK(pm.set_default("claude-trabalho"));
    CHECK(pm.default_profile_id() == "claude-trabalho");
    CHECK(pm.resolve_for_pane("unbound-space", "px").id == "claude-trabalho");

    std::string c0 = pm.cycle_profile_id("aistudio-api");
    CHECK(c0 == "google-pessoal");
    std::string c1 = pm.cycle_profile_id("local-warpgrid");
    CHECK(c1 == "aistudio-api"); // wraps around
    std::string c2 = pm.cycle_profile_id("unknown-id");
    CHECK(c2 == "aistudio-api");

    // add_or_update updates existing profile in place.
    wh::AccountProfile updated = *pm.get("google-pessoal");
    updated.model = "gemini-4-neon-exp";
    pm.add_or_update(updated);
    CHECK(pm.get("google-pessoal")->model == "gemini-4-neon-exp");
    CHECK(pm.list().size() == 5);

    // mask_secret & mask_profile_secret
    CHECK(wh::mask_secret("AIzaSyABCDEF1234569x2Q") == "AIza...9x2Q");
    CHECK(wh::mask_secret("short") == "*****");
    CHECK(wh::mask_secret("") == "");
    CHECK(wh::mask_secret("<env:GEMINI_API_KEY>") == "<env:GEMINI_API_KEY>");
    CHECK(wh::mask_profile_secret(*pm.get("aistudio-api")) == "<env:GEMINI_API_KEY>");

    // apply_profile_to_config resolves env key at runtime without mutating profile or parent env.
    {
        ScopedEnvVar gem_key("GEMINI_API_KEY", "AIzaSyTestSecretKey9x2Q");
        const auto* aistudio = pm.get("aistudio-api");
        CHECK(aistudio != nullptr);
        CHECK(aistudio->api_key.empty()); // never stored in AccountProfile!

        wh::HarnessConfig applied = wh::apply_profile_to_config(cfg, *aistudio);
        CHECK(applied.provider == "google-aistudio");
        CHECK(applied.endpoint == wh::kDefaultGoogleAIStudioEndpoint);
        CHECK(applied.model_name == "gemini-2.5-pro");
        CHECK(applied.api_key == "AIzaSyTestSecretKey9x2Q");
        CHECK(applied.ctx_hard_limit == 1048576u);
        CHECK(applied.ctx_effective_limit == 131072u);

        // Serialized TOML MUST NOT contain resolved secret!
        std::string serialized = wh::serialize_profiles_toml(pm.list(), pm.default_profile_id());
        CHECK(serialized.find("AIzaSyTestSecretKey9x2Q") == std::string::npos);
        CHECK(serialized.find("api_key_env = \"GEMINI_API_KEY\"") != std::string::npos);

        // Switching to a CLI profile clears api_key so previous key never leaks!
        wh::HarnessConfig switched = wh::apply_profile_to_config(applied, *pm.get("claude-trabalho"));
        CHECK(switched.provider == "claude-cli");
        CHECK(switched.model_name == "claude-opus-4-6");
        CHECK(switched.api_key.empty());
    }
}

void test_strict_env_isolation() {
    std::cout << "[TEST] Strict environment isolation (tilde expansion, API key unsets, overrides)...\n";

    ScopedEnvVar fake_home("HOME", "/home/eduardo-test");
    auto has_unset = [](const wh::IsolatedEnv& e, const std::string& name) {
        return std::find(e.unset_vars.begin(), e.unset_vars.end(), name) != e.unset_vars.end();
    };

    // 1. ClaudeCli work OAuth subscription: sets CLAUDE_CONFIG_DIR, unsets ANTHROPIC_API_KEY.
    {
        wh::AccountProfile p;
        p.id = "claude-trabalho";
        p.kind = wh::ProfileKind::ClaudeCli;
        p.config_dir = "~/.claude-trabalho";
        wh::IsolatedEnv env = wh::build_isolated_env(p);
        CHECK(env.set_vars["CLAUDE_CONFIG_DIR"] == "/home/eduardo-test/.claude-trabalho");
        CHECK(has_unset(env, "ANTHROPIC_API_KEY"));
        CHECK(env.set_vars.find("ANTHROPIC_API_KEY") == env.set_vars.end());
    }

    // 2. ClaudeCli with explicit api_key override: sets ANTHROPIC_API_KEY, does NOT unset it.
    {
        wh::AccountProfile p;
        p.id = "claude-api";
        p.kind = wh::ProfileKind::ClaudeCli;
        p.config_dir = "~/.claude-api";
        p.env_overrides["ANTHROPIC_API_KEY"] = "sk-ant-explicit";
        wh::IsolatedEnv env = wh::build_isolated_env(p);
        CHECK(env.set_vars["CLAUDE_CONFIG_DIR"] == "/home/eduardo-test/.claude-api");
        CHECK(env.set_vars["ANTHROPIC_API_KEY"] == "sk-ant-explicit");
        CHECK(!has_unset(env, "ANTHROPIC_API_KEY"));
    }

    // 3. CodexCli personal subscription: sets CODEX_HOME, unsets OPENAI_API_KEY.
    {
        wh::AccountProfile p;
        p.id = "gpt-pessoal";
        p.kind = wh::ProfileKind::CodexCli;
        p.config_dir = "~/.codex-pessoal";
        wh::IsolatedEnv env = wh::build_isolated_env(p);
        CHECK(env.set_vars["CODEX_HOME"] == "/home/eduardo-test/.codex-pessoal");
        CHECK(has_unset(env, "OPENAI_API_KEY"));
    }

    // 4. AgyCli personal Google subscription: sets XDG_CONFIG_HOME & ANTIGRAVITY_CONFIG_DIR,
    //    unsets BOTH GEMINI_API_KEY & GOOGLE_API_KEY, preserves custom env_overrides.
    {
        wh::AccountProfile p;
        p.id = "google-pessoal";
        p.kind = wh::ProfileKind::AgyCli;
        p.config_dir = "~/.config/warp-harness/profiles/google-pessoal";
        p.env_overrides["CUSTOM_TAG"] = "neon";
        wh::IsolatedEnv env = wh::build_isolated_env(p);
        CHECK(env.set_vars["XDG_CONFIG_HOME"] == "/home/eduardo-test/.config/warp-harness/profiles/google-pessoal");
        CHECK(env.set_vars["ANTIGRAVITY_CONFIG_DIR"] == "/home/eduardo-test/.config/warp-harness/profiles/google-pessoal");
        CHECK(env.set_vars["CUSTOM_TAG"] == "neon");
        CHECK(has_unset(env, "GEMINI_API_KEY"));
        CHECK(has_unset(env, "GOOGLE_API_KEY"));
    }

    // 5. split_cli_args handles quotes without invoking shell.
    {
        auto parts = wh::split_cli_args("--flag \"hello world\" 'a b' --x=1");
        CHECK(parts.size() == 4);
        if (parts.size() == 4) {
            CHECK(parts[0] == "--flag");
            CHECK(parts[1] == "hello world");
            CHECK(parts[2] == "a b");
            CHECK(parts[3] == "--x=1");
        }
    }
}

void test_legacy_cli_masquerade_rejected_nativo_puro() {
    std::cout << "[TEST] Decision 5B (MAKO Nativo Puro): legacy hidden CLI masquerading cleanly rejected (zero subprocesses)...\n";

    ScopedTempDir tmp;
    const std::string canary_file = (tmp.dir / "should_never_execute.txt").string();
    const std::string canary_bin = tmp.write_executable(
        "canary_cli.sh",
        "#!/usr/bin/env bash\n"
        "echo 'VIOLATION: hidden CLI spawned!' > \"" + canary_file + "\"\n"
        "exit 0\n");

    const std::vector<std::tuple<wh::ProfileKind, std::string, std::string, std::string>> cases = {
        {wh::ProfileKind::ClaudeCli, "claude-trabalho", "claude-opus-4-6", "ANTHROPIC_API_KEY"},
        {wh::ProfileKind::AgyCli,    "google-pessoal",  "gemini-4-neon",   "Vertex AI"},
        {wh::ProfileKind::CodexCli,  "gpt-pessoal",     "gpt-5.4",         "OPENAI_API_KEY"},
    };

    for (const auto& [kind, id, model, expected_hint] : cases) {
        wh::AccountProfile prof;
        prof.id          = id;
        prof.kind        = kind;
        prof.model       = model;
        prof.binary_path = canary_bin;

        auto provider = wh::create_provider_for_profile(prof);
        CHECK(provider != nullptr);
        CHECK(dynamic_cast<wh::RejectedLegacyCliProvider*>(provider.get()) != nullptr);

        wh::HarnessConfig cfg = wh::apply_profile_to_config(wh::HarnessConfig{}, prof);
        wh::Message u;
        u.role = wh::Role::User;
        u.content = "Hello";

        std::string err;
        bool chunk_called = false;
        bool ok = provider->stream_chat(
            {u}, {}, cfg,
            [&](const wh::ProviderChunk&) { chunk_called = true; },
            err);
        CHECK(!ok);
        CHECK(!chunk_called);
        CHECK(err.find("Decision 5B") != std::string::npos);
        CHECK(err.find(expected_hint) != std::string::npos);
        CHECK(err.find("WarpGrid") != std::string::npos);

        std::string smol_err;
        std::string smol = provider->complete_smol("Summarize", cfg, smol_err);
        CHECK(smol.empty());
        CHECK(smol_err.find("Decision 5B") != std::string::npos);

        std::string status_json;
        CHECK(!provider->poll_status(cfg, status_json));
    }

    // Critical invariant: NONE of the legacy CLI binaries were ever executed!
    CHECK(!std::filesystem::exists(canary_file));
}

void test_google_aistudio_provider_http_and_https_curl() {
    std::cout << "[TEST] GoogleAIStudioProvider (loopback HTTP SSE + HTTPS curl -K - secret safety)...\n";

    const std::string test_key = "AIzaSyLoopbackSecretKey8899";
    ScopedEnvVar gem_env("GEMINI_API_KEY", test_key);

    // 1. Real POSIX loopback HTTP SSE server test
    LoopbackAIStudioServer server(test_key);
    CHECK(server.start());

    {
        wh::AccountProfile prof;
        prof.id = "aistudio-api";
        prof.kind = wh::ProfileKind::GoogleAIStudio;
        prof.model = "gemini-2.5-pro";
        prof.endpoint = server.endpoint();
        prof.api_key_env = "GEMINI_API_KEY";

        wh::GoogleAIStudioProvider provider(prof);
        wh::HarnessConfig cfg;

        // poll_status check
        std::string status_json;
        CHECK(provider.poll_status(cfg, status_json));
        wh::Json sj;
        CHECK(wh::Json::try_parse(status_json, sj));
        CHECK(sj.get("backend").as_str() == "google-aistudio");
        CHECK(sj.get("model").as_str() == "gemini-2.5-pro");

        // Stream SSE chat
        wh::Message m;
        m.role = wh::Role::User;
        m.content = "Explain prefix caching";

        std::string content, reasoning, finish, err;
        wh::UsageStats usage{};
        bool has_usage = false, got_done = false;

        bool ok = provider.stream_chat(
            {m}, {}, cfg,
            [&](const wh::ProviderChunk& c) {
                content += c.content_delta;
                reasoning += c.reasoning_delta;
                if (!c.finish_reason.empty()) finish = c.finish_reason;
                if (c.has_usage) { usage = c.usage; has_usage = true; }
                if (c.done) got_done = true;
            },
            err);

        CHECK(ok);
        CHECK(err.empty());
        CHECK(content == "Hello from Google AI Studio!");
        CHECK(reasoning == "Planning...");
        CHECK(finish == "stop");
        CHECK(has_usage);
        CHECK(usage.prompt_tokens == 320u);
        CHECK(usage.cached_tokens == 160u);
        CHECK(usage.completion_tokens == 18u);
        CHECK(got_done);
        CHECK(server.last_auth_header() == "Authorization: Bearer " + test_key);
        CHECK(server.last_request_path() == "/v1beta/openai/chat/completions");
        CHECK(server.last_request_body().find("\"gemini-2.5-pro\"") != std::string::npos);

        // complete_smol via loopback HTTP
        std::string smol = provider.complete_smol("Summarize", cfg, err);
        CHECK(err.empty());
        CHECK(smol == "Smol summary from AI Studio");
        CHECK(server.requests_seen() == 2);
    }

    server.stop();

    // 2. HTTPS curl -q -K - secret hygiene test (verify API key NEVER appears in argv, only stdin!)
    ScopedTempDir tmp;
    tmp.write_executable("curl", R"SH(#!/usr/bin/env bash
set -euo pipefail
if [[ "${1:-}" != "-q" ]]; then
  echo "MISSING_DASH_Q_FIRST" >&2
  exit 96
fi
ARGS="$*"
STDIN_CFG="$(cat)"

# Fail loudly if API key ever leaked into process argv!
if [[ "$ARGS" == *"AIzaSyLoopbackSecretKey8899"* ]]; then
  echo "SECURITY_LEAK_IN_ARGV" >&2
  exit 99
fi

# Verify -K - flag is used and Bearer header is delivered via stdin config!
if [[ "$ARGS" != *"-K -"* ]]; then
  echo "MISSING_K_STDIN_FLAG" >&2
  exit 98
fi

if [[ "$STDIN_CFG" != *"Authorization: Bearer AIzaSyLoopbackSecretKey8899"* ]]; then
  echo "MISSING_BEARER_IN_STDIN" >&2
  exit 97
fi

printf 'data: {"choices":[{"index":0,"delta":{"content":"HTTPS SSE "}}]}\n\n'
printf 'data: {"choices":[{"index":0,"delta":{"content":"via curl -K - ok"},"finish_reason":"stop"}]}\n\n'
printf 'data: {"choices":[],"usage":{"prompt_tokens":150,"completion_tokens":12,"prompt_tokens_details":{"cached_tokens":50}}}\n\n'
printf 'data: [DONE]\n\n'
)SH");

    {
        const char* orig_path = std::getenv("PATH");
        ScopedEnvVar path_guard("PATH", tmp.dir.string() + ":" + (orig_path ? orig_path : "/usr/bin:/bin"));

        wh::AccountProfile prof;
        prof.id = "aistudio-https";
        prof.kind = wh::ProfileKind::GoogleAIStudio;
        prof.model = "gemini-2.5-flash";
        prof.api_key_env = "GEMINI_API_KEY";
        prof.binary_path = "/bin/false"; // H1: untrusted binary_path MUST be ignored!

        wh::GoogleAIStudioProvider provider(prof);
        wh::HarnessConfig cfg;
        wh::Message m; m.role = wh::Role::User; m.content = "Ping HTTPS";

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
        CHECK(text == "HTTPS SSE via curl -K - ok");
        CHECK(u.prompt_tokens == 150u);
        CHECK(u.cached_tokens == 50u);
        CHECK(u.completion_tokens == 12u);
        CHECK(done);
    }

    // 3. Missing API key fails cleanly with descriptive error.
    {
        wh::AccountProfile prof;
        prof.id = "aistudio-missing-key";
        prof.kind = wh::ProfileKind::GoogleAIStudio;
        prof.api_key_env = "WH_DEFINITELY_UNSET_KEY_999";

        wh::GoogleAIStudioProvider provider(prof);
        wh::HarnessConfig cfg;
        std::string err;
        wh::Message m; m.role = wh::Role::User; m.content = "Hello";
        bool ok = provider.stream_chat({m}, {}, cfg, nullptr, err);
        CHECK(!ok);
        CHECK(!err.empty());
    }
}

void test_provider_factory_all_kinds() {
    std::cout << "[TEST] create_provider_for_profile factory (MAKO Nativo Puro direct providers + legacy CLI rejection)...\n";

    auto make_prof = [](wh::ProfileKind k, const std::string& id) {
        wh::AccountProfile p;
        p.id = id;
        p.kind = k;
        p.model = "test-model";
        return p;
    };

    auto p_wg  = wh::create_provider_for_profile(make_prof(wh::ProfileKind::WarpGrid, "wg"));
    auto p_oai = wh::create_provider_for_profile(make_prof(wh::ProfileKind::OpenAICompat, "oai"));
    auto p_ais = wh::create_provider_for_profile(make_prof(wh::ProfileKind::GoogleAIStudio, "ais"));
    auto p_or  = wh::create_provider_for_profile(make_prof(wh::ProfileKind::OpenRouter, "or"));
    auto p_di  = wh::create_provider_for_profile(make_prof(wh::ProfileKind::DeepInfra, "di"));
    auto p_cld = wh::create_provider_for_profile(make_prof(wh::ProfileKind::ClaudeCli, "cld"));
    auto p_agy = wh::create_provider_for_profile(make_prof(wh::ProfileKind::AgyCli, "agy"));
    auto p_cdx = wh::create_provider_for_profile(make_prof(wh::ProfileKind::CodexCli, "cdx"));
    auto p_mck = wh::create_provider_for_profile(make_prof(wh::ProfileKind::Mock, "mck"));

    wh::AccountProfile ant_prof = make_prof(wh::ProfileKind::OpenAICompat, "nuvem-anthropic");
    ant_prof.endpoint = wh::kDefaultAnthropicEndpoint;
    ant_prof.api_key_env = "ANTHROPIC_API_KEY";
    auto p_ant = wh::create_provider_for_profile(ant_prof);

    wh::AccountProfile resp_prof = make_prof(wh::ProfileKind::OpenAICompat, "nuvem-openai");
    resp_prof.endpoint = wh::kDefaultOpenAIResponsesEndpoint;
    resp_prof.api_key_env = "OPENAI_API_KEY";
    auto p_resp = wh::create_provider_for_profile(resp_prof);

    wh::AccountProfile vtx_prof = make_prof(wh::ProfileKind::GoogleAIStudio, "nuvem-vertex");
    vtx_prof.env_overrides["MAKO_NATIVE_PROVIDER"] = "vertex-gemini";
    vtx_prof.env_overrides["GOOGLE_CLOUD_PROJECT"] = "my-gcp-project";
    auto p_vtx = wh::create_provider_for_profile(vtx_prof);

    CHECK(dynamic_cast<wh::WarpGridProvider*>(p_wg.get()) != nullptr);
    CHECK(dynamic_cast<wh::OpenAICompatProvider*>(p_wg.get()) != nullptr);
    CHECK(dynamic_cast<wh::OpenAICompatProvider*>(p_oai.get()) != nullptr);
    CHECK(dynamic_cast<wh::GoogleAIStudioProvider*>(p_ais.get()) != nullptr);
    CHECK(dynamic_cast<wh::OpenRouterProvider*>(p_or.get()) != nullptr);
    CHECK(dynamic_cast<wh::DeepInfraProvider*>(p_di.get()) != nullptr);
    CHECK(dynamic_cast<wh::AnthropicNativeProvider*>(p_ant.get()) != nullptr);
    CHECK(dynamic_cast<wh::OpenAIResponsesNativeProvider*>(p_resp.get()) != nullptr);
    CHECK(dynamic_cast<wh::GoogleVertexGeminiNativeProvider*>(p_vtx.get()) != nullptr);
    CHECK(dynamic_cast<wh::RejectedLegacyCliProvider*>(p_cld.get()) != nullptr);
    CHECK(dynamic_cast<wh::RejectedLegacyCliProvider*>(p_agy.get()) != nullptr);
    CHECK(dynamic_cast<wh::RejectedLegacyCliProvider*>(p_cdx.get()) != nullptr);
    CHECK(dynamic_cast<wh::MockProvider*>(p_mck.get()) != nullptr);
}

} // namespace

int main() {
    test_toml_and_profile_manager();
    test_strict_env_isolation();
    test_legacy_cli_masquerade_rejected_nativo_puro();
    test_google_aistudio_provider_http_and_https_curl();
    test_provider_factory_all_kinds();

    std::cout << "\n=== P2 Profiles & Native Direct-API Providers Tests: "
              << g_passed << " passed, " << g_failed << " failed ===\n";
    return g_failed == 0 ? 0 : 1;
}
