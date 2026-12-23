// Pilar 2: Comprehensive Test Suite for Headless Always-On Collie Durable Agent (`mako collie-serve`).
// Exercises real HTTP/1.1 over AF_UNIX against CollieHeadlessHost + MockProvider + MakoStore SQLite,
// plus live subprocess `mako collie-serve` SIGTERM clean shutdown & socket unlink verification.

#include "harness/collie_serve.hpp"
#include "harness/json.hpp"
#include "harness/provider.hpp"
#include "storage/mako_store.hpp"

#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (cond) {                                                                           \
            ++g_passed;                                                                       \
        } else {                                                                              \
            ++g_failed;                                                                       \
            std::fprintf(stderr, "[FAIL] %s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond);     \
        }                                                                                     \
    } while (0)

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(const std::string& tag) {
        static std::atomic<uint64_t> seq{0};
        path = std::filesystem::temp_directory_path() /
               ("mako_collie_serve_" + tag + "_" + std::to_string(::getpid()) + "_" +
                std::to_string(seq.fetch_add(1)));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

struct ClientResp {
    int status = 0;
    std::map<std::string, std::string> headers;
    std::string body;
    bool ok = false;
};

std::string to_lower_str(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim_str(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool send_all_fd(int fd, const std::string& data) {
    size_t off = 0;
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    while (off < data.size()) {
        ssize_t n = ::send(fd, data.data() + off, data.size() - off, flags);
        if (n > 0) {
            off += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

ClientResp unix_request(const std::string& sock_path,
                        const std::string& method,
                        const std::string& target,
                        const std::vector<std::pair<std::string, std::string>>& headers = {},
                        const std::string& body = "") {
    ClientResp res;
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return res;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return res;
    }

    std::string req;
    req.reserve(256 + body.size());
    req += method + " " + target + " HTTP/1.1\r\n";
    req += "Host: localhost\r\n";
    for (const auto& [k, v] : headers) {
        req += k + ": " + v + "\r\n";
    }
    if (!body.empty()) {
        req += "Content-Type: application/json\r\n";
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "Connection: close\r\n\r\n";
    req += body;

    (void)send_all_fd(fd, req);

    std::string raw;
    char buf[8192];
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            raw.append(buf, static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    ::close(fd);

    size_t hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string::npos) return res;
    size_t line_end = raw.find("\r\n");
    if (line_end == std::string::npos) return res;
    std::string status_line = raw.substr(0, line_end);
    size_t sp1 = status_line.find(' ');
    if (sp1 == std::string::npos) return res;
    res.status = std::atoi(status_line.c_str() + sp1 + 1);

    size_t pos = line_end + 2;
    while (pos < hdr_end) {
        size_t next = raw.find("\r\n", pos);
        if (next == std::string::npos || next > hdr_end) break;
        std::string hline = raw.substr(pos, next - pos);
        size_t colon = hline.find(':');
        if (colon != std::string::npos) {
            res.headers[to_lower_str(trim_str(hline.substr(0, colon)))] = trim_str(hline.substr(colon + 1));
        }
        pos = next + 2;
    }

    res.body = raw.substr(hdr_end + 4);
    res.ok = true;
    return res;
}

ClientResp tcp_request(const std::string& host,
                       int port,
                       const std::string& method,
                       const std::string& target,
                       const std::vector<std::pair<std::string, std::string>>& headers = {},
                       const std::string& body = "") {
    ClientResp res;
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return res;
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(static_cast<uint16_t>(port));
    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1 ||
        ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return res;
    }

    std::string req;
    req.reserve(256 + body.size());
    req += method + " " + target + " HTTP/1.1\r\n";
    req += "Host: " + host + "\r\n";
    for (const auto& [k, v] : headers) {
        req += k + ": " + v + "\r\n";
    }
    if (!body.empty()) {
        req += "Content-Type: application/json\r\n";
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "Connection: close\r\n\r\n";
    req += body;

    (void)send_all_fd(fd, req);

    std::string raw;
    char buf[8192];
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            raw.append(buf, static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    ::close(fd);

    size_t hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string::npos) return res;
    size_t line_end = raw.find("\r\n");
    if (line_end == std::string::npos) return res;
    std::string status_line = raw.substr(0, line_end);
    size_t sp1 = status_line.find(' ');
    if (sp1 == std::string::npos) return res;
    res.status = std::atoi(status_line.c_str() + sp1 + 1);

    size_t pos = line_end + 2;
    while (pos < hdr_end) {
        size_t next = raw.find("\r\n", pos);
        if (next == std::string::npos || next > hdr_end) break;
        std::string hline = raw.substr(pos, next - pos);
        size_t colon = hline.find(':');
        if (colon != std::string::npos) {
            res.headers[to_lower_str(trim_str(hline.substr(0, colon)))] = trim_str(hline.substr(colon + 1));
        }
        pos = next + 2;
    }

    res.body = raw.substr(hdr_end + 4);
    res.ok = true;
    return res;
}

bool wait_until(const std::function<bool()>& pred, int timeout_ms = 6000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    return pred();
}

wh::Json get_snapshot(const std::string& sock) {
    auto r = unix_request(sock, "GET", "/session/v1/snapshot", {{"X-Collie-Session", "1"}});
    wh::Json j;
    if (r.ok && r.status == 200 && wh::Json::try_parse(r.body, j)) {
        return j;
    }
    return wh::Json::object();
}

const wh::Json* find_pane_in_snap(const wh::Json& snap, const std::string& pane_id) {
    if (!snap.is_object() || !snap.has("panes") || !snap.get("panes").is_array()) return nullptr;
    for (const auto& p : snap.get("panes").as_arr()) {
        if (p.is_object() && p.get("id").as_str() == pane_id) return &p;
    }
    return nullptr;
}

// Thread-safe wrapper around MockProvider so test thread can enqueue scripted turns safely.
class ThreadSafeMockProvider : public wh::LlmProvider {
public:
    void enqueue(wh::MockProvider::ScriptedResponse resp) {
        std::lock_guard<std::mutex> lk(mu_);
        inner_.enqueue(std::move(resp));
    }
    void enqueue_text(const std::string& content,
                      const std::string& reasoning = "",
                      wh::UsageStats usage = {},
                      size_t chunk_size = 16) {
        std::lock_guard<std::mutex> lk(mu_);
        inner_.enqueue_text(content, reasoning, usage, chunk_size);
    }
    void enqueue_tool_calls(std::vector<wh::ToolCall> calls,
                            const std::string& content = "",
                            const std::string& reasoning = "",
                            wh::UsageStats usage = {}) {
        std::lock_guard<std::mutex> lk(mu_);
        inner_.enqueue_tool_calls(std::move(calls), content, reasoning, usage);
    }

    bool stream_chat(const std::vector<wh::Message>& messages,
                     const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
                     const wh::HarnessConfig& cfg,
                     const std::function<void(const wh::ProviderChunk&)>& on_chunk,
                     std::string& err_out) override {
        std::lock_guard<std::mutex> lk(mu_);
        return inner_.stream_chat(messages, tool_schemas_json, cfg, on_chunk, err_out);
    }

    std::string complete_smol(const std::string& prompt,
                              const wh::HarnessConfig& cfg,
                              std::string& err_out) override {
        std::lock_guard<std::mutex> lk(mu_);
        return inner_.complete_smol(prompt, cfg, err_out);
    }

    bool poll_status(const wh::HarnessConfig& cfg, std::string& status_json_out) override {
        std::lock_guard<std::mutex> lk(mu_);
        return inner_.poll_status(cfg, status_json_out);
    }

private:
    std::mutex       mu_;
    wh::MockProvider inner_;
};

// ============================================================================
// Test 1: MakoStore::list_sessions & read_session_turns
// ============================================================================
void test_mako_store_session_queries() {
    std::cout << "[TEST 1] MakoStore::list_sessions & read_session_turns...\n";
    ScopedTempDir td("store");
    const std::string db = (td.path / "mako.db").string();

    wh::storage::MakoStore st;
    std::string err;
    CHECK(st.open(db, &err));

    auto append = [&](const std::string& sid, const std::string& role,
                      const std::string& content, int64_t ts) {
        wh::storage::TurnRecord r;
        r.session_id = sid;
        r.role       = role;
        r.content    = content;
        r.created_ms = ts;
        CHECK(st.append_turn(r));
    };

    append("sess-older", "user", "First older prompt", 1000);
    append("sess-older", "assistant", "Older reply", 1100);
    append("sess-newer", "user", "First newer prompt", 2000);
    append("sess-newer", "assistant", "Newer reply 1", 2100);
    append("sess-newer", "user", "Followup newer prompt", 2200);
    // Internal metadata session must be excluded from list_sessions
    append("__mako_meta__:ws:deadbeef", "system", "sess-newer", 9999);

    auto sessions = st.list_sessions(10, 0);
    CHECK(sessions.size() == 2u);
    CHECK(sessions[0].session_id == "sess-newer");
    CHECK(sessions[0].first_user_prompt == "First newer prompt");
    CHECK(sessions[0].started_ms == 2000);
    CHECK(sessions[0].last_ms == 2200);
    CHECK(sessions[0].turn_count == 3);
    CHECK(sessions[1].session_id == "sess-older");
    CHECK(sessions[1].first_user_prompt == "First older prompt");
    CHECK(sessions[1].turn_count == 2);

    auto turns = st.read_session_turns("sess-newer", 100, 0);
    CHECK(turns.size() == 3u);
    CHECK(turns[0].role == "user" && turns[0].content == "First newer prompt");
    CHECK(turns[1].role == "assistant" && turns[1].content == "Newer reply 1");
    CHECK(turns[2].role == "user" && turns[2].content == "Followup newer prompt");

    // Pagination offset check
    auto paged = st.read_session_turns("sess-newer", 2, 1);
    CHECK(paged.size() == 2u);
    CHECK(paged[0].content == "Newer reply 1");

    st.close();
}

// ============================================================================
// Test 2: Full CollieHeadlessHost E2E over AF_UNIX
//   - hello, snapshot, streaming chat (thinking + markdown), tool approval allow/deny/abort,
//     belt actions, starter spawning second pane, SQLite history & reopen, restart persistence,
//     clean socket unlink!
// ============================================================================
void test_collie_headless_host_full_e2e() {
    std::cout << "[TEST 2] CollieHeadlessHost full E2E (hello, streaming, approvals, actions, starters, SQLite history & reopen)...\n";
    ScopedTempDir td("e2e");
    const auto ws = td.path / "my_project";
    std::filesystem::create_directories(ws);
    const std::string sock = (td.path / "collie.sock").string();
    const std::string db   = (td.path / "mako.db").string();

    // Pre-seed a closed SQLite session to verify /conversations, /conversation/:id/items, and /reopen
    {
        wh::storage::MakoStore seed;
        std::string serr;
        CHECK(seed.open(db, &serr));
        wh::storage::TurnRecord t1;
        t1.session_id = "hist-sess-42";
        t1.role       = "user";
        t1.content    = "Inspect previous architecture";
        t1.created_ms = 1700000000000LL;
        CHECK(seed.append_turn(t1));

        wh::storage::TurnRecord t2;
        t2.session_id = "hist-sess-42";
        t2.role       = "assistant";
        t2.content    = "## Summary\nArchitecture looks **clean**.";
        t2.created_ms = 1700000001000LL;
        CHECK(seed.append_turn(t2));
        seed.close();
    }

    auto mock = std::make_shared<ThreadSafeMockProvider>();

    wh::CollieServeOptions opts;
    opts.host_name   = "mako";
    opts.socket_path = sock;
    opts.db_path     = db;
    opts.workspaces  = {{"my_project", ws.string(), ""}};
    opts.base_cfg.provider       = "mock";
    opts.base_cfg.model_name     = "test-slm-30b";
    opts.base_cfg.workspace_dir  = ws.string();
    opts.base_cfg.execution_mode = wh::AgentExecutionMode::Manual;
    opts.base_cfg.sandbox_enabled = false;
    opts.provider_factory = [mock](const wh::HarnessConfig&) { return mock; };
    opts.trace_path = (td.path / "trace.jsonl").string();

    const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};
    std::string pane_id;
    std::string space_id;

    {
        wh::CollieHeadlessHost host(opts);
        std::string err;
        CHECK(host.start(err));
        CHECK(err.empty());
        CHECK(host.running());
        CHECK(std::filesystem::exists(sock));
        CHECK(host.startup_summary().find("[mako-collie] listening on") != std::string::npos);

        // 2a. GET /session/v1/hello
        std::string epoch;
        {
            auto r = unix_request(sock, "GET", "/session/v1/hello");
            CHECK(r.ok && r.status == 200);
            wh::Json j;
            CHECK(wh::Json::try_parse(r.body, j));
            CHECK(j.get("service").as_str() == "collie-durable");
            CHECK(j.get("ready").as_bool(false) == true);
            CHECK(j.get("host").get("name").as_str() == "mako");
            epoch = j.get("epoch").as_str();
            CHECK(!epoch.empty());
            const auto& caps = j.get("caps");
            CHECK(caps.get("asks").as_bool(false) == true);
            CHECK(caps.get("starters").as_bool(false) == true);
            CHECK(caps.get("send").as_bool(false) == true);
            CHECK(caps.get("abort").as_bool(false) == true);
            CHECK(caps.get("actions").as_bool(false) == true);
            CHECK(caps.get("history").as_bool(false) == true);
            CHECK(caps.get("reopen").as_bool(false) == true);
            CHECK(caps.get("terminal").as_bool(true) == false);
        }

        // 2b. GET /session/v1/snapshot
        std::string turn_id;
        {
            auto snap = get_snapshot(sock);
            CHECK(snap.get("panes").is_array() && snap.get("panes").as_arr().size() == 1u);
            CHECK(snap.get("starters").is_array() && snap.get("starters").as_arr().size() == 1u);
            const auto& pj = snap.get("panes").as_arr()[0];
            pane_id  = pj.get("id").as_str();
            space_id = pj.get("workspaceId").as_str();
            turn_id  = pj.get("turnId").as_str();
            const std::string expected_pane_id =
                wh::CollieHeadlessHost::make_canonical_pane_id("my_project", ws.string());
            CHECK(pane_id == expected_pane_id);
            CHECK(pane_id.rfind("mako-my-project-", 0) == 0);
            CHECK(pj.get("lastActiveAt").as_int(0) > 1000000000000LL);
            CHECK(!turn_id.empty());
            CHECK(pj.get("state").as_str() == "idle");
        }

        // 2c. Streaming chat: POST /send -> thinking + markdown reply -> finalized without partial!
        {
            wh::UsageStats u;
            u.prompt_tokens = 120;
            u.cached_tokens = 80;
            u.completion_tokens = 40;
            u.decode_tok_s = 65.0f;
            mock->enqueue_text("## Hello from MAKO\nStreaming **verified** cleanly.",
                               "Analyzing user greeting carefully.", u, 8);

            auto rs = unix_request(
                sock, "POST", "/session/v1/pane/" + pane_id + "/send", v1,
                R"({"text":"Say hello in markdown","requestId":"req-chat-1","turnId":")" + turn_id + R"("})");
            CHECK(rs.ok && rs.status == 200);

            // Wait for pane to finish working and return to idle
            CHECK(wait_until([&]() {
                auto s = get_snapshot(sock);
                const auto* p = find_pane_in_snap(s, pane_id);
                if (!p) return false;
                if (p->get("state").as_str() != "idle") return false;
                auto evr = unix_request(sock, "GET",
                                        "/session/v1/pane/" + pane_id + "/events?after=0&epoch=" + epoch, v1);
                return evr.ok && evr.body.find("Streaming **verified** cleanly.") != std::string::npos;
            }));

            auto rev = unix_request(sock, "GET",
                                    "/session/v1/pane/" + pane_id + "/events?after=0&epoch=" + epoch, v1);
            CHECK(rev.ok && rev.status == 200);
            wh::Json evj;
            CHECK(wh::Json::try_parse(rev.body, evj));
            CHECK(evj.get("events").is_array());

            bool found_user_with_req_id = false;
            bool found_thinking_final   = false;
            bool found_markdown_final   = false;
            bool any_partial_left       = false;
            bool found_idle_state       = false;

            for (const auto& ev : evj.get("events").as_arr()) {
                const std::string t = ev.get("type").as_str();
                if (t == "item") {
                    const auto& it = ev.get("item");
                    const std::string k = it.get("kind").as_str();
                    if (it.has("partial") && it.get("partial").as_bool(false)) {
                        any_partial_left = true;
                    }
                    if (k == "user" && it.get("requestId").as_str() == "req-chat-1" &&
                        it.get("text").as_str() == "Say hello in markdown") {
                        found_user_with_req_id = true;
                    }
                    if (k == "thinking" && it.get("text").as_str().find("Analyzing user greeting") != std::string::npos) {
                        found_thinking_final = true;
                    }
                    if ((k == "markdown" || k == "reply") &&
                        it.get("text").as_str().find("Streaming **verified** cleanly.") != std::string::npos) {
                        found_markdown_final = true;
                    }
                } else if (t == "state" && ev.get("state").as_str() == "idle") {
                    found_idle_state = true;
                }
            }
            CHECK(found_user_with_req_id);
            CHECK(found_thinking_final);
            CHECK(found_markdown_final);
            CHECK(!any_partial_left);
            CHECK(found_idle_state);

            std::ifstream trace_in(opts.trace_path);
            std::string span_line;
            CHECK(static_cast<bool>(std::getline(trace_in, span_line)));
            wh::Json span;
            CHECK(wh::Json::try_parse(span_line, span));
            CHECK(span.get("gen_ai.usage.cache_read_input_tokens").as_int(-1) == 80);
        }

        // 2d. Interactive Tool Approval Round-Trip (Allow -> tool executes -> done!)
        {
            const auto target_file = ws / "approved_by_phone.txt";
            CHECK(!std::filesystem::exists(target_file));

            wh::ToolCall tc;
            tc.id             = "call_write_1";
            tc.name           = "write_file";
            tc.arguments_json = R"({"path":"approved_by_phone.txt","content":"approved via collie mobile\n"})";
            mock->enqueue_tool_calls({tc}, "Writing file now.");
            mock->enqueue_text("File `approved_by_phone.txt` created. All tests pass!");

            auto snap0 = get_snapshot(sock);
            const auto* p0 = find_pane_in_snap(snap0, pane_id);
            CHECK(p0 != nullptr);
            std::string cur_turn = p0->get("turnId").as_str();

            auto rs = unix_request(
                sock, "POST", "/session/v1/pane/" + pane_id + "/send", v1,
                R"({"text":"Create approved_by_phone.txt","requestId":"req-appr-1","turnId":")" + cur_turn + R"("})");
            CHECK(rs.ok && rs.status == 200);

            // Wait for pane state == "waiting" with 1 open permission ask
            std::string ask_id;
            CHECK(wait_until([&]() {
                auto s = get_snapshot(sock);
                const auto* p = find_pane_in_snap(s, pane_id);
                if (!p) return false;
                if (p->get("state").as_str() != "waiting") return false;
                const auto& asks = p->get("openAsks").as_arr();
                if (asks.size() != 1u) return false;
                ask_id = asks[0].get("id").as_str();
                return !ask_id.empty();
            }));

            // Verify structured permission ask options & file not yet written
            CHECK(!std::filesystem::exists(target_file));
            {
                auto s = get_snapshot(sock);
                const auto* p = find_pane_in_snap(s, pane_id);
                CHECK(p != nullptr);
                const auto& ask = p->get("openAsks").as_arr()[0];
                CHECK(ask.get("kind").as_str() == "permission");
                CHECK(ask.get("revision").as_int() == 1);
                CHECK(ask.get("title").as_str().find("write_file") != std::string::npos);
                bool has_allow = false, has_always = false, has_deny = false;
                for (const auto& opt : ask.get("options").as_arr()) {
                    if (opt.get("id").as_str() == "allow" && opt.get("effect").as_str() == "allow") has_allow = true;
                    if (opt.get("id").as_str() == "allow_always" && opt.get("effect").as_str() == "allow-always") has_always = true;
                    if (opt.get("id").as_str() == "deny" && opt.get("effect").as_str() == "deny") has_deny = true;
                }
                CHECK(has_allow);
                CHECK(has_always);
                CHECK(has_deny);
            }

            // Tap "Allow" on the phone!
            std::string ans_body = std::string(R"({"requestId":"ans-allow-1","askId":")") + ask_id +
                                   R"(","revision":1,"answer":{"optionId":"allow"}})";
            auto ra = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/answer", v1, ans_body);
            CHECK(ra.ok && ra.status == 200);
            wh::Json aj;
            CHECK(wh::Json::try_parse(ra.body, aj) && aj.get("result").as_str() == "taken");

            // Wait for tool execution & turn completion
            CHECK(wait_until([&]() {
                auto s = get_snapshot(sock);
                const auto* p = find_pane_in_snap(s, pane_id);
                return p && p->get("state").as_str() == "idle" &&
                       p->get("openAsks").as_arr().empty() &&
                       std::filesystem::exists(target_file);
            }));
            CHECK(std::filesystem::exists(target_file));

            // Verify structured tool item reached status "done"
            auto rev = unix_request(sock, "GET",
                                    "/session/v1/pane/" + pane_id + "/events?after=0&epoch=" + epoch, v1);
            CHECK(rev.ok && rev.status == 200);
            wh::Json evj;
            CHECK(wh::Json::try_parse(rev.body, evj));
            bool found_tool_done = false;
            bool found_final_reply = false;
            int supervisor_notices = 0;
            for (const auto& ev : evj.get("events").as_arr()) {
                if (ev.get("type").as_str() != "item") continue;
                const auto& it = ev.get("item");
                if (it.get("kind").as_str() == "tool" &&
                    it.get("tool").get("name").as_str() == "write_file" &&
                    it.get("status").as_str() == "done") {
                    found_tool_done = true;
                }
                if ((it.get("kind").as_str() == "markdown" || it.get("kind").as_str() == "reply") &&
                    it.get("text").as_str().find("approved_by_phone.txt") != std::string::npos) {
                    found_final_reply = true;
                }
                if (it.get("kind").as_str() == "notice" &&
                    it.get("text").as_str().find("Supervisor L5") != std::string::npos) {
                    ++supervisor_notices;
                }
            }
            CHECK(found_tool_done);
            CHECK(found_final_reply);
            CHECK(supervisor_notices == 1);
        }

        // 2e. Interactive Tool Approval Deny -> tool NOT executed & status "denied"
        {
            const auto denied_file = ws / "denied_by_phone.txt";
            wh::ToolCall tc;
            tc.id             = "call_write_deny";
            tc.name           = "write_file";
            tc.arguments_json = R"({"path":"denied_by_phone.txt","content":"must not be written\n"})";
            // An invalid read in round zero must produce a live notice before round one's approval.
            mock->enqueue_tool_calls({{"bad_read", "read_file", "{"}});
            mock->enqueue_tool_calls({tc});
            mock->enqueue_text("Understood, skipped write.");

            auto snap0 = get_snapshot(sock);
            std::string cur_turn = find_pane_in_snap(snap0, pane_id)->get("turnId").as_str();
            auto rs = unix_request(
                sock, "POST", "/session/v1/pane/" + pane_id + "/send", v1,
                R"({"text":"Try denied write","requestId":"req-deny-1","turnId":")" + cur_turn + R"("})");
            CHECK(rs.ok && rs.status == 200);

            std::string ask_id;
            CHECK(wait_until([&]() {
                auto s = get_snapshot(sock);
                const auto* p = find_pane_in_snap(s, pane_id);
                if (!p || p->get("state").as_str() != "waiting") return false;
                const auto& asks = p->get("openAsks").as_arr();
                if (asks.empty()) return false;
                ask_id = asks[0].get("id").as_str();
                return !ask_id.empty();
            }));

            const auto events_path = "/session/v1/pane/" + pane_id + "/events?after=0&epoch=" + epoch;
            const auto live = unix_request(sock, "GET", events_path, v1);
            CHECK(live.ok && live.body.find("[supervisor][mid-turn]") != std::string::npos);
            CHECK(live.body.find("l1.malformed_tool_json") != std::string::npos);

            auto ra = unix_request(
                sock, "POST", "/session/v1/pane/" + pane_id + "/answer", v1,
                R"({"requestId":"ans-deny-1","askId":")" + ask_id + R"(","revision":1,"answer":{"optionId":"deny"}})");
            CHECK(ra.ok && ra.status == 200);

            CHECK(wait_until([&]() {
                auto s = get_snapshot(sock);
                const auto* p = find_pane_in_snap(s, pane_id);
                return p && p->get("state").as_str() == "idle" && p->get("openAsks").as_arr().empty();
            }));
            CHECK(!std::filesystem::exists(denied_file));

            auto rev = unix_request(sock, "GET", events_path, v1);
            CHECK(rev.body.find(R"("status":"denied")") != std::string::npos);
            const auto notice = rev.body.find("[supervisor][mid-turn]");
            CHECK(notice != std::string::npos && notice == rev.body.rfind("[supervisor][mid-turn]"));
        }

        // 2f. Belt Actions (checkpoint, repo_map, cycle_mode, warpgrid_status, handoff)
        {
            auto r_ck = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/action", v1,
                                     R"({"actionId":"checkpoint","requestId":"act-ck-1"})");
            CHECK(r_ck.ok && r_ck.status == 200 && r_ck.body.find("Checkpoint #") != std::string::npos);

            auto r_rm = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/action", v1,
                                     R"({"actionId":"repo_map","requestId":"act-rm-1"})");
            CHECK(r_rm.ok && r_rm.status == 200 && r_rm.body.find("Repo Map") != std::string::npos);

            // H7: Remote cycle_mode clamps to PLAN <-> MANUAL (never escalates to AUTO without --auto-approve)
            auto r_cm = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/action", v1,
                                     R"({"actionId":"cycle_mode","requestId":"act-cm-1"})");
            CHECK(r_cm.ok && r_cm.status == 200 && r_cm.body.find("Mode -> PLAN") != std::string::npos);

            auto r_cm2 = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/action", v1,
                                      R"({"actionId":"cycle_mode","requestId":"act-cm-2"})");
            CHECK(r_cm2.ok && r_cm2.status == 200 && r_cm2.body.find("Mode -> MANUAL") != std::string::npos);

            auto r_wg = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/action", v1,
                                     R"({"actionId":"warpgrid_status","requestId":"act-wg-1"})");
            CHECK(r_wg.ok && r_wg.status == 200 && r_wg.body.find("WarpGrid") != std::string::npos);

            auto r_ho = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/action", v1,
                                     R"({"actionId":"handoff","requestId":"act-ho-1"})");
            CHECK(r_ho.ok && r_ho.status == 200 && r_ho.body.find("Handoff #") != std::string::npos);
        }

        // 2g. Starter: POST /session/v1/starter/:id spawns a second live pane with its own AgentEngine!
        std::string pane2_id;
        {
            auto rst = unix_request(sock, "POST", "/session/v1/starter/new-" + space_id, v1,
                                    R"({"requestId":"start-pane-2"})");
            CHECK(rst.ok && rst.status == 200);
            wh::Json sj;
            CHECK(wh::Json::try_parse(rst.body, sj));
            pane2_id = sj.get("paneId").as_str();
            CHECK(!pane2_id.empty() && pane2_id != pane_id);

            auto snap = get_snapshot(sock);
            CHECK(snap.get("panes").as_arr().size() == 2u);
            const auto* p2 = find_pane_in_snap(snap, pane2_id);
            CHECK(p2 != nullptr);

            mock->enqueue_text("Hello from spawned pane 2!");
            auto rs2 = unix_request(
                sock, "POST", "/session/v1/pane/" + pane2_id + "/send", v1,
                R"({"text":"Ping pane 2","requestId":"req-p2-1","turnId":")" + p2->get("turnId").as_str() + R"("})");
            CHECK(rs2.ok && rs2.status == 200);

            CHECK(wait_until([&]() {
                auto ev2 = unix_request(sock, "GET",
                                        "/session/v1/pane/" + pane2_id + "/events?after=0&epoch=" + epoch, v1);
                return ev2.ok && ev2.body.find("Hello from spawned pane 2!") != std::string::npos;
            }));
        }

        // 2h. SQLite History: GET /conversations, GET /conversation/:id/items, POST /reopen
        {
            auto rc = unix_request(sock, "GET", "/session/v1/conversations", v1);
            CHECK(rc.ok && rc.status == 200);
            wh::Json cj;
            CHECK(wh::Json::try_parse(rc.body, cj));
            CHECK(cj.get("items").is_array());
            bool found_live = false;
            bool found_sqlite_closed = false;
            for (const auto& row : cj.get("items").as_arr()) {
                if (row.get("id").as_str() == pane_id && row.get("state").as_str() == "open") {
                    found_live = true;
                }
                if (row.get("id").as_str() == "hist-sess-42" && row.get("state").as_str() == "closed") {
                    found_sqlite_closed = true;
                }
            }
            CHECK(found_live);
            CHECK(found_sqlite_closed);

            // Inspect items of closed SQLite session
            auto ri = unix_request(sock, "GET", "/session/v1/conversation/hist-sess-42/items", v1);
            CHECK(ri.ok && ri.status == 200);
            wh::Json ij;
            CHECK(wh::Json::try_parse(ri.body, ij));
            CHECK(ij.get("items").is_array() && ij.get("items").as_arr().size() == 2u);
            CHECK(ij.get("items").as_arr()[0].get("kind").as_str() == "user");
            CHECK(ij.get("items").as_arr()[0].get("text").as_str() == "Inspect previous architecture");
            CHECK(ij.get("items").as_arr()[1].get("kind").as_str() == "markdown");

            // Reopen closed SQLite session into a live pane!
            auto rro = unix_request(sock, "POST", "/session/v1/reopen", v1,
                                    R"({"id":"hist-sess-42","requestId":"reopen-42"})");
            CHECK(rro.ok && rro.status == 200);

            auto snap = get_snapshot(sock);
            const auto* reopened = find_pane_in_snap(snap, "hist-sess-42");
            CHECK(reopened != nullptr);
            CHECK(reopened->get("state").as_str() == "idle");
        }

        // Clean shutdown unlinks socket file!
        host.stop();
        CHECK(!host.running());
        CHECK(!std::filesystem::exists(sock));
    }

    // 2i. Restart persistence: start a fresh CollieHeadlessHost on the same DB + workspace
    //     and confirm deterministic pane `mako-my-project` automatically restored prior turns from SQLite!
    {
        wh::CollieHeadlessHost host2(opts);
        std::string err2;
        CHECK(host2.start(err2));
        CHECK(err2.empty());

        auto rh = unix_request(sock, "GET", "/session/v1/hello");
        CHECK(rh.ok && rh.status == 200);
        wh::Json hj;
        CHECK(wh::Json::try_parse(rh.body, hj));
        const std::string ep2 = hj.get("epoch").as_str();

        auto rev = unix_request(sock, "GET",
                                "/session/v1/pane/" + pane_id + "/events?after=0&epoch=" + ep2, v1);
        CHECK(rev.ok && rev.status == 200);
        CHECK(rev.body.find("Say hello in markdown") != std::string::npos);
        CHECK(rev.body.find("Streaming **verified** cleanly.") != std::string::npos);

        host2.stop();
        CHECK(!std::filesystem::exists(sock));
    }
}

