// Comprehensive unit tests for Workstream B3:
// HTTP/1.1 + SSE client, OpenAICompatProvider + MockProvider, SafetyPolicy + HookRunner + WorktreeSandbox,
// Unified Diff + Hunk Applier, ToolRegistry, and Lazy MCP Stdio Client.

#include "harness/agent_loop.hpp"
#include "harness/hooks.hpp"
#include "harness/http_client.hpp"
#include "harness/json.hpp"
#include "harness/provider.hpp"
#include "harness/tools.hpp"
#include "harness/types.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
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

std::string chunk_encode(const std::string& s) {
    char hdr[32];
    std::snprintf(hdr, sizeof(hdr), "%zx\r\n", s.size());
    return std::string(hdr) + s + "\r\n";
}

// Lightweight loopback POSIX HTTP/1.1 server for end-to-end tests.
class LoopbackHttpServer {
    int               listen_fd_ = -1;
    uint16_t          port_      = 0;
    std::atomic<bool> stop_{false};
    std::thread       worker_;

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

        if (method == "GET" && path == "/status") {
            bool has_auth = headers.find("Authorization: Bearer warp-secret-123") != std::string::npos;
            std::string json = std::string("{\"backend\":\"vulkan\",\"model\":\"qwen3-8b\",") +
                               "\"auth_ok\":" + (has_auth ? "true" : "false") +
                               ",\"kv_blocks_used\":128,\"kv_blocks_total\":2048,\"decode_tok_s\":54.2}";
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                               std::to_string(json.size()) + "\r\nConnection: close\r\n\r\n" + json;
            send_str(cfd, resp);
        } else if (method == "GET" && path == "/chunked-json") {
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                               "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n" +
                               chunk_encode("{\"ok\":") +
                               chunk_encode("true,\"items\":[1,2,3]}") +
                               "0\r\n\r\n";
            send_str(cfd, resp);
        } else if (method == "POST" && path == "/echo") {
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            send_str(cfd, resp);
        } else if (method == "POST" && path == "/sse-content-length") {
            std::string sse =
                "data: {\"choices\":[{\"delta\":{\"content\":\"alpha\"}}]}\n\n"
                "data: {\"choices\":[{\"delta\":{\"content\":\"-beta\"},\"finish_reason\":\"stop\"}]}\n\n"
                "data: [DONE]\n\n";
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: " +
                               std::to_string(sse.size()) + "\r\nConnection: close\r\n\r\n" + sse;
            send_str(cfd, resp);
        } else if (method == "POST" && path == "/v1/chat/completions") {
            wh::Json req;
            wh::Json::try_parse(body, req);
            bool stream = req.get("stream").as_bool(false);
            if (!stream) {
                std::string model = req.get("model").as_str("unknown");
                wh::Json out = wh::Json::object();
                wh::Json choices = wh::Json::array();
                wh::Json c0 = wh::Json::object();
                wh::Json msg = wh::Json::object();
                msg["role"] = "assistant";
                msg["content"] = "smol-summary-from:" + model;
                c0["message"] = std::move(msg);
                choices.push(std::move(c0));
                out["choices"] = std::move(choices);
                std::string s = out.dump();
                std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                                   std::to_string(s.size()) + "\r\nConnection: close\r\n\r\n" + s;
                send_str(cfd, resp);
            } else {
                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                                  "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
                send_str(cfd, hdr);

                // Deliberately split an SSE event across two HTTP chunks to test incremental decoding.
                std::string ev1 = "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"Check file first.\"}}]}\n\n";
                send_str(cfd, chunk_encode(ev1.substr(0, 22)));
                send_str(cfd, chunk_encode(ev1.substr(22)));

                send_str(cfd, chunk_encode("data: {\"choices\":[{\"delta\":{\"content\":\"Hello \"}}]}\n\n"));
                send_str(cfd, chunk_encode("data: {\"choices\":[{\"delta\":{\"content\":\"WarpGrid!\"}}]}\n\n"));
                send_str(cfd, chunk_encode(
                    "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_42\","
                    "\"type\":\"function\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\"}}]}}]}\n\n"));
                send_str(cfd, chunk_encode(
                    "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
                    "\"function\":{\"arguments\":\"\\\"src/main.cpp\\\"}\"}}]}}]}\n\n"));
                send_str(cfd, chunk_encode(
                    "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n"));
                send_str(cfd, chunk_encode(
                    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":1024,"
                    "\"prompt_tokens_details\":{\"cached_tokens\":960},\"completion_tokens\":32}}\n\n"));
                send_str(cfd, chunk_encode(
                    "data: {\"timings\":{\"predicted_per_second\":42,\"cache_n\":960}}\n\n"));
                send_str(cfd, chunk_encode("data: [DONE]\n\n"));
                send_str(cfd, "0\r\n\r\n");
            }
        } else {
            std::string msg = "not found";
            std::string resp = "HTTP/1.1 404 Not Found\r\nContent-Length: " +
                               std::to_string(msg.size()) + "\r\nConnection: close\r\n\r\n" + msg;
            send_str(cfd, resp);
        }
        ::close(cfd);
    }

