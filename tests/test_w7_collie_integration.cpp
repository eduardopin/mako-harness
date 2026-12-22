// MAKO Harness v4 — Wave 7 End-to-End Collie Integration Test Suite
// Tests:
//  1. CollieDurableServer + make_collie_space_adapter over temp AF_UNIX socket:
//     - GET /session/v1/hello -> 200 OK
//     - GET /session/v1/snapshot -> dashboard_url, warpgrid_online, decode_tps, vram_used_mib,
//       kv_usage_pct, approval_mode, cwd, git_branch, git_remote + cycle_mode & warpgrid_status belt actions
//     - POST /session/v1/pane/:id/send -> invokes on_remote_send
//     - POST /session/v1/pane/:id/answer -> invokes on_remote_answer AND unblocks waiting approval CV
//     - POST /session/v1/pane/:id/abort -> invokes on_remote_abort
//     - POST /session/v1/pane/:id/action (cycle_mode, warpgrid_status) -> invokes on_remote_action & appends note
//  2. Full LiveTuiRuntime end-to-end with Collie socket:
//     - Live snapshot metadata + Cockpit Dashboard URL rendering
//     - /dash, /dash status, /dash tui, /dash gui slash commands
//     - Remote cycle_mode & warpgrid_status actions syncing back to UI
//     - Mobile approval round-trip (ApprovalModal <-> Collie Ask -> POST /answer -> unblocks & executes)
//     - Desktop approval resolution clears Collie open Ask
//     - Mobile abort (POST /abort cancels approval wait, preserves file, closes modal)
//     - Mobile send (POST /send feeds async LiveTuiRuntime)
//     - --no-collie disables server & live-socket safety guard does not clobber an active server

#include "../src/cli/cli_internal.hpp"
#include "../src/cli/cli_tui_internal.hpp"