// ============================================================================
// Test 3: Live `mako collie-serve --mock` Subprocess + SIGTERM Clean Shutdown
// ============================================================================
void test_cli_collie_serve_sigterm_shutdown() {
    std::cout << "[TEST 3] CLI `mako collie-serve --mock` subprocess + SIGTERM clean socket unlink...\n";
    if (::access("./mako", X_OK) != 0) {
        std::fprintf(stderr, "[WARN] ./mako binary not found, skipping CLI subprocess test\n");
        return;
    }

    ScopedTempDir td("cli");
    const auto ws = td.path / "cli_ws";
    std::filesystem::create_directories(ws);
    const std::string sock = (td.path / "cli_collie.sock").string();
    const std::string db   = (td.path / "cli_mako.db").string();

    pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        ::execl("./mako", "mako", "collie-serve",
                "--mock",
                "--workspace", ws.c_str(),
                "--collie-socket", sock.c_str(),
                "--db", db.c_str(),
                "--host-name", "mako-cli-test",
                static_cast<char*>(nullptr));
        ::_exit(127);
    }

    // Wait for /session/v1/hello to return ready: true
    bool ready = wait_until([&]() {
        auto r = unix_request(sock, "GET", "/session/v1/hello");
        if (!r.ok || r.status != 200) return false;
        wh::Json j;
        return wh::Json::try_parse(r.body, j) &&
               j.get("ready").as_bool(false) &&
               j.get("host").get("name").as_str() == "mako-cli-test";
    }, 5000);
    CHECK(ready);

    // Send SIGTERM and verify clean exit + socket unlink!
    CHECK(::kill(pid, SIGTERM) == 0);
    int status = 0;
    pid_t waited = -1;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        waited = ::waitpid(pid, &status, WNOHANG);
        if (waited == pid) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (waited != pid) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, &status, 0);
    }
    CHECK(waited == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(!std::filesystem::exists(sock));
}