public:
    bool start() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd_ < 0) return false;
        int opt = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        addr.sin_port = 0; // ephemeral port

        if (::bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) return false;
        socklen_t len = sizeof(addr);
        if (::getsockname(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), &len) != 0) return false;
        port_ = ::ntohs(addr.sin_port);
        if (::listen(listen_fd_, 16) != 0) return false;

        worker_ = std::thread([this]() {
            while (!stop_.load()) {
                struct pollfd pfd{};
                pfd.fd = listen_fd_;
                pfd.events = POLLIN;
                int prc = ::poll(&pfd, 1, 50);
                if (prc <= 0) continue;
                int cfd = ::accept(listen_fd_, nullptr, nullptr);
                if (cfd >= 0) handle_client(cfd);
            }
        });
        return true;
    }

    void stop() {
        stop_.store(true);
        if (worker_.joinable()) worker_.join();
        if (listen_fd_ >= 0) { ::close(listen_fd_); listen_fd_ = -1; }
    }

    ~LoopbackHttpServer() { stop(); }

    std::string base_url() const { return "http://127.0.0.1:" + std::to_string(port_); }
};

void test_http_and_provider() {
    LoopbackHttpServer srv;
    CHECK(srv.start());
    std::string base = srv.base_url();

    // 1. http_get + Bearer auth + JSON parsing
    auto r_status = wh::http_get(base + "/status", 3000, "warp-secret-123");
    CHECK(r_status.error.empty());
    CHECK(r_status.status_code == 200);
    wh::Json j_status;
    CHECK(wh::Json::try_parse(r_status.body, j_status));
    CHECK(j_status.get("backend").as_str() == "vulkan");
    CHECK(j_status.get("auth_ok").as_bool(false) == true);
    CHECK(j_status.get("kv_blocks_used").as_int() == 128);

    // 2. Chunked http_get
    auto r_chunked = wh::http_get(base + "/chunked-json", 3000);
    CHECK(r_chunked.error.empty());
    CHECK(r_chunked.status_code == 200);
    wh::Json j_ch;
    CHECK(wh::Json::try_parse(r_chunked.body, j_ch));
    CHECK(j_ch.get("ok").as_bool(false) == true);
    CHECK(j_ch.get("items").as_arr().size() == 3);

    // 3. http_post_json
    auto r_echo = wh::http_post_json(base + "/echo", "{\"hello\":\"world\"}", 3000);
    CHECK(r_echo.error.empty());
    CHECK(r_echo.status_code == 200);
    CHECK(r_echo.body == "{\"hello\":\"world\"}");

    // 4. Content-Length SSE streaming
    std::string cl_err;
    std::vector<std::string> cl_lines;
    bool cl_ok = wh::http_post_sse(
        base + "/sse-content-length", "{}",
        [&](const std::string& d) {
            cl_lines.push_back(d);
            return d != "[DONE]";
        },
        cl_err, 5000);
    CHECK(cl_ok);
    CHECK(cl_err.empty());
    CHECK(cl_lines.size() == 3);
    CHECK(cl_lines.back() == "[DONE]");

    // 5. OpenAICompatProvider end-to-end: chunked SSE stream_chat + poll_status + complete_smol
    wh::HarnessConfig cfg;
    cfg.endpoint = base;
    cfg.api_key = "warp-secret-123";
    cfg.model_name = "qwen3-8b";
    cfg.smol_model = "qwen3-1.7b";
    cfg.smol_endpoint = base;

    wh::OpenAICompatProvider prov;

    std::string status_out;
    CHECK(prov.poll_status(cfg, status_out));
    CHECK(status_out.find("\"vulkan\"") != std::string::npos);

    std::vector<wh::Message> msgs;
    wh::Message u;
    u.role = wh::Role::User;
    u.content = "Inspect src/main.cpp";
    msgs.push_back(u);

    wh::ToolRegistry reg(".");
    std::string acc_content, acc_reasoning, finish_reason, stream_err;
    std::vector<wh::ToolCall> acc_calls;
    wh::UsageStats usage{};
    bool saw_usage = false;
    bool saw_timings = false;
    bool saw_done = false;

    bool ok = prov.stream_chat(
        msgs, reg.get_tool_schemas(), cfg,
        [&](const wh::ProviderChunk& c) {
            acc_content += c.content_delta;
            acc_reasoning += c.reasoning_delta;
            if (!c.finish_reason.empty()) finish_reason = c.finish_reason;
            for (const auto& tc : c.tool_calls) acc_calls.push_back(tc);
            if (c.has_usage) { saw_usage = true; usage = c.usage; }
            if (c.usage.decode_tok_s == 42.0f) {
                saw_timings = true;
                CHECK(!c.has_usage && !c.usage.measured && c.usage.cached_tokens == 0);
            }
            if (c.done) saw_done = true;
        },
        stream_err);

    CHECK(ok);
    CHECK(stream_err.empty());
    CHECK(acc_reasoning == "Check file first.");
    CHECK(acc_content == "Hello WarpGrid!");
    CHECK(finish_reason == "tool_calls");
    CHECK(acc_calls.size() == 1);
    if (acc_calls.size() == 1) {
        CHECK(acc_calls[0].id == "call_42");
        CHECK(acc_calls[0].name == "read_file");
        CHECK(acc_calls[0].arguments_json == "{\"path\":\"src/main.cpp\"}");
    }
    CHECK(saw_timings);
    CHECK(saw_usage && usage.measured);
    CHECK(usage.prompt_tokens == 1024);
    CHECK(usage.cached_tokens == 960);
    CHECK(usage.completion_tokens == 32);
    CHECK(saw_done);

    // 6. complete_smol uses cfg.smol_model
    std::string smol_err;
    std::string smol_res = prov.complete_smol("Summarize session", cfg, smol_err);
    CHECK(smol_err.empty());
    CHECK(smol_res == "smol-summary-from:qwen3-1.7b");

    // 7. MockProvider deterministic behavior
    wh::MockProvider mock;
    wh::UsageStats mu{512, 448, 24, 90.0f, 600.0f};
    mock.enqueue_tool_calls({{"c1", "list_files", "{}"}}, "Listing files.", "Plan: list", mu);
    mock.enqueue_smol("Mock smol handoff");
    mock.set_status_json("{\"backend\":\"mock\"}");

    std::string mc, mr, merr;
    std::vector<wh::ToolCall> mcalls;
    wh::UsageStats musage{};
    CHECK(mock.stream_chat(msgs, {}, cfg, [&](const wh::ProviderChunk& c) {
        mc += c.content_delta;
        mr += c.reasoning_delta;
        for (const auto& tc : c.tool_calls) mcalls.push_back(tc);
        if (c.has_usage) musage = c.usage;
    }, merr));
    CHECK(mc == "Listing files.");
    CHECK(mr == "Plan: list");
    CHECK(mcalls.size() == 1 && mcalls[0].name == "list_files");
    CHECK(musage.cached_tokens == 448);
    CHECK(mock.complete_smol("p", cfg, merr) == "Mock smol handoff");
    std::string mstatus;
    CHECK(mock.poll_status(cfg, mstatus) && mstatus == "{\"backend\":\"mock\"}");
    CHECK(mock.call_count() == 1);

    srv.stop();
}

