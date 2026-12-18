// End-to-end integration test combining:
//   - B1 (Tokenizer/Cockpit/Guardian) + W2 (AgentCenter metrics, MachineHealth, C23 tool loop)
//   - B2 (Ledger/Compactor) + B3 (Providers/Hooks/Tools)
//   - W1 (Multi-Project SpaceManager) + W3 (Native Collie durable-wire v1 AF_UNIX server)
//   - B4 + W4 (Visual Studio + Herdr Spaces Customizable TUI with LeftBottom default Cockpit)

#include "harness/agent_loop.hpp"
#include "harness/collie_bridge.hpp"
#include "harness/collie_spaces_adapter.hpp"
#include "harness/spaces.hpp"
#include "tui/app.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond) do { \
    if (cond) { ++g_pass; } \
    else { ++g_fail; std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

static std::string unix_http_request(const std::string& sock_path, const std::string& raw_req) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return "";
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return "";
    }
    size_t sent = 0;
    while (sent < raw_req.size()) {
        ssize_t n = ::write(fd, raw_req.data() + sent, raw_req.size() - sent);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
    std::string resp;
    char buf[4096];
    for (;;) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        resp.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return resp;
}

static std::string extract_header(const std::string& http, const std::string& name) {
    auto pos = http.find(name + ": ");
    if (pos == std::string::npos) return "";
    pos += name.size() + 2;
    auto end = http.find("\r\n", pos);
    return end == std::string::npos ? "" : http.substr(pos, end - pos);
}