// ============================================================================
// Test 4 (H1 + M8): Busy pane action returns 422 immediately without blocking /answer,
//                   /close returns fast while turn is blocked, and stop() never deadlocks!
// ============================================================================
void test_h1_busy_action_nonblocking_and_clean_stop() {
    std::cout << "[TEST 4] H1 + M8: Busy pane action returns 422 non-blocking, /answer & stop() never deadlock...\n";
    ScopedTempDir td("h1");
    const auto ws = td.path / "busy_ws";
    std::filesystem::create_directories(ws);
    const std::string sock = (td.path / "h1.sock").string();
    const std::string db   = (td.path / "h1.db").string();

    auto mock = std::make_shared<ThreadSafeMockProvider>();
    wh::CollieServeOptions opts;
    opts.host_name   = "mako-h1";
    opts.socket_path = sock;
    opts.db_path     = db;
    opts.workspaces  = {{"busy_ws", ws.string(), ""}};
    opts.base_cfg.provider        = "mock";
    opts.base_cfg.model_name      = "test-slm";
    opts.base_cfg.workspace_dir   = ws.string();
    opts.base_cfg.execution_mode  = wh::AgentExecutionMode::Manual;
    opts.base_cfg.sandbox_enabled = false;
    opts.provider_factory         = [mock](const wh::HarnessConfig&) { return mock; };

    wh::CollieHeadlessHost host(opts);
    std::string err;
    CHECK(host.start(err));
    const std::string pane_id = host.initial_pane_ids().front();
    const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};

    // Trigger a tool call that blocks on approval while holding rt->engine_mu!
    wh::ToolCall tc;
    tc.id             = "call_h1_block";
    tc.name           = "write_file";
    tc.arguments_json = R"({"path":"h1_file.txt","content":"hello"})";
    mock->enqueue_tool_calls({tc});
    mock->enqueue_text("Done after approval.");

    auto rs = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/send", v1,
                           R"({"text":"Write h1_file.txt","requestId":"h1-send-1"})");
    CHECK(rs.ok && rs.status == 200);

    std::string ask_id;
    CHECK(wait_until([&]() {
        auto s = get_snapshot(sock);
        const auto* p = find_pane_in_snap(s, pane_id);
        if (!p || p->get("state").as_str() != "waiting") return false;
        const auto& asks = p->get("openAsks").as_arr();
        if (asks.empty()) return false;
        ask_id = asks[0].get("id").as_str();
        return !ask_id.empty();
    }));

    // Fire ALL engine_mu actions while pane is busy waiting on approval: MUST return 422 IMMEDIATELY!
    const auto t0 = std::chrono::steady_clock::now();
    for (const char* act : {"handoff", "checkpoint", "switch_profile", "cycle_mode", "warpgrid_status"}) {
        std::string req_id = std::string("h1-busy-") + act;
        auto ra = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/action", v1,
                               std::string(R"({"actionId":")") + act + R"(","requestId":")" + req_id + R"("})");
        CHECK(ra.ok && ra.status == 422);
        wh::Json ja;
        CHECK(wh::Json::try_parse(ra.body, ja) && ja.get("code").as_str() == "action-refused");
    }
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    CHECK(elapsed_ms < 2000);

    // /answer MUST still succeed without HTTP worker starvation!
    auto rans = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/answer", v1,
                             std::string(R"({"requestId":"h1-ans-1","askId":")") + ask_id +
                             R"(","revision":1,"answer":{"optionId":"allow"}})");
    CHECK(rans.ok && rans.status == 200);

    CHECK(wait_until([&]() {
        auto s = get_snapshot(sock);
        const auto* p = find_pane_in_snap(s, pane_id);
        return p && p->get("state").as_str() == "idle";
    }));

    // M8: Spawn a second pane via starter, block it on approval, and verify POST /close responds in < 500 ms!
    {
        auto snap0 = get_snapshot(sock);
        const std::string sp_id = find_pane_in_snap(snap0, pane_id)->get("workspaceId").as_str();
        auto rst = unix_request(sock, "POST", "/session/v1/starter/new-" + sp_id, v1,
                                R"({"requestId":"h1-m8-starter"})");
        CHECK(rst.ok && rst.status == 200);
        wh::Json jst;
        CHECK(wh::Json::try_parse(rst.body, jst));
        const std::string p2_id = jst.get("paneId").as_str();
        CHECK(!p2_id.empty());

        wh::ToolCall tc_m8;
        tc_m8.id             = "call_m8_close";
        tc_m8.name           = "write_file";
        tc_m8.arguments_json = R"({"path":"m8_close.txt","content":"never"})";
        mock->enqueue_tool_calls({tc_m8});
        auto rs_m8 = unix_request(sock, "POST", "/session/v1/pane/" + p2_id + "/send", v1,
                                  R"({"text":"Block before close","requestId":"m8-send-1"})");
        CHECK(rs_m8.ok && rs_m8.status == 200);
        CHECK(wait_until([&]() {
            auto s = get_snapshot(sock);
            const auto* p = find_pane_in_snap(s, p2_id);
            return p && p->get("state").as_str() == "waiting";
        }));

        const auto close_t0 = std::chrono::steady_clock::now();
        auto rcl = unix_request(sock, "POST", "/session/v1/close", v1,
                                std::string(R"({"kind":"pane","id":")") + p2_id +
                                R"(","requestId":"m8-close-1"})");
        const auto close_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - close_t0).count();
        CHECK(rcl.ok && rcl.status == 200);
        CHECK(close_ms < 500);
        // Pane is immediately gone from snapshot and POST /send returns 404 no-such-pane (M2)
        auto s_after = get_snapshot(sock);
        CHECK(find_pane_in_snap(s_after, p2_id) == nullptr);
        auto r404 = unix_request(sock, "POST", "/session/v1/pane/" + p2_id + "/send", v1,
                                 R"({"text":"after close","requestId":"m2-after-close"})");
        CHECK(r404.ok && r404.status == 404);
    }

    // Now block again on approval and verify stop() finishes cleanly in < 2s (no deadlock!)
    wh::ToolCall tc2;
    tc2.id             = "call_h1_stop";
    tc2.name           = "write_file";
    tc2.arguments_json = R"({"path":"h1_stop.txt","content":"never"})";
    mock->enqueue_tool_calls({tc2});
    auto rs2 = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/send", v1,
                            R"({"text":"Block on stop","requestId":"h1-send-2"})");
    CHECK(rs2.ok && rs2.status == 200);
    CHECK(wait_until([&]() {
        auto s = get_snapshot(sock);
        const auto* p = find_pane_in_snap(s, pane_id);
        return p && p->get("state").as_str() == "waiting";
    }));

    const auto stop_t0 = std::chrono::steady_clock::now();
    host.stop();
    const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - stop_t0).count();
    CHECK(stop_ms < 3000);
    CHECK(!std::filesystem::exists(sock));
    CHECK(!std::filesystem::exists(ws / "h1_stop.txt"));
}