void test_safety_policy_and_hooks() {
    namespace fs = std::filesystem;
    fs::path tmp_root = fs::temp_directory_path() / ("wh_test_b3_safety_" + std::to_string(::getpid()));
    fs::path ws = tmp_root / "workspace";
    fs::path sibling = tmp_root / "workspace2";
    fs::remove_all(tmp_root);
    fs::create_directories(ws / "src");
    fs::create_directories(sibling);
    {
        std::ofstream(ws / "src" / "app.cpp") << "int main() { return 0; }\n";
        std::ofstream(sibling / "secret.txt") << "outside\n";
    }
    fs::create_symlink(sibling / "secret.txt", ws / "evil_link.txt");

    // Path confinement tests
    CHECK(wh::SafetyPolicy::is_path_within_workspace(ws.string(), "src/app.cpp"));
    CHECK(wh::SafetyPolicy::is_path_within_workspace(ws.string(), (ws / "src/new_file.cpp").string()));
    CHECK(!wh::SafetyPolicy::is_path_within_workspace(ws.string(), "../../etc/passwd"));
    CHECK(!wh::SafetyPolicy::is_path_within_workspace(ws.string(), "/etc/passwd"));
    CHECK(!wh::SafetyPolicy::is_path_within_workspace(ws.string(), "../workspace2/secret.txt"));
    CHECK(!wh::SafetyPolicy::is_path_within_workspace(ws.string(), (sibling / "secret.txt").string()));
    CHECK(!wh::SafetyPolicy::is_path_within_workspace(ws.string(), "evil_link.txt")); // symlink escape!

    // Safety modes
    wh::SafetyPolicy ro(wh::SafetyMode::ReadOnly, ws.string());
    CHECK(ro.check_tool("read_file", "src/app.cpp").action == wh::HookAction::Allow);
    CHECK(ro.check_tool("edit_file", "src/app.cpp").action == wh::HookAction::Block);
    CHECK(ro.check_tool("run_command").action == wh::HookAction::Block);
    CHECK(ro.check_tool("read_file", "../../etc/passwd").action == wh::HookAction::Block);

    wh::SafetyPolicy ask(wh::SafetyMode::AskWrites, ws.string());
    CHECK(ask.check_tool("read_file", "src/app.cpp").action == wh::HookAction::Allow);
    CHECK(ask.check_tool("edit_file", "src/app.cpp").action == wh::HookAction::Ask);
    CHECK(ask.check_tool("run_command").action == wh::HookAction::Ask);
    CHECK(ask.check_tool("edit_file", "../../etc/passwd").action == wh::HookAction::Block);

    wh::SafetyPolicy wt(wh::SafetyMode::AutoWorktree, ws.string());
    CHECK(wt.check_tool("edit_file", "src/app.cpp").action == wh::HookAction::Allow);
    CHECK(wt.check_tool("run_command").action == wh::HookAction::Allow);
    CHECK(wt.check_tool("edit_file", "../../etc/passwd").action == wh::HookAction::Block);

    // HookRunner tests: exit 0 (Allow) vs exit 2 (Block with reason from JSON stdin)
    wh::HookRunner runner;
    runner.set_cwd(ws.string());
    runner.set_pre_tool_hook(
        "payload=$(cat); "
        "case \"$payload\" in "
        "  *\"rm -rf\"*) echo '{\"reason\":\"destructive rm blocked by hook\"}' >&2; exit 2 ;; "
        "  *) echo 'ok'; exit 0 ;; "
        "esac");

    wh::Json safe_args = wh::Json::object();
    safe_args["cmd"] = "echo hello";
    auto ok_out = runner.run_pre_tool("run_command", safe_args);
    CHECK(ok_out.action == wh::HookAction::Allow);
    CHECK(ok_out.exit_code == 0);

    // Also test shell-injection resistance in payload (must NOT execute $(touch ...)).
    fs::path sentinel = tmp_root / "injected_file";
    wh::Json dangerous_args = wh::Json::object();
    dangerous_args["cmd"] = "rm -rf / $(touch " + sentinel.string() + ")";
    auto blk_out = runner.run_pre_tool("run_command", dangerous_args);
    CHECK(blk_out.action == wh::HookAction::Block);
    CHECK(blk_out.exit_code == 2);
    CHECK(blk_out.reason == "destructive rm blocked by hook");
    CHECK(!fs::exists(sentinel));

    fs::remove_all(tmp_root);
}