#include "harness/auto_discover.hpp"
#include "harness/collie_bridge.hpp"
#include "harness/collie_spaces_adapter.hpp"
#include "harness/platform.hpp"
#include "harness/profiles.hpp"
#include "harness/spaces.hpp"
#include "tui/app.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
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
               ("mako_w7_" + tag + "_" + std::to_string(::getpid()) + "_" +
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

void write_file_str(const std::filesystem::path& p, const std::string& s) {
    std::error_code ec;
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
}

bool wait_until(const std::function<bool()>& pred, int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

std::string last_assistant_text(const wh::tui::WorkbenchState& st) {
    for (auto it = st.messages.rbegin(); it != st.messages.rend(); ++it) {
        if (it->role == wh::Role::Assistant) return it->content;
    }
    return {};
}

// ============================================================================
// 1. CollieDurableServer + make_collie_space_adapter Full Wire & Hooks Test
// ============================================================================
void test_adapter_hooks_metadata_and_cv_approval() {
    std::cout << "[TEST 1] CollieDurableServer + SpaceAdapter hooks, metadata, CV approval, abort & actions...\n";
    ScopedTempDir td("adapter");
    const std::string sock = (td.path / "collie.sock").string();

    wh::SpaceManager mgr;
    std::string sp = mgr.add_space("mako", "/tmp/mako-repo", "feat/v4-w7-collie-core", true);
    std::string pid = mgr.add_pane(sp, "Local", "warpgrid", "Qwen3-30B-A3B", "feat/v4-w7-collie-core");

    wh::CockpitSnapshot ck;
    ck.warpgrid_connected = true;
    ck.decode_tok_s       = 74.5f;
    ck.vram_used_mib      = 18432;
    ck.kv_blocks_used     = 40;
    ck.kv_blocks_total    = 100;
    ck.kv_usage_pct       = 40.0f;
    ck.dashboard_url      = "http://127.0.0.1:38471/dashboard";
    ck.approval_mode      = "MANUAL";
    ck.cwd                = "/tmp/mako-repo";
    ck.git_branch         = "feat/v4-w7-collie-core";
    ck.git_remote         = "github.com/mako/mako";
    mgr.update_pane_cockpit(pid, ck);

    std::mutex cv_mu;
    std::condition_variable cv;
    bool cv_resolved = false;
    std::string cv_answer;
    std::string cv_ask_id;

    std::mutex hook_mu;
    std::string sent_pane, sent_text;
    int abort_count = 0;
    std::string abort_pane;
    std::vector<std::string> action_ids_called;

    wh::CollieSpaceHooks hooks;
    hooks.on_remote_send = [&](const std::string& p, const std::string& txt) {
        std::lock_guard<std::mutex> lk(hook_mu);
        sent_pane = p;
        sent_text = txt;
    };
    hooks.on_remote_answer = [&](const std::string& /*p*/, const std::string& aid, const std::string& ans) {
        {
            std::lock_guard<std::mutex> lk(cv_mu);
            cv_ask_id   = aid;
            cv_answer   = ans;
            cv_resolved = true;
        }
        cv.notify_all();
    };
    hooks.on_remote_abort = [&](const std::string& p) {
        std::lock_guard<std::mutex> lk(hook_mu);
        ++abort_count;
        abort_pane = p;
    };
    hooks.on_remote_action = [&](const std::string& /*p*/, const std::string& aid, std::string& note) -> bool {
        {
            std::lock_guard<std::mutex> lk(hook_mu);
            action_ids_called.push_back(aid);
        }
        if (aid == "cycle_mode") {
            note = "Mode -> AUTO";
            return true;
        }
        if (aid == "warpgrid_status") {
            note = "WarpGrid ONLINE · 74.5 tok/s · VRAM 18432 MiB · KV 40.0% · http://127.0.0.1:38471/dashboard";
            return true;
        }
        return false;
    };

    wh::CollieDurableServer srv;
    std::string err;
    CHECK(srv.start_unix(sock, wh::make_collie_space_adapter(mgr, "mako", hooks), err));
    CHECK(err.empty());
    srv.set_ready(true);

    const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};

    // 1a. GET /session/v1/hello -> 200 OK with WIRE.md v1 plural caps
    {
        auto r = unix_request(sock, "GET", "/session/v1/hello");
        CHECK(r.ok && r.status == 200);
        wh::Json j;
        CHECK(wh::Json::try_parse(r.body, j));
        CHECK(j.get("service").as_str() == "collie-durable");
        CHECK(j.get("ready").as_bool(false) == true);
        const auto& caps = j.get("caps");
        CHECK(caps.get("asks").as_bool(false) == true);
        CHECK(caps.get("starters").as_bool(false) == true);
        CHECK(caps.get("actions").as_bool(false) == true);
        CHECK(caps.get("history").as_bool(false) == true);
        CHECK(caps.get("reopen").as_bool(false) == true);
        CHECK(caps.get("terminal").as_bool(true) == false);
    }

    // 1b. GET /session/v1/snapshot -> verifies enriched metadata + WIRE.md required fields + belt actions
    std::string initial_turn_id;
    {
        auto r = unix_request(sock, "GET", "/session/v1/snapshot", v1);
        CHECK(r.ok && r.status == 200);
        wh::Json snap;
        CHECK(wh::Json::try_parse(r.body, snap));
        CHECK(snap.get("panes").is_array() && snap.get("panes").as_arr().size() == 1u);

        const auto& pj = snap.get("panes").as_arr()[0];
        CHECK(pj.get("lastActiveAt").as_int(0) > 1000000000000LL);
        initial_turn_id = pj.get("turnId").as_str();
        CHECK(!initial_turn_id.empty());
        CHECK(pj.has("openAsks") && pj.get("openAsks").is_array());
        CHECK(pj.has("meta") && pj.get("meta").is_object());
        const auto& meta = pj.get("meta");
        CHECK(meta.get("dashboard_url").as_str() == "http://127.0.0.1:38471/dashboard");
        CHECK(meta.get("warpgrid_online").as_bool(false) == true);
        CHECK(meta.get("decode_tps").as_num() > 74.0);
        CHECK(meta.get("vram_used_mib").as_int() == 18432);
        CHECK(meta.get("kv_usage_pct").as_num() >= 39.9 && meta.get("kv_usage_pct").as_num() <= 40.1);
        CHECK(meta.get("approval_mode").as_str() == "MANUAL");
        CHECK(meta.get("cwd").as_str() == "/tmp/mako-repo");
        CHECK(meta.get("git_branch").as_str() == "feat/v4-w7-collie-core");
        CHECK(meta.get("git_remote").as_str() == "github.com/mako/mako");

        // Also mirrored on cockpit for convenience
        const auto& ck_j = pj.get("cockpit");
        CHECK(ck_j.get("dashboard_url").as_str() == "http://127.0.0.1:38471/dashboard");
        CHECK(ck_j.get("warpgrid_online").as_bool(false) == true);
        CHECK(ck_j.get("approval_mode").as_str() == "MANUAL");

        // Verify cycle_mode & warpgrid_status advertised in extraActions and belt.actions
        bool found_cycle = false, found_wg = false;
        for (const auto& ea : pj.get("extraActions").as_arr()) {
            if (ea.get("id").as_str() == "cycle_mode" && ea.get("label").as_str() == "Mode") found_cycle = true;
            if (ea.get("id").as_str() == "warpgrid_status" && ea.get("label").as_str() == "WarpGrid") found_wg = true;
        }
        CHECK(found_cycle);
        CHECK(found_wg);

        bool belt_cycle = false, belt_wg = false;
        for (const auto& ba : snap.get("belt").get("actions").as_arr()) {
            if (ba.get("id").as_str() == "cycle_mode" && ba.get("label").as_str() == "Mode") belt_cycle = true;
            if (ba.get("id").as_str() == "warpgrid_status" && ba.get("label").as_str() == "WarpGrid") belt_wg = true;
        }
        CHECK(belt_cycle);
        CHECK(belt_wg);
    }

    // 1c. POST /session/v1/pane/:id/send -> invokes on_remote_send
    {
        auto r = unix_request(sock, "POST", "/session/v1/pane/" + pid + "/send", v1,
                              R"({"text":"check build status","requestId":"w7-send-1","turnId":")" + initial_turn_id + R"("})");
        CHECK(r.ok && r.status == 200);
        std::lock_guard<std::mutex> lk(hook_mu);
        CHECK(sent_pane == pid);
        CHECK(sent_text == "check build status");
    }

    // 1d. POST /session/v1/pane/:id/answer (WIRE.md v1 object shape) -> invokes on_remote_answer AND unblocks waiting approval CV!
    {
        std::string ask_id = mgr.open_pane_ask(
            pid, "permission", "Approve run_command", "rm temp.log",
            {"Permitir 1x", "Permitir na sessao", "Negar"});
        CHECK(!ask_id.empty());

        std::atomic<bool> waiter_unblocked{false};
        std::thread waiter([&]() {
            std::unique_lock<std::mutex> lk(cv_mu);
            bool ok = cv.wait_for(lk, std::chrono::seconds(3), [&]() { return cv_resolved; });
            if (ok && cv_answer == "Permitir 1x") {
                waiter_unblocked.store(true, std::memory_order_release);
            }
        });

        std::string body = std::string(R"({"askId":")") + ask_id +
                           R"(","revision":1,"answer":{"optionId":"allow"},"requestId":"w7-ans-1"})";
        auto r = unix_request(sock, "POST", "/session/v1/pane/" + pid + "/answer", v1, body);
        CHECK(r.ok && r.status == 200);
        wh::Json jans;
        CHECK(wh::Json::try_parse(r.body, jans) && jans.get("result").as_str() == "taken");
        waiter.join();
        CHECK(waiter_unblocked.load());
        CHECK(cv_ask_id == ask_id);
    }

    // 1e. POST /session/v1/pane/:id/abort -> invokes on_remote_abort!
    {
        auto rsnap = unix_request(sock, "GET", "/session/v1/snapshot", v1);
        wh::Json snap;
        CHECK(wh::Json::try_parse(rsnap.body, snap));
        std::string cur_turn = snap.get("panes").as_arr()[0].get("turnId").as_str();

        auto r = unix_request(sock, "POST", "/session/v1/pane/" + pid + "/abort", v1,
                              R"({"requestId":"w7-abort-1","turnId":")" + cur_turn + R"("})");
        CHECK(r.ok && r.status == 200);
        std::lock_guard<std::mutex> lk(hook_mu);
        CHECK(abort_count == 1);
        CHECK(abort_pane == pid);
    }

    // 1f. POST /session/v1/pane/:id/action (cycle_mode & warpgrid_status) -> invokes on_remote_action & appends note!
    {
        auto r1 = unix_request(sock, "POST", "/session/v1/pane/" + pid + "/action", v1,
                               R"({"actionId":"cycle_mode","requestId":"w7-act-1"})");
        CHECK(r1.ok && r1.status == 200);
        wh::Json j1;
        CHECK(wh::Json::try_parse(r1.body, j1));
        CHECK(j1.get("note").as_str() == "Mode -> AUTO");

        auto r2 = unix_request(sock, "POST", "/session/v1/pane/" + pid + "/action", v1,
                               R"({"actionId":"warpgrid_status","requestId":"w7-act-2"})");
        CHECK(r2.ok && r2.status == 200);
        wh::Json j2;
        CHECK(wh::Json::try_parse(r2.body, j2));
        CHECK(j2.get("note").as_str().find("74.5 tok/s") != std::string::npos);
        CHECK(j2.get("note").as_str().find("http://127.0.0.1:38471/dashboard") != std::string::npos);

        // Verify notes were appended into pane events!
        auto rev = unix_request(sock, "GET",
                                "/session/v1/pane/" + pid + "/events?after=0&epoch=" + srv.epoch(), v1);
        CHECK(rev.ok && rev.status == 200);
        CHECK(rev.body.find("Mode -> AUTO") != std::string::npos);
        CHECK(rev.body.find("http://127.0.0.1:38471/dashboard") != std::string::npos);

        std::lock_guard<std::mutex> lk(hook_mu);
        CHECK(action_ids_called.size() == 2u);
        CHECK(action_ids_called[0] == "cycle_mode");
        CHECK(action_ids_called[1] == "warpgrid_status");
    }

    srv.stop();
}