// ============================================================================
// Test 5 (H2): Queued sends + explicit input_id settlement + abort queue clearing + per-turn cancel token
// ============================================================================
void test_h2_queued_sends_abort_and_per_turn_cancel() {
    std::cout << "[TEST 5] H2: Queued sends, explicit input_id settlement, abort clears queue, fresh turn starts clean...\n";
    ScopedTempDir td("h2");
    const auto ws = td.path / "q_ws";
    std::filesystem::create_directories(ws);
    const std::string sock = (td.path / "h2.sock").string();
    const std::string db   = (td.path / "h2.db").string();

    auto mock = std::make_shared<ThreadSafeMockProvider>();
    wh::CollieServeOptions opts;
    opts.host_name   = "mako-h2";
    opts.socket_path = sock;
    opts.db_path     = db;
    opts.workspaces  = {{"q_ws", ws.string(), ""}};
    opts.base_cfg.provider        = "mock";
    opts.base_cfg.model_name      = "test-slm";
    opts.base_cfg.workspace_dir   = ws.string();
    opts.base_cfg.execution_mode  = wh::AgentExecutionMode::Manual;
    opts.base_cfg.sandbox_enabled = false;
    opts.provider_factory         = [mock](const wh::HarnessConfig&) { return mock; };

    wh::CollieHeadlessHost host(opts);
    std::string err;
    CHECK(host.start(err));
    const std::string pane_id = host.initial_pane_ids().front();
    const std::string epoch   = host.server_epoch();
    const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};

    // Part A: Turn A blocks on approval while Turn B is queued behind it.
    // Approving Turn A must settle Turn A's own input_id (NOT Turn B's!), then run & settle Turn B!
    {
        wh::ToolCall tcA;
        tcA.id             = "call_h2_a";
        tcA.name           = "write_file";
        tcA.arguments_json = R"({"path":"h2_a.txt","content":"A"})";
        mock->enqueue_tool_calls({tcA});
        mock->enqueue_text("Reply A done");
        mock->enqueue_text("Reply B done");

        auto rA = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/send", v1,
                               R"({"text":"Turn A","requestId":"h2-req-A"})");
        CHECK(rA.ok && rA.status == 200);

        std::string ask_id;
        CHECK(wait_until([&]() {
            auto s = get_snapshot(sock);
            const auto* p = find_pane_in_snap(s, pane_id);
            if (!p || p->get("state").as_str() != "waiting") return false;
            const auto& asks = p->get("openAsks").as_arr();
            if (asks.empty()) return false;
            ask_id = asks[0].get("id").as_str();
            return !ask_id.empty();
        }));

        // Queue Turn B while Turn A is blocked!
        auto rB = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/send", v1,
                               R"({"text":"Turn B","requestId":"h2-req-B"})");
        CHECK(rB.ok && rB.status == 200);

        // Fetch cursor before answering so we see incremental settled events
        auto rpre = unix_request(sock, "GET",
                                 "/session/v1/pane/" + pane_id + "/events?after=0&epoch=" + epoch, v1);
        wh::Json jpre;
        CHECK(wh::Json::try_parse(rpre.body, jpre));
        std::string input_id_A, input_id_B;
        for (const auto& ev : jpre.get("events").as_arr()) {
            if (ev.get("type").as_str() != "item") continue;
            const auto& it = ev.get("item");
            if (it.get("kind").as_str() == "user") {
                if (it.get("requestId").as_str() == "h2-req-A") input_id_A = it.get("id").as_str();
                if (it.get("requestId").as_str() == "h2-req-B") input_id_B = it.get("id").as_str();
            }
        }
        CHECK(!input_id_A.empty() && !input_id_B.empty() && input_id_A != input_id_B);
        const uint64_t cur_before = static_cast<uint64_t>(jpre.get("next").as_int(0));

        // Approve Turn A -> Turn A finishes and Turn B runs automatically!
        auto rans = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/answer", v1,
                                 std::string(R"({"requestId":"h2-ans-A","askId":")") + ask_id +
                                 R"(","revision":1,"answer":{"optionId":"allow"}})");
        CHECK(rans.ok && rans.status == 200);

        CHECK(wait_until([&]() {
            auto s = get_snapshot(sock);
            const auto* p = find_pane_in_snap(s, pane_id);
            if (!p || p->get("state").as_str() != "idle") return false;
            auto rev = unix_request(sock, "GET",
                                    "/session/v1/pane/" + pane_id + "/events?after=0&epoch=" + epoch, v1);
            return rev.body.find("Reply B done") != std::string::npos;
        }));

        // Verify incremental events contain BOTH settled(input_id_A) AND settled(input_id_B) in order!
        auto rinc = unix_request(sock, "GET",
                                 "/session/v1/pane/" + pane_id + "/events?after=" +
                                     std::to_string(cur_before) + "&epoch=" + epoch,
                                 v1);
        wh::Json jinc;
        CHECK(wh::Json::try_parse(rinc.body, jinc));
        std::vector<std::string> settled_order;
        for (const auto& ev : jinc.get("events").as_arr()) {
            if (ev.get("type").as_str() == "settled") {
                settled_order.push_back(ev.get("inputId").as_str());
            }
        }
        CHECK(settled_order.size() == 2u);
        if (settled_order.size() == 2u) {
            CHECK(settled_order[0] == input_id_A);
            CHECK(settled_order[1] == input_id_B);
        }
    }

    // Part B: Turn C blocks on approval, Turn D is queued, POST /abort clears queue & emits settled for both,
    // and subsequent Turn E starts cleanly with its own fresh cancel token!
    {
        wh::ToolCall tcC;
        tcC.id             = "call_h2_c";
        tcC.name           = "write_file";
        tcC.arguments_json = R"({"path":"h2_c.txt","content":"C"})";
        mock->enqueue_tool_calls({tcC});

        auto rC = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/send", v1,
                               R"({"text":"Turn C","requestId":"h2-req-C"})");
        CHECK(rC.ok && rC.status == 200);
        CHECK(wait_until([&]() {
            auto s = get_snapshot(sock);
            const auto* p = find_pane_in_snap(s, pane_id);
            return p && p->get("state").as_str() == "waiting";
        }));

        auto rD = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/send", v1,
                               R"({"text":"Turn D queued","requestId":"h2-req-D"})");
        CHECK(rD.ok && rD.status == 200);

        auto rpre = unix_request(sock, "GET",
                                 "/session/v1/pane/" + pane_id + "/events?after=0&epoch=" + epoch, v1);
        wh::Json jpre;
        CHECK(wh::Json::try_parse(rpre.body, jpre));
        const uint64_t cur_before = static_cast<uint64_t>(jpre.get("next").as_int(0));

        // Abort!
        auto rab = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/abort", v1,
                                R"({"requestId":"h2-abort-CD"})");
        CHECK(rab.ok && rab.status == 200);

        CHECK(wait_until([&]() {
            auto s = get_snapshot(sock);
            const auto* p = find_pane_in_snap(s, pane_id);
            return p && p->get("state").as_str() == "idle" && p->get("openAsks").as_arr().empty();
        }));

        // Verify BOTH C and queued D emitted settled(unanswered/aborted)
        auto rinc = unix_request(sock, "GET",
                                 "/session/v1/pane/" + pane_id + "/events?after=" +
                                     std::to_string(cur_before) + "&epoch=" + epoch,
                                 v1);
        wh::Json jinc;
        CHECK(wh::Json::try_parse(rinc.body, jinc));
        int aborted_settled = 0;
        for (const auto& ev : jinc.get("events").as_arr()) {
            if (ev.get("type").as_str() == "settled" &&
                ev.get("status").as_str() == "unanswered" &&
                ev.get("reason").as_str() == "aborted") {
                ++aborted_settled;
            }
        }
        CHECK(aborted_settled == 2);

        // Subsequent Turn E runs cleanly with its own per-turn cancel token (not cancelled by Turn C's abort!)
        mock->enqueue_text("Turn E succeeded cleanly!");
        auto rE = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/send", v1,
                               R"({"text":"Turn E","requestId":"h2-req-E"})");
        CHECK(rE.ok && rE.status == 200);
        CHECK(wait_until([&]() {
            auto s = get_snapshot(sock);
            const auto* p = find_pane_in_snap(s, pane_id);
            if (!p || p->get("state").as_str() != "idle") return false;
            auto rev = unix_request(sock, "GET",
                                    "/session/v1/pane/" + pane_id + "/events?after=0&epoch=" + epoch, v1);
            return rev.body.find("Turn E succeeded cleanly!") != std::string::npos;
        }));
    }

    host.stop();
}