void test_diff_and_hunk_applier() {
    std::string before =
        "line 01\n"
        "line 02 old\n"
        "line 03\n"
        "line 04\n"
        "line 05\n"
        "line 06\n"
        "line 07\n"
        "line 08\n"
        "line 09\n"
        "line 10\n"
        "line 11\n"
        "line 12\n"
        "line 13\n"
        "line 14\n"
        "line 15 old\n"
        "line 16\n";

    std::string after =
        "line 01\n"
        "line 02 NEW_A\n"
        "line 02 EXTRA\n"
        "line 03\n"
        "line 04\n"
        "line 05\n"
        "line 06\n"
        "line 07\n"
        "line 08\n"
        "line 09\n"
        "line 10\n"
        "line 11\n"
        "line 12\n"
        "line 13\n"
        "line 14\n"
        "line 15 NEW_B\n"
        "line 16\n";

    wh::FileDiff diff = wh::compute_file_diff("demo.txt", before, after);
    CHECK(diff.hunks.size() == 2);
    CHECK(diff.added == 3);
    CHECK(diff.removed == 2);
    CHECK(diff.hunks[0].header.rfind("@@ -", 0) == 0);
    CHECK(diff.hunks[1].header.rfind("@@ -", 0) == 0);

    // Accept hunk 1, reject hunk 2 -> exact expected file!
    diff.hunks[0].decision = wh::HunkDecision::Accepted;
    diff.hunks[1].decision = wh::HunkDecision::Rejected;
    std::string partial_1 = wh::apply_accepted_hunks(diff);
    std::string expected_1 =
        "line 01\n"
        "line 02 NEW_A\n"
        "line 02 EXTRA\n"
        "line 03\n"
        "line 04\n"
        "line 05\n"
        "line 06\n"
        "line 07\n"
        "line 08\n"
        "line 09\n"
        "line 10\n"
        "line 11\n"
        "line 12\n"
        "line 13\n"
        "line 14\n"
        "line 15 old\n"
        "line 16\n";
    CHECK(partial_1 == expected_1);

    // Reject hunk 1, accept hunk 2
    diff.hunks[0].decision = wh::HunkDecision::Rejected;
    diff.hunks[1].decision = wh::HunkDecision::Accepted;
    std::string partial_2 = wh::apply_accepted_hunks(diff);
    std::string expected_2 =
        "line 01\n"
        "line 02 old\n"
        "line 03\n"
        "line 04\n"
        "line 05\n"
        "line 06\n"
        "line 07\n"
        "line 08\n"
        "line 09\n"
        "line 10\n"
        "line 11\n"
        "line 12\n"
        "line 13\n"
        "line 14\n"
        "line 15 NEW_B\n"
        "line 16\n";
    CHECK(partial_2 == expected_2);

    // Accept all == after; Reject all == before
    diff.hunks[0].decision = wh::HunkDecision::Accepted;
    diff.hunks[1].decision = wh::HunkDecision::Accepted;
    CHECK(wh::apply_accepted_hunks(diff) == after);

    diff.hunks[0].decision = wh::HunkDecision::Rejected;
    diff.hunks[1].decision = wh::HunkDecision::Rejected;
    CHECK(wh::apply_accepted_hunks(diff) == before);

    // Pure insertion & pure deletion edge cases
    wh::FileDiff ins = wh::compute_file_diff("new.txt", "", "alpha\nbeta\n");
    CHECK(ins.hunks.size() == 1);
    ins.hunks[0].decision = wh::HunkDecision::Accepted;
    CHECK(wh::apply_accepted_hunks(ins) == "alpha\nbeta\n");

    wh::FileDiff del = wh::compute_file_diff("del.txt", "alpha\nbeta\n", "");
    CHECK(del.hunks.size() == 1);
    del.hunks[0].decision = wh::HunkDecision::Accepted;
    CHECK(wh::apply_accepted_hunks(del) == "");
}