// ============================================================================
// 1b. A phone `!` prompt for a pane that is not on screen runs in THAT pane's folder
// ============================================================================
void test_remote_bang_uses_addressed_pane() {
    std::cout << "[TEST 1b] Remote ! command runs in the addressed pane's workspace...\n";
    ScopedTempDir td("remote_pane");
    const auto wa = td.path / "a";
    const auto wb = td.path / "b";
    std::filesystem::create_directories(wa / "sub");
    std::filesystem::create_directories(wb / "sub");
    write_file_str(wa / "same.txt", "active pane\n");
    write_file_str(wb / "same.txt", "addressed pane\n");
    const std::string sock = (td.path / "pane.sock").string();

    wh::HarnessConfig cfg;
    cfg.provider           = "mock";
    cfg.endpoint           = "http://127.0.0.1:38471";
    cfg.workspace_dir      = wa.string();
    cfg.execution_mode     = wh::AgentExecutionMode::Auto;
    cfg.collie_enabled     = true;
    cfg.collie_socket_path = sock;
    wh::cli::CliOptions opts;
    opts.mock_mode           = true;
    opts.workspace           = wa.string();
    opts.endpoint            = cfg.endpoint;
    opts.collie_force_enable = true;
    opts.collie_socket       = sock;
    wh::ProfileManager pm(cfg);
    wh::DiscoveryResult disc;
    disc.summary     = "mock-ready";
    disc.ready_count = 1;
    std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"a", wa.string(), "", true}, {"b", wb.string(), "", false}};
    wh::tui::TuiApp app;
    wh::cli::LiveTuiRuntime rt(app, opts, cfg, pm, disc, spaces);
    CHECK(rt.is_collie_running());

    const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};
    auto rs = unix_request(sock, "GET", "/session/v1/snapshot", v1);
    wh::Json snap;
    CHECK(wh::Json::try_parse(rs.body, snap));
    const auto& panes = snap.get("panes").as_arr();
    std::string other_pid, other_turn;
    for (const auto& p : panes) {
        if (p.get("id").as_str() != rt.active_pane_id()) {
            other_pid  = p.get("id").as_str();
            other_turn = p.get("turnId").as_str();
        }
    }
    CHECK(!other_pid.empty());
    if (other_pid.empty()) return;

    auto send = [&](const std::string& text, const std::string& id) {
        auto r = unix_request(sock, "POST", "/session/v1/pane/" + other_pid + "/send", v1,
                              R"({"text":")" + text + R"(","requestId":")" + id + R"(","turnId":")" + other_turn + R"("})");
        CHECK(r.ok && r.status == 200);
        app.on_poll_tick(app.state());
    };
    send("!cd sub", "pane-cd");
    CHECK(app.state().workspace_dir == wa.string());

    auto refresh_turn = [&]() {
        auto rs2 = unix_request(sock, "GET", "/session/v1/snapshot", v1);
        wh::Json snap2;
        CHECK(wh::Json::try_parse(rs2.body, snap2));
        other_turn.clear();
        for (const auto& p : snap2.get("panes").as_arr()) {
            if (p.get("id").as_str() == other_pid) other_turn = p.get("turnId").as_str();
        }
        CHECK(!other_turn.empty());
    };
    refresh_turn();
    send("!rm same.txt", "pane-rm");
    const bool asked = wait_until([&]() {
        app.on_poll_tick(app.state());
        return app.state().approval.visible;
    });
    CHECK(asked);
    if (asked) {
        CHECK(app.state().approval.reason.find(wb.string()) != std::string::npos);
        app.on_resolve_approval(1);
    }
    CHECK(wait_until([&]() {
        app.on_poll_tick(app.state());
        return !rt.is_turn_running() && !app.state().approval.visible;
    }));
    CHECK(std::filesystem::exists(wa / "same.txt"));
    CHECK(!std::filesystem::exists(wb / "same.txt"));

    // A terminal receives raw shell text (no !). Even AUTO must wait for approval.
    app.on_new_pane_with_kind("", "terminal");
    other_pid = rt.active_pane_id();
    refresh_turn();
    app.state().input_buffer = "draft";
    send("env rm same.txt", "terminal-deny");
    const bool terminal_asked = wait_until([&]() {
        app.on_poll_tick(app.state());
        return app.state().approval.visible;
    });
    CHECK(terminal_asked);
    CHECK(app.state().input_buffer == "draft");
    CHECK(std::filesystem::exists(wa / "same.txt"));
    if (terminal_asked) {
        CHECK(app.state().approval.target == "env rm same.txt");
        app.on_resolve_approval(0);
        CHECK(wait_until([&]() {
            app.on_poll_tick(app.state());
            return !rt.is_turn_running() && !app.state().approval.visible;
        }));
        CHECK(std::filesystem::exists(wa / "same.txt"));
    }
    app.on_change_execution_mode(static_cast<int>(wh::AgentExecutionMode::Manual));
    refresh_turn();
    send("cd sub", "terminal-allow");
    CHECK(wait_until([&]() {
        app.on_poll_tick(app.state());
        return app.state().approval.visible;
    }));
    CHECK(app.state().workspace_dir == wa.string());
    app.on_resolve_approval(1);
    CHECK(wait_until([&]() {
        app.on_poll_tick(app.state());
        return !rt.is_turn_running() && app.state().workspace_dir == (wa / "sub").string();
    }));
}