// ============================================================================
// Test 6 (H4 + H9 + M6): Restart with > 500 SQLite turns restores NEWEST turns with zero ID collision
//                        + paginated /conversation/:id/items works past 500 turns!
// ============================================================================
void test_h4_h9_restart_newest_turns_no_id_collision() {
    std::cout << "[TEST 6] H4 + H9 + M6: Restart with 560 SQLite turns restores newest 500 & zero ID collision...\n";
    ScopedTempDir td("h4h9");
    const auto ws = td.path / "hist_ws";
    std::filesystem::create_directories(ws);
    const std::string sock = (td.path / "h4h9.sock").string();
    const std::string db   = (td.path / "h4h9.db").string();

    const std::string expected_pane_id =
        wh::CollieHeadlessHost::make_canonical_pane_id("hist_ws", ws.string());

    // Seed 560 historical turns (280 pairs) in SQLite!
    {
        wh::storage::MakoStore seed;
        std::string serr;
        CHECK(seed.open(db, &serr));
        std::string prev_id;
        for (int i = 1; i <= 560; ++i) {
            wh::storage::TurnRecord tr;
            tr.id         = "seed-turn-" + std::to_string(i);
            tr.session_id = expected_pane_id;
            tr.parent_id  = prev_id;
            tr.role       = (i % 2 == 1) ? "user" : "assistant";
            tr.content    = "Message number #" + std::to_string(i);
            tr.created_ms = 1700000000000LL + i * 1000LL;
            wh::storage::TurnRecord saved;
            CHECK(seed.append_turn(tr, &saved));
            prev_id = saved.id;
        }
        // Also verify MakoStore::read_recent_session_turns directly
        auto recent = seed.read_recent_session_turns(expected_pane_id, 500);
        CHECK(recent.size() == 500u);
        CHECK(recent.front().id == "seed-turn-61");
        CHECK(recent.back().id == "seed-turn-560");
        seed.close();
    }

    auto mock = std::make_shared<ThreadSafeMockProvider>();
    wh::CollieServeOptions opts;
    opts.host_name   = "mako-h9";
    opts.socket_path = sock;
    opts.db_path     = db;
    opts.workspaces  = {{"hist_ws", ws.string(), ""}};
    opts.base_cfg.provider        = "mock";
    opts.base_cfg.model_name      = "test-slm";
    opts.base_cfg.workspace_dir   = ws.string();
    opts.base_cfg.execution_mode  = wh::AgentExecutionMode::Manual;
    opts.base_cfg.sandbox_enabled = false;
    opts.provider_factory         = [mock](const wh::HarnessConfig&) { return mock; };

    const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};
    std::string live_user_id, live_reply_id;

    {
        wh::CollieHeadlessHost host(opts);
        std::string err;
        CHECK(host.start(err));
        const std::string epoch = host.server_epoch();

        // Check restored events contain newest turn #560 and NOT oldest turn #1!
        auto rev = unix_request(sock, "GET",
                                "/session/v1/pane/" + expected_pane_id + "/events?after=0&epoch=" + epoch, v1);
        CHECK(rev.ok && rev.status == 200);
        CHECK(rev.body.find("Message number #560") != std::string::npos);
        CHECK(rev.body.find("Message number #61") != std::string::npos);
        CHECK(rev.body.find("Message number #1\"") == std::string::npos);

        // Execute a live turn after restart and verify its IDs are DB-aligned & unique
        mock->enqueue_text("Fresh reply after 560 turns", "Fresh thinking");
        auto rs = unix_request(sock, "POST", "/session/v1/pane/" + expected_pane_id + "/send", v1,
                               R"({"text":"Fresh prompt 561","requestId":"req-561"})");
        CHECK(rs.ok && rs.status == 200);
        CHECK(wait_until([&]() {
            auto s = get_snapshot(sock);
            const auto* p = find_pane_in_snap(s, expected_pane_id);
            if (!p || p->get("state").as_str() != "idle") return false;
            auto r2 = unix_request(sock, "GET",
                                   "/session/v1/pane/" + expected_pane_id + "/events?after=0&epoch=" + epoch, v1);
            return r2.body.find("Fresh reply after 560 turns") != std::string::npos;
        }));

        auto rev2 = unix_request(sock, "GET",
                                 "/session/v1/pane/" + expected_pane_id + "/events?after=0&epoch=" + epoch, v1);
        wh::Json j2;
        CHECK(wh::Json::try_parse(rev2.body, j2));
        std::set<std::string> seen_item_ids;
        bool duplicate_id = false;
        for (const auto& ev : j2.get("events").as_arr()) {
            if (ev.get("type").as_str() != "item") continue;
            const auto& it = ev.get("item");
            const std::string id = it.get("id").as_str();
            if (!seen_item_ids.insert(id).second) duplicate_id = true;
            if (it.get("text").as_str() == "Fresh prompt 561") live_user_id = id;
            if (it.get("text").as_str() == "Fresh reply after 560 turns") live_reply_id = id;
        }
        CHECK(!duplicate_id);
        CHECK(!live_user_id.empty() && !live_reply_id.empty() && live_user_id != live_reply_id);
        // Verify parent chain points to seed-turn-560!
        auto stored_user = host.store().get_turn(live_user_id);
        auto stored_reply = host.store().get_turn(live_reply_id);
        CHECK(stored_user.has_value() && stored_user->parent_id == "seed-turn-560");
        CHECK(stored_reply.has_value() && stored_reply->parent_id == live_user_id);

        // M6: Verify closed SQLite conversation with 560+ turns paginates cleanly with limit+1/offset
        {
            wh::storage::TurnRecord extra;
            extra.id = "m6-seed-1";
            extra.session_id = "m6-big-sess";
            extra.role = "user";
            extra.content = "turn 1";
            extra.created_ms = 1700000000000LL;
            CHECK(host.store().append_turn(extra));
            for (int k = 2; k <= 520; ++k) {
                wh::storage::TurnRecord tr;
                tr.id = "m6-seed-" + std::to_string(k);
                tr.session_id = "m6-big-sess";
                tr.role = (k % 2 == 1) ? "user" : "assistant";
                tr.content = "turn " + std::to_string(k);
                tr.created_ms = 1700000000000LL + k;
                CHECK(host.store().append_turn(tr));
            }
            auto rp1 = unix_request(sock, "GET",
                                    "/session/v1/conversation/m6-big-sess/items?limit=250", v1);
            CHECK(rp1.ok && rp1.status == 200);
            wh::Json jp1;
            CHECK(wh::Json::try_parse(rp1.body, jp1));
            CHECK(jp1.get("items").as_arr().size() == 250u);
            CHECK(jp1.get("more").as_bool(false) == true);
            CHECK(jp1.get("next").as_str() == "c:250");

            auto rp2 = unix_request(sock, "GET",
                                    "/session/v1/conversation/m6-big-sess/items?after=c:250&limit=250", v1);
            wh::Json jp2;
            CHECK(rp2.ok && rp2.status == 200 && wh::Json::try_parse(rp2.body, jp2));
            CHECK(jp2.get("items").as_arr().size() == 250u);
            CHECK(jp2.get("more").as_bool(false) == true);
            CHECK(jp2.get("next").as_str() == "c:500");

            auto rp3 = unix_request(sock, "GET",
                                    "/session/v1/conversation/m6-big-sess/items?after=c:500&limit=250", v1);
            wh::Json jp3;
            CHECK(rp3.ok && rp3.status == 200 && wh::Json::try_parse(rp3.body, jp3));
            CHECK(jp3.get("items").as_arr().size() == 20u);
            CHECK(jp3.get("more").as_bool(true) == false);
            CHECK(!jp3.has("next"));
        }

        host.stop();
    }

    // Restart a SECOND time and verify live_user_id / live_reply_id match SQLite IDs with zero duplication!
    {
        wh::CollieHeadlessHost host2(opts);
        std::string err2;
        CHECK(host2.start(err2));
        auto rev = unix_request(sock, "GET",
                                "/session/v1/pane/" + expected_pane_id + "/events?after=0&epoch=" + host2.server_epoch(),
                                v1);
        wh::Json j;
        CHECK(wh::Json::try_parse(rev.body, j));
        bool found_same_user_id = false, found_same_reply_id = false;
        for (const auto& ev : j.get("events").as_arr()) {
            if (ev.get("type").as_str() != "item") continue;
            const auto& it = ev.get("item");
            if (it.get("id").as_str() == live_user_id) found_same_user_id = true;
            if (it.get("id").as_str() == live_reply_id) found_same_reply_id = true;
        }
        CHECK(found_same_user_id);
        CHECK(found_same_reply_id);
        host2.stop();
    }
}