void test_tool_registry_and_mcp_stdio() {
    namespace fs = std::filesystem;
    fs::path ws = fs::temp_directory_path() / ("wh_test_b3_tools_" + std::to_string(::getpid()));
    fs::remove_all(ws);
    fs::create_directories(ws / "sub");
    {
        std::ofstream(ws / "hello.txt") << "one\ntwo\nthree\nfour\n";
        std::ofstream(ws / "sub" / "code.cpp") << "int magic_value = 42;\n";
    }

    wh::ToolRegistry reg(ws.string());

    // Deterministic sorted schema order
    auto schemas = reg.get_tool_schemas();
    CHECK(schemas.size() == 5);
    CHECK(schemas[0].first == "edit_file");
    CHECK(schemas[1].first == "grep_search");
    CHECK(schemas[2].first == "list_files");
    CHECK(schemas[3].first == "read_file");
    CHECK(schemas[4].first == "run_command");

    // Built-in tools
    auto r_read = reg.read_file("hello.txt", 2, 3);
    CHECK(r_read.exit_code == 0);
    CHECK(r_read.output == "2: two\n3: three\n");

    auto r_preview = reg.edit_file("hello.txt", "two", "TWO_EDITED", /*preview_only=*/true);
    CHECK(r_preview.ok && !r_preview.applied && r_preview.diff.hunks.size() == 1);
    CHECK(reg.read_file("hello.txt", 2, 2).output == "2: two\n"); // untouched on disk

    auto r_apply = reg.edit_file("hello.txt", "two", "TWO_EDITED", /*preview_only=*/false);
    CHECK(r_apply.ok && r_apply.applied);
    CHECK(reg.read_file("hello.txt", 2, 2).output == "2: TWO_EDITED\n");

    auto r_list = reg.list_files(".", 50);
    CHECK(r_list.exit_code == 0);
    CHECK(r_list.output.find("hello.txt") != std::string::npos);
    CHECK(r_list.output.find("sub/code.cpp") != std::string::npos);

    auto r_grep = reg.grep_search("magic_value", ".");
    CHECK(r_grep.exit_code == 0);
    CHECK(r_grep.output.find("sub/code.cpp:1:int magic_value = 42;") != std::string::npos);

    auto r_cmd = reg.run_command("printf 'ok-run'", 5000);
    CHECK(r_cmd.exit_code == 0);
    CHECK(r_cmd.output == "ok-run");

    // Inline /bin/sh JSON-RPC 2.0 mock MCP server
    const std::string mock_mcp_sh =
        "while IFS= read -r line; do\n"
        "  id=$(printf '%s' \"$line\" | sed -n 's/.*\"id\":\\([0-9][0-9]*\\).*/\\1/p')\n"
        "  case \"$line\" in\n"
        "    *'\"method\":\"initialize\"'*)\n"
        "      printf '{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"protocolVersion\":\"2024-11-05\",\"serverInfo\":{\"name\":\"mock-mcp\",\"version\":\"1.0\"}}}\\n' \"$id\"\n"
        "      ;;\n"
        "    *'\"method\":\"tools/list\"'*)\n"
        "      printf '{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"tools\":["
                "{\"name\":\"calc_sum\",\"description\":\"Add two integers\\\\nwith extra detail\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"integer\"},\"b\":{\"type\":\"integer\"}},\"required\":[\"a\",\"b\"]}},"
                "{\"name\":\"ping_srv\",\"description\":\"Simple health ping\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}"
                "]}}\\n' \"$id\"\n"
        "      ;;\n"
        "    *'\"method\":\"tools/call\"'*)\n"
        "      printf '{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"mcp_sum_result=7\"}],\"isError\":false}}\\n' \"$id\"\n"
        "      ;;\n"
        "  esac\n"
        "done\n";

    auto mcp = std::make_shared<wh::McpStdioClient>();
    std::string mcp_err;
    CHECK(mcp->start_shell(mock_mcp_sh, mcp_err));
    CHECK(mcp->is_running());
    CHECK(mcp->initialize(mcp_err, 5000));
    CHECK(mcp->is_initialized());

    std::vector<wh::McpToolSummary> summaries;
    CHECK(mcp->list_tools(summaries, mcp_err, 5000));
    CHECK(summaries.size() == 2);
    if (summaries.size() == 2) {
        CHECK(summaries[0].name == "calc_sum");
        CHECK(summaries[0].one_line_summary == "Add two integers with extra detail");
        CHECK(!summaries[0].schema_loaded);
        CHECK(summaries[0].full_schema_json.empty());
    }
    CHECK(!mcp->is_schema_loaded("calc_sum"));
    CHECK(!mcp->is_schema_loaded("ping_srv"));

    reg.register_mcp_client("mock", mcp);
    // Before lazy activation, full MCP schemas are NOT in frozen tool_schemas!
    CHECK(reg.get_tool_schemas().size() == 5);
    CHECK(reg.get_mcp_compact_index().size() == 2);

    // Lazy load single tool schema on demand
    std::string lazy_schema;
    CHECK(mcp->get_tool_schema("calc_sum", lazy_schema));
    CHECK(mcp->is_schema_loaded("calc_sum"));
    CHECK(!mcp->is_schema_loaded("ping_srv"));
    CHECK(lazy_schema.find("\"calc_sum\"") != std::string::npos);
    CHECK(reg.get_tool_schemas().size() == 6); // 5 built-in + 1 lazily loaded MCP tool

    // Execute MCP tool via direct call_tool and via ToolRegistry::execute
    wh::Json call_args = wh::Json::object();
    call_args["a"] = 3;
    call_args["b"] = 4;
    std::string call_res;
    bool is_err = true;
    CHECK(mcp->call_tool("calc_sum", call_args, call_res, is_err, mcp_err, 5000));
    CHECK(!is_err);
    CHECK(call_res == "mcp_sum_result=7");

    wh::ToolCall tc{"call_mcp_1", "calc_sum", call_args.dump()};
    auto exec_tr = reg.execute(tc);
    CHECK(exec_tr.exit_code == 0);
    CHECK(exec_tr.output == "mcp_sum_result=7");

    mcp->stop();
    CHECK(!mcp->is_running());
    fs::remove_all(ws);
}