int main() {
    namespace fs = std::filesystem;
    const fs::path ws = fs::temp_directory_path() / "wh_e2e_workspace";
    std::error_code ec;
    fs::remove_all(ws, ec);
    fs::create_directories(ws / "src", ec);

    // Initialize a real git repo in ws so checkpoints & git state work end-to-end.
    {
        std::ofstream f(ws / "src/math.cpp");
        f << "int add(int a, int b) {\n    return a - b;\n}\n";
    }
    int rc = std::system(("git -C " + ws.string() + " init -q && "
                          "git -C " + ws.string() + " config user.email t@t.local && "
                          "git -C " + ws.string() + " config user.name T && "
                          "git -C " + ws.string() + " add -A && "
                          "git -C " + ws.string() + " commit -q -m init").c_str());
    CHECK(rc == 0);

    wh::HarnessConfig cfg;
    cfg.provider = "mock";
    cfg.workspace_dir = ws.string();
    cfg.model_name = "Qwen3-8B-Q4_K_M";
    cfg.ctx_hard_limit = 8192;
    cfg.ctx_effective_limit = 1200; // tight SLM effective ctx to exercise N0 + N2 auto-handoff!
    cfg.prune_threshold_tokens = 200;
    cfg.prune_keep_recent_turns = 1;
    cfg.auto_handoff_effective_pct = 75.0f;
    cfg.safety_mode = wh::SafetyMode::AutoWorktree;

    auto mock = std::make_shared<wh::MockProvider>();
    mock->set_status_json(R"({"backend":"vulkan","model":"DeepSeek-R1-8B","kv_cache":{"blocks_used":12,"blocks_total":128},"latency":{"decode_tok_per_sec":36.0},"ssd_cache_enabled":true})");
    mock->set_default_smol("Concise smol summary: fixed add() bug in src/math.cpp and verified diff.");

    // Turn 1: model calls edit_file (preview diff) then gives final answer.
    {
        wh::MockProvider::ScriptedResponse r1;
        wh::ToolCall tc;
        tc.id = "call_1";
        tc.name = "edit_file";
        tc.arguments_json = R"({"path":"src/math.cpp","target":"return a - b;","replacement":"return a + b;"})";
        r1.tool_calls.push_back(tc);
        r1.usage = {320, 256, 30, 36.0f, 450.0f};
        mock->enqueue(std::move(r1));

        wh::MockProvider::ScriptedResponse r2;
        r2.content = "Proposed fix in src/math.cpp (+1 -1). Ready for hunk approval.";
        r2.usage = {400, 320, 20, 36.0f, 450.0f};
        mock->enqueue(std::move(r2));
    }

    wh::AgentEngine eng(cfg, mock);
    // On-demand AgentCenter check: machine health is NOT sampled while AgentCenter Mini is closed!
    CHECK(!eng.cockpit().snapshot().machine.available);
    eng.poll_warpgrid_status(true); // simulate user clicking right ◂ arrow to open AgentCenter Mini
    auto ck0 = eng.create_checkpoint("pre-fix");
    CHECK(ck0.id == 1 && !ck0.tree_sha.empty());

    bool saw_diff = false;
    wh::AgentEngine::TurnCallbacks cb;
    cb.on_pending_diff = [&](const wh::FileDiff& d) { saw_diff = (d.path == "src/math.cpp" && d.added == 1 && d.removed == 1); };

    auto t1 = eng.run_turn("Fix the bug in src/math.cpp", cb, 4, true);
    CHECK(t1.ok);
    CHECK(t1.tool_calls_executed == 1);
    CHECK(saw_diff);
    CHECK(eng.pending_diffs().size() == 1);
    CHECK(t1.cockpit.warpgrid_connected);
    CHECK(t1.cockpit.decode_tok_s > 35.0f);
    CHECK(t1.cockpit.prefix_mutations == 0);
    CHECK(t1.cockpit.frozen_prefix_tokens > 0 && t1.cockpit.frozen_prefix_tokens % 64 == 0);
    CHECK(t1.cockpit.weighted_burn > 0);
    CHECK(t1.cockpit.spend_30m_weighted > 0);
    CHECK(t1.cockpit.machine.available); // Linux /proc sampled automatically

    // Accept hunk via TUI workflow, apply diff, verify file changed, then restore checkpoint!
    auto diff = eng.pending_diffs().front();
    diff.hunks[0].decision = wh::HunkDecision::Accepted;
    std::string merged = wh::apply_accepted_hunks(diff);
    CHECK(merged.find("return a + b;") != std::string::npos);
    {
        std::ofstream f(ws / "src/math.cpp");
        f << merged;
    }
    CHECK(eng.restore_checkpoint(ck0.id));
    {
        std::ifstream f(ws / "src/math.cpp");
        std::string restored((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        CHECK(restored.find("return a - b;") != std::string::npos);
    }

    // Turn 2 + 3: push context past 75% of effective_ctx (1200) -> verify automatic N2 silent handoff!
    std::string big_text;
    for (int i = 0; i < 600; ++i) big_text += "diagnostic_token_" + std::to_string(i) + " ";
    {
        wh::MockProvider::ScriptedResponse r3;
        r3.content = "Analyzed large log.";
        r3.usage = {1050, 256, 20, 36.0f, 400.0f};
        mock->enqueue(std::move(r3));

        wh::MockProvider::ScriptedResponse r4;
        r4.content = "Continued cleanly after automatic silent handoff.";
        r4.usage = {420, 256, 20, 36.0f, 400.0f};
        mock->enqueue(std::move(r4));
    }
    auto t2 = eng.run_turn("Analyze this: " + big_text);
    CHECK(t2.ok);
    auto t3 = eng.run_turn("Continue next step");
    CHECK(t3.ok);
    CHECK(t3.handoff_triggered);
    CHECK(t3.cockpit.handoff_count >= 1);
    CHECK(t3.cockpit.prefix_mutations == 0);

    // Multi-Project SpaceManager + Live Native Collie durable-wire v1 Unix Socket E2E
    wh::SpaceManager mgr;
    std::string sp1 = mgr.add_space("wh_e2e", ws.string(), eng.ledger().capture_git_state().branch, true);
    std::string p1  = mgr.add_pane(sp1, "p1-main", "warpgrid", "DeepSeek-R1-8B", "main");
    std::string sp2 = mgr.add_space("warpgrid", "/tmp/warpgrid", "feat/vulkan", false);
    std::string p2  = mgr.add_pane(sp2, "p1-vk", "warpgrid", "Qwen3-8B", "feat/vulkan");
    CHECK(!p1.empty() && !p2.empty());
    mgr.update_pane_cockpit(p1, t3.cockpit);
    mgr.append_pane_event(p1, "reply", "Handoff completed cleanly");

    const fs::path sock_dir = fs::temp_directory_path() / "wh_e2e_collie_dir";
    fs::remove_all(sock_dir, ec);
    const std::string sock_path = (sock_dir / "collie.sock").string();

    int remote_sends = 0;
    wh::CollieSpaceHooks chooks;
    chooks.on_remote_send = [&](const std::string& pid, const std::string& txt) {
        if (pid == p1 && txt == "ping from mobile") ++remote_sends;
    };

    wh::CollieDurableServer collie;
    std::string cerr;
    CHECK(collie.start_unix(sock_path, wh::make_collie_space_adapter(mgr, "warp-harness", chooks), cerr));
    collie.set_ready(true);

    // 1. GET /session/v1/hello
    std::string hello = unix_http_request(
        sock_path, "GET /session/v1/hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    CHECK(hello.find("200 OK") != std::string::npos);
    CHECK(hello.find("\"collie-durable\"") != std::string::npos);
    CHECK(hello.find("\"ready\":true") != std::string::npos);

    // 2. GET /session/v1/snapshot + ETag + 304 Not Modified
    std::string snap1 = unix_http_request(
        sock_path, "GET /session/v1/snapshot HTTP/1.1\r\nHost: localhost\r\nX-Collie-Session: 1\r\nConnection: close\r\n\r\n");
    CHECK(snap1.find("200 OK") != std::string::npos);
    CHECK(snap1.find("\"wh_e2e\"") != std::string::npos);
    CHECK(snap1.find("\"warpgrid\"") != std::string::npos);
    std::string etag = extract_header(snap1, "ETag");
    CHECK(!etag.empty());

    std::string snap304 = unix_http_request(
        sock_path, "GET /session/v1/snapshot HTTP/1.1\r\nHost: localhost\r\nX-Collie-Session: 1\r\nIf-None-Match: " +
                       etag + "\r\nConnection: close\r\n\r\n");
    CHECK(snap304.find("304 Not Modified") != std::string::npos);

    // 3. POST /session/v1/pane/<p1>/send with idempotent requestId replay
    std::string body = R"({"text":"ping from mobile","requestId":"req-e2e-42"})";
    std::string send_req = "POST /session/v1/pane/" + p1 +
                           "/send HTTP/1.1\r\nHost: localhost\r\nX-Collie-Session: 1\r\n"
                           "Content-Type: application/json\r\nContent-Length: " +
                           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    std::string sresp1 = unix_http_request(sock_path, send_req);
    std::string sresp2 = unix_http_request(sock_path, send_req);
    CHECK(sresp1.find("200 OK") != std::string::npos);
    CHECK(sresp2.find("200 OK") != std::string::npos);
    CHECK(remote_sends == 1); // idempotent replay MUST NOT duplicate execution!
    CHECK(collie.is_phone_active());

    // Render live AgentEngine + Spaces + Collie state inside Visual Studio TUI v2 (LeftBottom default & Right dock).
    eng.cockpit().set_collie_status(collie.running(), collie.is_phone_active(), sock_path);
    wh::tui::TuiApp tui;
    tui.state().repo_name = "wh_e2e";
    tui.state().branch = eng.ledger().capture_git_state().branch;
    tui.state().model_label = "DeepSeek-R1-8B (Vulkan)";
    tui.state().cockpit = eng.cockpit().snapshot();
    tui.state().messages = eng.history();
    tui.state().checkpoints = eng.ledger().checkpoints();
    wh::tui::SpaceView sv1;
    sv1.id = sp1; sv1.name = "wh_e2e"; sv1.expanded = true;
    sv1.panes.push_back({p1, sp1, "p1-main", "E2E", "warpgrid", "DeepSeek-R1-8B", "main", wh::PaneState::Working, 0, 1200, 42.0f});
    wh::tui::SpaceView sv2;
    sv2.id = sp2; sv2.name = "warpgrid"; sv2.expanded = false;
    sv2.panes.push_back({p2, sp2, "p1-vk", "VK", "warpgrid", "Qwen3-8B", "feat/vulkan", wh::PaneState::Idle, 0, 0, 10.0f});
    tui.state().spaces = {sv1, sv2};
    tui.state().active_pane_id = p1;

    // Default LeftBottom dock
    std::string plain_lb = tui.render_plain_snapshot(120, 36);
    CHECK(plain_lb.find("PROJETOS") != std::string::npos);
    CHECK(plain_lb.find("wh_e2e") != std::string::npos);
    CHECK(plain_lb.find("COCKPIT") != std::string::npos);
    CHECK(plain_lb.find("Collie") != std::string::npos);

    // Dock Right
    tui.set_cockpit_dock(wh::CockpitDock::Right);
    std::string plain_r = tui.render_plain_snapshot(120, 36);
    CHECK(plain_r.find("COCKPIT") != std::string::npos);
    CHECK(plain_r.find("36.0") != std::string::npos);
    CHECK(plain_r.find("Handoffs:") != std::string::npos);

    collie.stop();
    fs::remove_all(sock_dir, ec);
    fs::remove_all(ws, ec);
    std::printf("[E2E] %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