// ============================================================================
// Test 7 (H10): Two workspaces with identical basename get distinct canonical-hash IDs & isolated histories
// ============================================================================
void test_h10_identical_basename_isolation() {
    std::cout << "[TEST 7] H10: Identical basename workspaces (/a/api vs /b/api) get distinct IDs & isolated histories...\n";
    ScopedTempDir td("h10");
    const auto ws_a = td.path / "a" / "api";
    const auto ws_b = td.path / "b" / "api";
    std::filesystem::create_directories(ws_a);
    std::filesystem::create_directories(ws_b);
    const std::string sock = (td.path / "h10.sock").string();
    const std::string db   = (td.path / "h10.db").string();

    auto mock = std::make_shared<ThreadSafeMockProvider>();
    wh::CollieServeOptions opts;
    opts.host_name   = "mako-h10";
    opts.socket_path = sock;
    opts.db_path     = db;
    opts.workspaces  = {{"api", ws_a.string(), ""}, {"api", ws_b.string(), ""}};
    opts.base_cfg.provider        = "mock";
    opts.base_cfg.model_name      = "test-slm";
    opts.base_cfg.workspace_dir   = ws_a.string();
    opts.base_cfg.execution_mode  = wh::AgentExecutionMode::Manual;
    opts.base_cfg.sandbox_enabled = false;
    opts.provider_factory         = [mock](const wh::HarnessConfig&) { return mock; };

    const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};
    const std::string id_a = wh::CollieHeadlessHost::make_canonical_pane_id("api", ws_a.string());
    const std::string id_b = wh::CollieHeadlessHost::make_canonical_pane_id("api", ws_b.string());
    CHECK(id_a != id_b);
    CHECK(id_a.rfind("mako-api-", 0) == 0);
    CHECK(id_b.rfind("mako-api-", 0) == 0);

    {
        wh::CollieHeadlessHost host(opts);
        std::string err;
        CHECK(host.start(err));
        auto ids = host.initial_pane_ids();
        CHECK(ids.size() == 2u && ids[0] == id_a && ids[1] == id_b);

        mock->enqueue_text("Secret reply for project A");
        auto ra = unix_request(sock, "POST", "/session/v1/pane/" + id_a + "/send", v1,
                               R"({"text":"Prompt only in A","requestId":"h10-a"})");
        CHECK(ra.ok && ra.status == 200);
        CHECK(wait_until([&]() {
            auto r = unix_request(sock, "GET", "/session/v1/pane/" + id_a + "/events?after=0&epoch=" + host.server_epoch(), v1);
            return r.body.find("Secret reply for project A") != std::string::npos;
        }));

        mock->enqueue_text("Secret reply for project B");
        auto rb = unix_request(sock, "POST", "/session/v1/pane/" + id_b + "/send", v1,
                               R"({"text":"Prompt only in B","requestId":"h10-b"})");
        CHECK(rb.ok && rb.status == 200);
        CHECK(wait_until([&]() {
            auto r = unix_request(sock, "GET", "/session/v1/pane/" + id_b + "/events?after=0&epoch=" + host.server_epoch(), v1);
            return r.body.find("Secret reply for project B") != std::string::npos;
        }));

        host.stop();
    }

    // Restart with ONLY ws_b and verify zero leakage from ws_a!
    {
        wh::CollieServeOptions opts_b = opts;
        opts_b.workspaces = {{"api", ws_b.string(), ""}};
        wh::CollieHeadlessHost host_b(opts_b);
        std::string err;
        CHECK(host_b.start(err));
        CHECK(host_b.initial_pane_ids().size() == 1u && host_b.initial_pane_ids()[0] == id_b);
        auto rev = unix_request(sock, "GET",
                                "/session/v1/pane/" + id_b + "/events?after=0&epoch=" + host_b.server_epoch(), v1);
        CHECK(rev.body.find("Secret reply for project B") != std::string::npos);
        CHECK(rev.body.find("Secret reply for project A") == std::string::npos);
        host_b.stop();
    }
}