void test_worktree_sandbox() {
    namespace fs = std::filesystem;
    fs::path repo = fs::temp_directory_path() / ("wh_test_b3_git_" + std::to_string(::getpid()));
    fs::remove_all(repo);
    fs::create_directories(repo);

    auto run_git = [&](const std::string& cmd) {
        return wh::detail::run_process_with_stdin({"/bin/sh", "-c", cmd}, "", 10000, repo.string()).exit_code;
    };

    CHECK(run_git("git init -q && git config user.email test@local && git config user.name Test && "
                  "echo hi > a.txt && git add a.txt && git commit -q -m init") == 0);

    std::string wt_path;
    std::string err;
    CHECK(wh::WorktreeSandbox::create_isolated_worktree(repo.string(), "sandbox/test-wt", wt_path, err));
    CHECK(err.empty());
    CHECK(!wt_path.empty());
    CHECK(fs::exists(fs::path(wt_path) / "a.txt"));

    CHECK(wh::WorktreeSandbox::remove_worktree(repo.string(), wt_path, &err));
    CHECK(!fs::exists(wt_path));

    fs::remove_all(repo);
}

void test_truncation_auto_recovery_and_ctx_sync() {
    namespace fs = std::filesystem;
    struct TruncatingProvider final : wh::LlmProvider {
        struct Step {
            std::string reasoning;
            std::string content;
            std::string finish_reason;
        };
        std::vector<Step> steps;
        std::vector<uint32_t> observed_max_tokens;
        size_t idx = 0;

        bool poll_status(const wh::HarnessConfig&, std::string& out_json) override {
            out_json = R"({"max_seq_len":65536,"kv_cache":{"blocks_used":64,"blocks_total":1024}})";
            return true;
        }
        std::string complete_smol(const std::string&, const wh::HarnessConfig&, std::string&) override {
            return "summary";
        }
        bool stream_chat(const std::vector<wh::Message>&,
                         const std::vector<std::pair<std::string, std::string>>&,
                         const wh::HarnessConfig& cfg,
                         const std::function<void(const wh::ProviderChunk&)>& cb,
                         std::string& err_out) override {
            observed_max_tokens.push_back(cfg.max_output_tokens);
            if (idx >= steps.size()) {
                err_out = "no more steps";
                return false;
            }
            const auto s = steps[idx++];
            wh::ProviderChunk ch;
            ch.reasoning_delta = s.reasoning;
            ch.content_delta   = s.content;
            ch.finish_reason   = s.finish_reason;
            ch.has_usage       = true;
            ch.usage.prompt_tokens     = 300;
            ch.usage.completion_tokens = 4096;
            cb(ch);
            return true;
        }
    };

    fs::path ws = fs::temp_directory_path() / ("wh_test_b3_trunc_" + std::to_string(::getpid()));
    fs::remove_all(ws);
    fs::create_directories(ws);

    wh::HarnessConfig cfg;
    cfg.provider          = "mock";
    cfg.workspace_dir     = ws.string();
    cfg.ctx_hard_limit    = 131072;
    cfg.ctx_effective_limit = 98304;
    cfg.max_output_tokens = 4096;

    auto prov = std::make_shared<TruncatingProvider>();
    // Turn 1: Round 0 truncates empty during thinking -> auto-recovers with bumped max_output_tokens -> Round 1 succeeds!
    prov->steps.push_back({"Long reasoning about 3D game...", "", "length"});
    prov->steps.push_back({"Short plan.", "Jogo 3D Saci criado!", "stop"});
    // Turn 2: Partial content truncates at max_tokens -> auto-continues seamlessly!
    prov->steps.push_back({"", "Parte 1 do codigo ", "length"});
    prov->steps.push_back({"", "Parte 2 completa!", "stop"});

    wh::AgentEngine engine(cfg, prov);
    engine.poll_warpgrid_status(false);
    // Server max_seq_len (65536) clamped ctx_hard_limit down from 131072!
    CHECK(engine.config().ctx_hard_limit == 65536u);
    CHECK(engine.config().ctx_effective_limit <= 49152u);

    wh::AgentEngine::TurnCallbacks cb;
    auto r1 = engine.run_turn("Gere uma versao 3d do jogo super mario", cb);
    CHECK(r1.ok);
    CHECK(r1.assistant_text.find("Jogo 3D Saci criado!") != std::string::npos);
    CHECK(prov->observed_max_tokens.size() == 2);
    CHECK(prov->observed_max_tokens[0] == 4096u);
    CHECK(prov->observed_max_tokens[1] >= 16384u);

    auto r2 = engine.run_turn("Continue escrevendo o codigo longo", cb);
    CHECK(r2.ok);
    CHECK(r2.assistant_text.find("Parte 1 do codigo") != std::string::npos);
    CHECK(r2.assistant_text.find("Parte 2 completa!") != std::string::npos);

    fs::remove_all(ws);
}