// ============================================================================
// 2. Full LiveTuiRuntime End-to-End with Collie Socket, Mobile Approvals,
//    Mobile Abort, /dash Commands, and Live-Socket Safety Guard
// ============================================================================
void test_live_tui_runtime_collie_e2e() {
    std::cout << "[TEST 2] LiveTuiRuntime E2E: Collie socket, /dash, mobile approvals, abort & live-socket guard...\n";
    ScopedTempDir td("live_e2e");
    const auto ws = td.path / "ws";
    std::filesystem::create_directories(ws);
    const auto victim1 = ws / "mobile_approve_del.txt";
    const auto victim2 = ws / "mobile_abort_keep.txt";
    const auto victim3 = ws / "desktop_deny_keep.txt";
    write_file_str(victim1, "delete via phone approval\n");
    write_file_str(victim2, "keep via phone abort\n");
    write_file_str(victim3, "keep via desktop deny\n");

    const std::string sock = (td.path / "live_collie.sock").string();

    wh::HarnessConfig cfg;
    cfg.provider           = "mock";
    cfg.endpoint           = "http://127.0.0.1:38471";
    cfg.workspace_dir      = ws.string();
    cfg.execution_mode     = wh::AgentExecutionMode::Manual;
    cfg.collie_enabled     = true;
    cfg.collie_socket_path = sock;

    wh::cli::CliOptions opts;
    opts.mock_mode           = true;
    opts.workspace           = ws.string();
    opts.endpoint            = "http://127.0.0.1:38471";
    opts.collie_force_enable = true;
    opts.collie_socket       = sock;

    wh::ProfileManager pm(cfg);
    wh::DiscoveryResult disc;
    disc.summary     = "mock-ready";
    disc.ready_count = 1;
    std::vector<wh::cli::SpaceLaunchSpec> spaces = {{"ws", ws.string(), "", true}};

    wh::tui::TuiApp app;
    wh::cli::LiveTuiRuntime rt(app, opts, cfg, pm, disc, spaces);

    CHECK(rt.is_collie_running());
    CHECK(rt.collie_bound_address() == sock);
    const std::string pid = rt.active_pane_id();
    CHECK(!pid.empty());

    const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};

    // 2a. Verify snapshot exposes live dashboard_url, approval_mode, cwd, and Cockpit renders Dash URL
    {
        auto r = unix_request(sock, "GET", "/session/v1/snapshot", v1);
        CHECK(r.ok && r.status == 200);
        wh::Json snap;
        CHECK(wh::Json::try_parse(r.body, snap));
        const auto& meta = snap.get("panes").as_arr()[0].get("meta");
        CHECK(meta.get("dashboard_url").as_str() == "http://127.0.0.1:38471/dashboard");
        CHECK(meta.get("approval_mode").as_str() == "MANUAL");
        CHECK(!meta.get("cwd").as_str().empty());

        std::string plain = app.render_plain_snapshot(140, 36);
        CHECK(plain.find("127.0.0.1:38471/dashboard") != std::string::npos);
        CHECK(plain.find("Collie") != std::string::npos);
    }

    // 2b. /dash, /dash tui, /dash gui slash commands
    {
        app.on_submit_prompt("/dash");
        std::string d0 = last_assistant_text(app.state());
        CHECK(d0.find("http://127.0.0.1:38471/dashboard") != std::string::npos);
        CHECK(d0.find("ssh -L 38471:127.0.0.1:38471") != std::string::npos);
        CHECK(d0.find("Collie:") != std::string::npos);

        app.on_submit_prompt("/dash tui");
        std::string dt = last_assistant_text(app.state());
        CHECK(dt.find("MAKO / WARPGRID LIVE DASHBOARD") != std::string::npos);
        CHECK(dt.find("http://127.0.0.1:38471/dashboard") != std::string::npos);

        // /dash gui gracefully reports fallback when headless or missing mako-dash
        const char* old_disp = std::getenv("DISPLAY");
        const char* old_wayl = std::getenv("WAYLAND_DISPLAY");
        std::string saved_disp = old_disp ? old_disp : "";
        std::string saved_wayl = old_wayl ? old_wayl : "";
        ::unsetenv("DISPLAY");
        ::unsetenv("WAYLAND_DISPLAY");
        app.on_submit_prompt("/dash gui");
        std::string dg = last_assistant_text(app.state());
        CHECK(dg.find("[dash gui]") != std::string::npos);
        CHECK(dg.find("http://127.0.0.1:38471/dashboard") != std::string::npos);
        if (old_disp) ::setenv("DISPLAY", saved_disp.c_str(), 1);
        if (old_wayl) ::setenv("WAYLAND_DISPLAY", saved_wayl.c_str(), 1);
    }

    // 2c. Remote cycle_mode & warpgrid_status actions via Collie
    // H7: Remote cycle_mode clamps to PLAN <-> MANUAL (never escalates to AUTO without --auto-approve)
    {
        auto r1 = unix_request(sock, "POST", "/session/v1/pane/" + pid + "/action", v1,
                               R"({"actionId":"cycle_mode","requestId":"e2e-act-1"})");
        CHECK(r1.ok && r1.status == 200);
        CHECK(r1.body.find("PLAN") != std::string::npos);
        app.on_poll_tick(app.state());
        CHECK(app.state().execution_mode == 0);

        // Second cycle_mode returns to MANUAL (still never escalates to AUTO!)
        auto r1b = unix_request(sock, "POST", "/session/v1/pane/" + pid + "/action", v1,
                                R"({"actionId":"cycle_mode","requestId":"e2e-act-1b"})");
        CHECK(r1b.ok && r1b.status == 200);
        CHECK(r1b.body.find("MANUAL") != std::string::npos);
        app.on_poll_tick(app.state());
        CHECK(app.state().execution_mode == 1);

        auto r2 = unix_request(sock, "POST", "/session/v1/pane/" + pid + "/action", v1,
                               R"({"actionId":"warpgrid_status","requestId":"e2e-act-2"})");
        CHECK(r2.ok && r2.status == 200);
        CHECK(r2.body.find("http://127.0.0.1:38471/dashboard") != std::string::npos);
    }

    // 2d. Mobile Approval Round-Trip: !rm victim1 -> opens ApprovalModal & Collie Ask -> phone approves -> deletes file & dismisses modal!
    {
        app.on_submit_prompt("!rm mobile_approve_del.txt");
        CHECK(wait_until([&]() {
            app.on_poll_tick(app.state());
            return app.state().approval.visible;
        }));
        CHECK(std::filesystem::exists(victim1));

        // Fetch open Ask from Collie snapshot (WIRE.md v1 pane.openAsks!)
        auto rs = unix_request(sock, "GET", "/session/v1/snapshot", v1);
        CHECK(rs.ok && rs.status == 200);
        wh::Json snap;
        CHECK(wh::Json::try_parse(rs.body, snap));
        const auto& open_asks = snap.get("panes").as_arr()[0].get("openAsks").as_arr();
        CHECK(open_asks.size() == 1u);
        std::string ask_id = open_asks[0].get("id").as_str();
        CHECK(!ask_id.empty());
        CHECK(open_asks[0].get("kind").as_str() == "permission");
        CHECK(open_asks[0].get("revision").as_int() == 1);
        CHECK(open_asks[0].get("options").as_arr().size() == 3u);

        // Phone answers with WIRE.md v1 object shape { optionId: "allow" }
        std::string abody = std::string(R"({"askId":")") + ask_id +
                            R"(","revision":1,"answer":{"optionId":"allow"},"requestId":"e2e-approve-1"})";
        auto ra = unix_request(sock, "POST", "/session/v1/pane/" + pid + "/answer", v1, abody);
        CHECK(ra.ok && ra.status == 200);
        wh::Json ja;
        CHECK(wh::Json::try_parse(ra.body, ja) && ja.get("result").as_str() == "taken");

        CHECK(wait_until([&]() {
            app.on_poll_tick(app.state());
            return !rt.is_turn_running() && !app.state().approval.visible;
        }));
        CHECK(!std::filesystem::exists(victim1));
    }

    // 2e. Mobile Abort: !rm victim2 -> opens approval -> phone sends POST /abort -> preserves victim2 & dismisses modal!
    {
        app.on_submit_prompt("!rm mobile_abort_keep.txt");
        CHECK(wait_until([&]() {
            app.on_poll_tick(app.state());
            return app.state().approval.visible;
        }));

        auto rs = unix_request(sock, "GET", "/session/v1/snapshot", v1);
        wh::Json snap;
        CHECK(wh::Json::try_parse(rs.body, snap));
        std::string cur_ask = snap.get("panes").as_arr()[0].get("openAsks").as_arr()[0].get("id").as_str();

        auto rab = unix_request(sock, "POST", "/session/v1/pane/" + pid + "/abort", v1,
                                R"({"requestId":"e2e-abort-1","askId":")" + cur_ask + R"("})");
        CHECK(rab.ok && rab.status == 200);

        CHECK(wait_until([&]() {
            app.on_poll_tick(app.state());
            return !rt.is_turn_running() && !app.state().approval.visible;
        }));
        CHECK(std::filesystem::exists(victim2));
    }

    // 2f. Desktop resolution clears Collie open Ask
    {
        app.on_submit_prompt("!rm desktop_deny_keep.txt");
        CHECK(wait_until([&]() {
            app.on_poll_tick(app.state());
            return app.state().approval.visible;
        }));

        // Confirm Ask is open on Collie
        auto rs1 = unix_request(sock, "GET", "/session/v1/snapshot", v1);
        wh::Json snap1;
        CHECK(wh::Json::try_parse(rs1.body, snap1));
        CHECK(snap1.get("panes").as_arr()[0].get("openAsks").as_arr().size() == 1u);

        // Deny on desktop
        app.on_resolve_approval(0);
        CHECK(wait_until([&]() {
            app.on_poll_tick(app.state());
            return !rt.is_turn_running() && !app.state().approval.visible;
        }));
        CHECK(std::filesystem::exists(victim3));

        // Confirm Ask is now cleared on Collie!
        auto rs2 = unix_request(sock, "GET", "/session/v1/snapshot", v1);
        wh::Json snap2;
        CHECK(wh::Json::try_parse(rs2.body, snap2));
        CHECK(snap2.get("panes").as_arr()[0].get("openAsks").as_arr().empty());
    }

    // 2f2. A `!` prompt sent from the phone goes through the shell classifier, never to the LLM:
    //      destructive -> approval even in AUTO, read-only -> runs at once, !cd -> changes directory.
    {
        auto phone_send = [&](const std::string& text, const std::string& req_id) {
            auto rs = unix_request(sock, "GET", "/session/v1/snapshot", v1);
            wh::Json snap;
            CHECK(wh::Json::try_parse(rs.body, snap));
            const std::string turn = snap.get("panes").as_arr()[0].get("turnId").as_str();
            auto r = unix_request(sock, "POST", "/session/v1/pane/" + pid + "/send", v1,
                                  R"({"text":")" + text + R"(","requestId":")" + req_id +
                                      R"(","turnId":")" + turn + R"("})");
            CHECK(r.ok && r.status == 200);
            app.on_poll_tick(app.state());
        };
        const int saved_mode = app.state().execution_mode;
        app.on_change_execution_mode(static_cast<int>(wh::AgentExecutionMode::Auto));
        app.state().input_buffer = "rascunho local";

        for (const char* cmd : {"!rm desktop_deny_keep.txt", "!env rm desktop_deny_keep.txt"}) {
            phone_send(cmd, std::string("e2e-bang-") + cmd[1]);
            CHECK(app.state().input_buffer == "rascunho local");
            const bool asked = wait_until([&]() {
                app.on_poll_tick(app.state());
                return app.state().approval.visible;
            });
            CHECK(asked);
            CHECK(std::filesystem::exists(victim3));
            if (asked) app.on_resolve_approval(0);
            CHECK(wait_until([&]() {
                app.on_poll_tick(app.state());
                return !rt.is_turn_running() && !app.state().approval.visible;
            }));
            CHECK(std::filesystem::exists(victim3));
        }

        phone_send("!ls desktop_deny_keep.txt", "e2e-bang-ls");
        CHECK(last_assistant_text(app.state()).find("0 tokens LLM") != std::string::npos);

        std::filesystem::create_directories(ws / "sub");
        phone_send("!cd sub", "e2e-bang-cd");
        CHECK(app.state().workspace_dir == (ws / "sub").string());
        phone_send("!cd ..", "e2e-bang-cd-back");
        CHECK(app.state().workspace_dir == ws.string());

        app.state().input_buffer.clear();
        app.on_change_execution_mode(saved_mode);
    }

    // 2g. Mobile Send drives LiveTuiRuntime without blocking
    {
        auto rs = unix_request(sock, "GET", "/session/v1/snapshot", v1);
        wh::Json snap;
        CHECK(wh::Json::try_parse(rs.body, snap));
        std::string cur_turn = snap.get("panes").as_arr()[0].get("turnId").as_str();

        auto rsnd = unix_request(sock, "POST", "/session/v1/pane/" + pid + "/send", v1,
                                 R"({"text":"/mode plan","requestId":"e2e-send-1","turnId":")" + cur_turn + R"("})");
        CHECK(rsnd.ok && rsnd.status == 200);
        app.on_poll_tick(app.state());
        CHECK(app.state().execution_mode == 0);
    }

    // 2h. Live-socket guard: second LiveTuiRuntime pointing to SAME live socket does NOT clobber first!
    {
        wh::tui::TuiApp app2;
        wh::cli::LiveTuiRuntime rt2(app2, opts, cfg, pm, disc, spaces);
        CHECK(!rt2.is_collie_running()); // gracefully skipped without clobbering!
        // First server must still answer GET /hello!
        auto rh = unix_request(sock, "GET", "/session/v1/hello");
        CHECK(rh.ok && rh.status == 200);
    }

    // 2i. --no-collie forces Collie disabled even when cfg.collie_enabled is true
    {
        wh::cli::CliOptions opts_off = opts;
        opts_off.collie_force_enable  = false;
        opts_off.collie_force_disable = true;
        wh::HarnessConfig cfg_off     = cfg;
        cfg_off.collie_socket_path    = (td.path / "should_not_exist.sock").string();
        wh::tui::TuiApp app3;
        wh::cli::LiveTuiRuntime rt3(app3, opts_off, cfg_off, pm, disc, spaces);
        CHECK(!rt3.is_collie_running());
        CHECK(!std::filesystem::exists(cfg_off.collie_socket_path));
    }
}

} // namespace

int main() {
    test_adapter_hooks_metadata_and_cv_approval();
    test_remote_bang_uses_addressed_pane();
    test_live_tui_runtime_collie_e2e();
    std::printf("[W7 Collie Integration] %d/%d checks passed, %d failed\n",
                g_passed, g_passed + g_failed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