// ============================================================================
// Test 8 (H5 + M3 + L1): Reset reply > 8 MiB stays <= 7.5 MiB with trimmed > 0;
//                        M3 partial compaction preserves history; L1 open_asks pruned!
// ============================================================================
void test_h5_reset_budget_m3_compaction_and_l1_pruning() {
    std::cout << "[TEST 8] H5 + M3 + L1: Reset <= 7.5 MiB with trimmed > 0, partial compaction & open_asks pruning...\n";
    ScopedTempDir td("h5");
    const std::string sock = (td.path / "h5.sock").string();

    wh::SpaceManager mgr;
    const std::string sp = mgr.add_space("big", td.path.string(), "main", true);
    const std::string pid = mgr.add_pane(sp, "BigPane", "mako", "test", "main");

    // Push 200 items of ~55 KiB each (~11 MiB total > 8 MiB!)
    const std::string big_payload(55u * 1024u, 'Z');
    for (int i = 1; i <= 200; ++i) {
        mgr.upsert_pane_item(pid, "big-" + std::to_string(i), "reply",
                             "ITEM_" + std::to_string(i) + "_" + big_payload, /*partial=*/false);
    }

    wh::CollieDurableServer srv;
    std::string err;
    CHECK(srv.start_unix(sock, wh::make_collie_space_adapter(mgr, "h5-host"), err));
    srv.set_ready(true);

    const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};
    auto rev = unix_request(sock, "GET",
                            "/session/v1/pane/" + pid + "/events?after=0&epoch=" + srv.epoch(), v1);
    CHECK(rev.ok && rev.status == 200);
    static constexpr size_t kLimit7_5MiB = 7u * 1024u * 1024u + 512u * 1024u;
    CHECK(rev.body.size() <= kLimit7_5MiB);

    wh::Json j;
    CHECK(wh::Json::try_parse(rev.body, j));
    CHECK(j.get("reset").as_bool(false) == true);
    CHECK(j.get("trimmed").as_int(0) > 0);
    // Newest item (#200) MUST be preserved, oldest item (#1) MUST have been trimmed!
    CHECK(rev.body.find("ITEM_200_") != std::string::npos);
    CHECK(rev.body.find("ITEM_1_") == std::string::npos);

    srv.stop();

    // M3: 2500 partial streaming updates must NOT evict earlier user item from 2000-event ring!
    {
        wh::SpaceManager mgr2;
        const std::string s2 = mgr2.add_space("m3", td.path.string(), "main", true);
        const std::string p2 = mgr2.add_pane(s2, "Stream", "mako", "test", "main");
        mgr2.upsert_pane_item(p2, "user-first", "user", "Do not evict me!", false);
        for (int i = 0; i < 2500; ++i) {
            mgr2.upsert_pane_item(p2, "stream-1", "reply", "chunk " + std::to_string(i), /*partial=*/true);
        }
        mgr2.upsert_pane_item(p2, "stream-1", "reply", "final chunk", /*partial=*/false);
        wh::PaneSession ps;
        CHECK(mgr2.get_pane(p2, ps));
        CHECK(ps.events.size() <= 10u);
        CHECK(!ps.events.empty() && ps.events.front().item_id == "user-first");
    }

    // L1: Resolving 100 asks must prune open_asks to 0 while keeping decided_asks bounded
    {
        wh::SpaceManager mgr3;
        const std::string s3 = mgr3.add_space("l1", td.path.string(), "main", true);
        const std::string p3 = mgr3.add_pane(s3, "Asks", "mako", "test", "main");
        for (int i = 0; i < 100; ++i) {
            std::string aid = mgr3.open_pane_ask(p3, "permission", "Ask " + std::to_string(i), "Body", {"Allow", "Deny"});
            CHECK(mgr3.answer_pane_ask(p3, aid, "Allow"));
        }
        wh::PaneSession ps;
        CHECK(mgr3.get_pane(p3, ps));
        CHECK(ps.open_asks.empty());
        CHECK(ps.decided_asks.size() == 100u);
    }
}