void test_harness2_and_specialist_subagents() {
    using namespace wh;
    std::cout << "[TEST 7] Harness² 8-file scaffold, EXPERIENCE.md retrieval, invoke_subagent & Propose-Probe-Compose...\n";
    namespace fs = std::filesystem;
    const fs::path ws = fs::temp_directory_path() / ("mako_h2_test_" + std::to_string(::getpid()));
    fs::remove_all(ws);
    fs::create_directories(ws);

    // 1. Domain detection & 8-file scaffold
    CHECK(Harness2Manager::detect_project_domain("/tmp/my-studio3d-repo") == "studio3d");
    CHECK(Harness2Manager::detect_project_domain("/tmp/letsmarketing-app") == "letsmarketing");
    CHECK(Harness2Manager::detect_project_domain("/tmp/warpgrid-cuda") == "warpgrid");

    Harness2Manager h2(ws.string(), "");
    std::string err;
    CHECK(h2.init_scaffold("studio3d", false, &err));
    auto st = h2.inspect_status();
    CHECK(st.has_system_prompt);
    CHECK(st.has_guardrails);
    CHECK(st.has_memory);
    CHECK(st.has_tool_guidance);
    CHECK(st.has_experience);
    CHECK(st.has_subagents);
    CHECK(st.has_scripts_dir);
    CHECK(st.has_plugins_dir);
    CHECK(st.subagent_count >= 7u);

    // 2. EXPERIENCE.md record_lesson + deduplication + zero-token keyword retrieval
    CHECK(h2.record_lesson("Shader PBR albedo washed out in WebGL2",
                           "Ensure sRGB texture decoding before linear lighting pass",
                           "src/renderer/pbr.glsl", &err));
    const size_t after_first = h2.load_lessons().size();
    CHECK(after_first >= 1u);
    // Exact duplicate must not inflate EXPERIENCE.md
    CHECK(h2.record_lesson("Shader PBR albedo washed out in WebGL2",
                           "Ensure sRGB texture decoding before linear lighting pass",
                           "src/renderer/pbr.glsl", &err));
    CHECK(h2.load_lessons().size() == after_first);

    const std::string exp_block = h2.build_situational_experience_block("fix PBR albedo shader in WebGL2", 3u, 1200u);
    CHECK(exp_block.find("sRGB texture decoding") != std::string::npos);

    // 3. Specialist lookup
    SpecialistSubagentSpec spec;
    CHECK(h2.find_subagent("studio3d", spec));
    CHECK(spec.id == "studio3d");
    CHECK(h2.find_subagent("research", spec));
    CHECK(spec.read_only);

    // 4. AgentEngine live tool execution: record_lesson + invoke_subagent (read-only isolation)
    HarnessConfig cfg;
    cfg.workspace_dir = ws.string();
    cfg.provider = "mock";
    cfg.execution_mode = AgentExecutionMode::Auto;
    cfg.max_tool_rounds = 6;

    auto mock = std::make_shared<MockProvider>();
    // Parent round 0: call record_lesson + invoke_subagent
    mock->enqueue_tool_calls(
        {{"call_h2_1", "record_lesson",
          R"({"situation":"KV cache miss on long runs","lesson":"Keep dynamic state strictly in Zone 3","evidence":"agent_loop.cpp"})"},
         {"call_h2_2", "invoke_subagent",
          R"({"role":"research","task":"Inspect workspace files","read_only":true})"}});
    // Child subagent round 0 response
    mock->enqueue_text("Research report: .mako/harness scaffold verified with 8 components.");
    // Parent round 1 final answer
    mock->enqueue_text("Delegated to research specialist and recorded KV cache lesson.");

    AgentEngine eng(cfg, mock);
    auto tr = eng.run_turn("delegar pesquisa para subagent research e gravar licao");
    CHECK(tr.ok);
    CHECK(tr.tool_calls_executed == 2u);
    CHECK(tr.assistant_text.find("Delegated to research specialist") != std::string::npos);
    // Lesson persisted on disk
    const std::string exp_kv = eng.harness2().build_situational_experience_block("KV cache miss", 3u, 1200u);
    CHECK(exp_kv.find("Zone 3") != std::string::npos);

    // 5. Propose -> Probe -> Compose cycle
    mock->enqueue_text("Baseline analysis of shader pipeline.");
    mock->enqueue_text("Harness2 analysis: inspect src/renderer/pbr.glsl invariant and run make test.");
    auto evo = eng.run_propose_probe_compose("audit shader pipeline invariants");
    CHECK(evo.ok);
    CHECK(!evo.winner.empty());
    CHECK(!evo.recorded_lesson.empty());
    CHECK(evo.report.find("Propose -> Probe -> Compose") != std::string::npos);

    fs::remove_all(ws);
}