// ============================================================================
// Test 9 (H7 + H8): Truncated permission ask emits cleaned:true & omits allow-always;
//                   HTTP transport refuses cycle_mode with 422 action-refused!
// ============================================================================
void test_h7_h8_cleaned_ask_and_http_cycle_mode_refused() {
    std::cout << "[TEST 9] H7 + H8: Truncated permission ask emits cleaned:true & omits allow-always; HTTP refuses cycle_mode...\n";
    ScopedTempDir td("h7h8");
    const auto ws = td.path / "sec_ws";
    std::filesystem::create_directories(ws);
    const std::string sock = (td.path / "h7h8.sock").string();
    const std::string db   = (td.path / "h7h8.db").string();

    auto mock = std::make_shared<ThreadSafeMockProvider>();
    const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};

    // Part A (H8 over AF_UNIX): Huge > 768 byte tool args triggers truncation -> cleaned: true & NO allow-always!
    {
        wh::CollieServeOptions opts;
        opts.host_name   = "mako-h8";
        opts.socket_path = sock;
        opts.db_path     = db;
        opts.workspaces  = {{"sec_ws", ws.string(), ""}};
        opts.base_cfg.provider        = "mock";
        opts.base_cfg.model_name      = "test-slm";
        opts.base_cfg.workspace_dir   = ws.string();
        opts.base_cfg.execution_mode  = wh::AgentExecutionMode::Manual;
        opts.base_cfg.sandbox_enabled = false;
        opts.provider_factory         = [mock](const wh::HarnessConfig&) { return mock; };

        wh::CollieHeadlessHost host(opts);
        std::string err;
        CHECK(host.start(err));
        const std::string pane_id = host.initial_pane_ids().front();

        wh::ToolCall tc;
        tc.id   = "call_huge_args";
        tc.name = "write_file";
        tc.arguments_json = std::string(R"({"path":"huge.txt","content":")") + std::string(1500, 'A') + R"("})";
        mock->enqueue_tool_calls({tc});
        mock->enqueue_text("Skipped huge write.");

        auto rs = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/send", v1,
                               R"({"text":"Write huge file","requestId":"h8-send-1"})");
        CHECK(rs.ok && rs.status == 200);

        std::string ask_id;
        CHECK(wait_until([&]() {
            auto s = get_snapshot(sock);
            const auto* p = find_pane_in_snap(s, pane_id);
            if (!p || p->get("state").as_str() != "waiting") return false;
            const auto& asks = p->get("openAsks").as_arr();
            if (asks.empty()) return false;
            ask_id = asks[0].get("id").as_str();
            return !ask_id.empty();
        }));

        auto snap = get_snapshot(sock);
        const auto& ask = find_pane_in_snap(snap, pane_id)->get("openAsks").as_arr()[0];
        CHECK(ask.get("cleaned").as_bool(false) == true);
        bool saw_allow_always = false, saw_allow = false, saw_deny = false;
        for (const auto& o : ask.get("options").as_arr()) {
            if (o.get("effect").as_str() == "allow-always") saw_allow_always = true;
            if (o.get("effect").as_str() == "allow") saw_allow = true;
            if (o.get("effect").as_str() == "deny") saw_deny = true;
        }
        CHECK(!saw_allow_always);
        CHECK(saw_allow);
        CHECK(saw_deny);

        // Even attempting to submit allow_always directly MUST be rejected with 400 bad-option!
        auto rbad = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/answer", v1,
                                 std::string(R"({"requestId":"h8-bad-always","askId":")") + ask_id +
                                 R"(","revision":1,"answer":{"optionId":"allow_always"}})");
        CHECK(rbad.ok && rbad.status == 400);

        // Deny cleanly to wrap up
        auto rdeny = unix_request(sock, "POST", "/session/v1/pane/" + pane_id + "/answer", v1,
                                  std::string(R"({"requestId":"h8-deny","askId":")") + ask_id +
                                  R"(","revision":1,"answer":{"optionId":"deny"}})");
        CHECK(rdeny.ok && rdeny.status == 200);
        host.stop();
    }

    // Part B (H7 over HTTP): HTTP transport MUST refuse cycle_mode with 422 action-refused!
    {
        const std::string token = "collie-http-h7-test-secret-token-0123456789";
        wh::CollieServeOptions opts;
        opts.host_name    = "mako-http";
        opts.http_bind    = "127.0.0.1:0";
        opts.bearer_token = token;
        opts.db_path      = (td.path / "h7_http.db").string();
        opts.workspaces   = {{"sec_ws", ws.string(), ""}};
        opts.base_cfg.provider        = "mock";
        opts.base_cfg.model_name      = "test-slm";
        opts.base_cfg.workspace_dir   = ws.string();
        opts.base_cfg.execution_mode  = wh::AgentExecutionMode::Manual;
        opts.base_cfg.sandbox_enabled = false;
        opts.provider_factory         = [mock](const wh::HarnessConfig&) { return mock; };

        wh::CollieHeadlessHost host(opts);
        std::string err;
        CHECK(host.start(err));
        const std::string pane_id = host.initial_pane_ids().front();
        const std::string bound = host.bound_address();
        const int port = std::atoi(bound.substr(bound.rfind(':') + 1).c_str());
        CHECK(port > 0);

        const std::vector<std::pair<std::string, std::string>> hhdr = {
            {"X-Collie-Session", "1"},
            {"Authorization", "Bearer " + token},
        };
        auto rcm = tcp_request("127.0.0.1", port, "POST", "/session/v1/pane/" + pane_id + "/action",
                               hhdr, R"({"actionId":"cycle_mode","requestId":"h7-http-cm"})");
        CHECK(rcm.ok && rcm.status == 422);
        wh::Json jcm;
        CHECK(wh::Json::try_parse(rcm.body, jcm) && jcm.get("code").as_str() == "action-refused");

        host.stop();
    }
}

} // namespace

int main() {
    test_mako_store_session_queries();
    test_collie_headless_host_full_e2e();
    test_cli_collie_serve_sigterm_shutdown();
    test_h1_busy_action_nonblocking_and_clean_stop();
    test_h2_queued_sends_abort_and_per_turn_cancel();
    test_h4_h9_restart_newest_turns_no_id_collision();
    test_h10_identical_basename_isolation();
    test_h5_reset_budget_m3_compaction_and_l1_pruning();
    test_h7_h8_cleaned_ask_and_http_cycle_mode_refused();
    std::printf("[Collie Serve (Pilar 2)] %d/%d checks passed, %d failed\n",
                g_passed, g_passed + g_failed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