void test_warpgrid_hicache_guard_and_frontier_savings() {
    using namespace wh;
    std::cout << "[TEST 8] WarpGrid HiCache telemetry, never-overflow auto-handoff & Frontier token/$ savings...\n";
    namespace fs = std::filesystem;
    const fs::path ws = fs::temp_directory_path() / ("mako_hicache_test_" + std::to_string(::getpid()));
    fs::remove_all(ws);
    fs::create_directories(ws);

    // 1. Live SPEC-23 /status parsing (T2-RAM FP8_E4M3 3192 blocks = 204,288 tok capacity)
    CockpitEngine ck(65536, 32768);
    ck.update_from_warpgrid_status(R"({
        "backend": "cuda",
        "model": "Qwen4-35B-A3B",
        "max_slots": 1,
        "max_seq_len": 65536,
        "kv_cache": {"blocks_used": 27, "blocks_total": 3192, "utilization_pct": 0.85},
        "runtime_profile": {
            "kv_format": "FP8_E4M3",
            "kv_compression_ratio": 1.97,
            "kv_bytes_per_token": 10400,
            "kv_total_mib": 650,
            "prefix_snapshots": 16,
            "ssd_cache_enabled": false,
            "low_mem": true,
            "unified_memory": false
        }
    })");
    auto s1 = ck.snapshot();
    CHECK(s1.warpgrid_connected);
    CHECK(s1.hicache_tier == "T2-RAM");
    CHECK(s1.hicache_kv_format == "FP8_E4M3");
    CHECK(s1.hicache_token_capacity == 3192u * 64u);
    CHECK(s1.hicache_prefix_snapshots == 16u);
    CHECK(s1.hicache_pressure == 0);
    CHECK(!ck.should_hicache_compact());
    CHECK(!ck.should_auto_handoff(75.0f));

    // 2. Tight VRAM HiCache (256 blocks = 16,384 tok): dynamically tightens effective limit to 13,107 tok (80%)
    //    72% -> COMPACT; 82% -> mandatory HANDOFF BEFORE HiCache overflow!
    ck.update_from_warpgrid_status(R"({
        "max_slots": 1,
        "max_seq_len": 65536,
        "kv_cache": {"blocks_used": 185, "blocks_total": 256, "utilization_pct": 72.2},
        "runtime_profile": {"kv_format": "FP8_E4M3", "low_mem": false, "unified_memory": false, "ssd_cache_enabled": false}
    })");
    auto s2 = ck.snapshot();
    CHECK(s2.hicache_tier == "T1-VRAM");
    CHECK(s2.hicache_safe_token_limit == 13107u);
    CHECK(s2.ctx_effective_limit == 13107u);
    CHECK(s2.hicache_pressure == 1);
    CHECK(ck.should_hicache_compact());
    CHECK(!ck.should_auto_handoff(75.0f));
    CHECK(s2.verdict == CockpitVerdict::Compactar);

    ck.update_from_warpgrid_status(R"({
        "max_slots": 1,
        "max_seq_len": 65536,
        "kv_cache": {"blocks_used": 210, "blocks_total": 256, "utilization_pct": 82.0},
        "runtime_profile": {"kv_format": "FP8_E4M3", "ssd_cache_enabled": true}
    })");
    auto s3 = ck.snapshot();
    CHECK(s3.hicache_tier == "T3-NVMe");
    CHECK(s3.hicache_pressure == 2);
    CHECK(ck.should_auto_handoff(75.0f));
    CHECK(s3.verdict == CockpitVerdict::Handoff);

    // 3. AgentEngine automatic HiCache N2 handoff prevents HiCache overflow while keeping Zone 1 frozen
    HarnessConfig cfg;
    cfg.workspace_dir = ws.string();
    cfg.provider = "mock";
    cfg.model_name = "Qwen4-35B-A3B";
    cfg.ctx_hard_limit = 65536;
    cfg.ctx_effective_limit = 32768;
    cfg.hicache_compact_pct = 70.0f;
    cfg.hicache_handoff_pct = 80.0f;

    auto mock = std::make_shared<MockProvider>();
    mock->enqueue_text("First turn response.");
    mock->enqueue_text("Second turn response after HiCache auto-handoff.");
    AgentEngine eng(cfg, mock);
    auto r1 = eng.run_turn("Initial task setup.");
    CHECK(r1.ok);
    CHECK(!r1.handoff_triggered);

    // Simulate WarpGrid reporting 84% HiCache occupancy before turn 2
    eng.cockpit().update_from_warpgrid_status(R"({
        "max_slots": 1,
        "max_seq_len": 65536,
        "kv_cache": {"blocks_used": 215, "blocks_total": 256, "utilization_pct": 84.0},
        "runtime_profile": {"kv_format": "FP8_E4M3", "low_mem": true, "kv_total_mib": 512}
    })");
    auto r2 = eng.run_turn("Continue heavy multi-step task.");
    CHECK(r2.ok);
    CHECK(r2.handoff_triggered);
    auto hsnap = eng.cockpit().snapshot();
    CHECK(hsnap.handoff_count >= 1u);
    CHECK(hsnap.hicache_handoffs >= 1u);
    CHECK(hsnap.prefix_mutations == 0u);

    // 4. Expressive Frontier Cloud token & USD savings tracking (Claude Sonnet 90% cache read discount)
    CockpitEngine frontier_ck(200000, 81920);
    frontier_ck.set_profile_info("claude-api", "Claude Sonnet", BillingMode::PayPerTokenApi,
                                 "anthropic", "API Direta", "claude-sonnet-4-5");
    UsageStats fu;
    fu.prompt_tokens = 20000;
    fu.cached_tokens = 18000; // 90% cache hit
    fu.completion_tokens = 400;
    frontier_ck.record_turn_usage(fu, 1000000);
    frontier_ck.record_compaction_savings(4500);
    auto fsnap = frontier_ck.snapshot(1000000);
    CHECK(fsnap.tokens_saved_cache == 16200u);      // 18000 * (1 - 0.1)
    CHECK(fsnap.tokens_saved_compaction == 4500u);
    CHECK(fsnap.usd_saved_total > 0.05);            // ~20.7K tok * $3/1M = ~$0.0621 saved!
    CHECK(fsnap.cache_hit_pct >= 89.9f);

    fs::remove_all(ws);
}

} // namespace

int main() {
    test_http_and_provider();
    test_safety_policy_and_hooks();
    test_diff_and_hunk_applier();
    test_tool_registry_and_mcp_stdio();
    test_worktree_sandbox();
    test_truncation_auto_recovery_and_ctx_sync();
    test_harness2_and_specialist_subagents();
    test_warpgrid_hicache_guard_and_frontier_savings();

    std::cout << "test_b3_runtime: " << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
