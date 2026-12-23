// Sprint P0 Group A verification suite:
//   1. Default preview_edits=false persists edit_file, edit_file_hashline, write_file atomically to disk
//   2. Unique-match validation in edit_file rejects ambiguous/duplicate targets & empty target cleanly
//   3. preview_edits=true stages without disk write; accept_diff / accept_all_diffs / apply_pending_diff /
//      ToolRegistry::apply_diff write after_content (NEVER before_content), enforce TOCTOU SHA-256,
//      and keep re-accepting an applied diff an idempotent no-op
//   4. Configurable >6 tool rounds (default 32) executes 10+ consecutive tool rounds cleanly and handles
//      max_tool_rounds cap without returning raw tool stdout as final assistant answer
//   5. Truncated tool-call JSON (both MockProvider and real OpenAICompatProvider loopback SSE with
//      finish_reason="length") returns explicit Role::Tool error to LLM so it recovers on next round,
//      and OpenAICompatProvider sends cfg.max_output_tokens directly (e.g. 8192, never capped at 2048)
//   6. Multi-round assistant output inserts '\n' separator between rounds without gluing sentences
//   7. Wave 1: turn-2 prefix stability, loop guard (no-op, same-shape greps, read-only rounds) and
//      graceful wrap-up without tools
//   8. Council wave A: one shell classifier, fail-closed AUTO without an approver, no invented cache
//      hits, and one trace span per LLM request

#include "harness/agent_loop.hpp"
#include "harness/hashline.hpp"
#include "harness/loop_guard.hpp"
#include "harness/provider.hpp"
#include "harness/shell_safety.hpp"
#include "harness/tools.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <set>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (cond) {                                                                         \
            ++g_passed;                                                                     \
        } else {                                                                            \
            ++g_failed;                                                                     \
            std::cerr << "FAIL [" << __FILE__ << ":" << __LINE__ << "] " #cond << "\n";     \
        }                                                                                   \
    } while (0)

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag) {
        static std::atomic<int> seq{0};
        path = std::filesystem::temp_directory_path() /
               ("mako_p0_disk_tools_" + tag + "_" + std::to_string(::getpid()) + "_" +
                std::to_string(seq.fetch_add(1)));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_exact(const std::filesystem::path& p, const std::string& s) {
    std::error_code ec;
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
}

std::string read_exact(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return "";
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

wh::HarnessConfig make_cfg(const std::filesystem::path& ws) {
    wh::HarnessConfig cfg;
    cfg.provider       = "mock";
    cfg.workspace_dir  = ws.string();
    cfg.harness_dir    = ".harness";
    cfg.safety_mode    = wh::SafetyMode::AutoWorktree;
    cfg.execution_mode = wh::AgentExecutionMode::Auto;
    return cfg;
}

// ============================================================================
// 1. Default preview_edits=false writes edit_file, edit_file_hashline, write_file to disk
// ============================================================================
void test_real_disk_persistence_defaults() {
    std::cout << "[TEST 1] Default preview_edits=false persists edit_file, edit_file_hashline, write_file to disk...\n";
    TempDir td("disk_persist");
    write_exact(td.path / "math.cpp", "int add(int a, int b) {\n    return a - b;\n}\n");
    write_exact(td.path / "hl.txt", "alpha\nbeta\ngamma\n");

    const std::string line2_ref = "2#" + wh::compute_line_hash("beta");

    auto mock = std::make_shared<wh::MockProvider>();
    mock->enqueue_tool_calls({
        {"tc_edit", "edit_file",
         R"({"path":"math.cpp","target":"return a - b;","replacement":"return a + b;"})"},
        {"tc_hl", "edit_file_hashline",
         std::string(R"({"path":"hl.txt","edits":[{"op":"replace_range","start":")") +
             line2_ref + R"(","content":"BETA_UPDATED"}]})"},
        {"tc_write", "write_file",
         R"({"path":"nested/created.txt","content":"brand new file\nline 2\n"})"}
    });
    mock->enqueue_text("All three file changes written.");

    wh::AgentEngine eng(make_cfg(td.path), mock);
    // Call run_turn with DEFAULT arguments (must default to max_tool_rounds=32, preview_edits=false!)
    auto res = eng.run_turn("Apply all three edits");
    CHECK(res.ok);
    CHECK(res.tool_calls_executed == 3);

    // Read back exact bytes from disk via std::ifstream
    CHECK(read_exact(td.path / "math.cpp") == "int add(int a, int b) {\n    return a + b;\n}\n");
    CHECK(read_exact(td.path / "hl.txt") == "alpha\nBETA_UPDATED\ngamma\n");
    CHECK(std::filesystem::exists(td.path / "nested/created.txt"));
    CHECK(read_exact(td.path / "nested/created.txt") == "brand new file\nline 2\n");

    // Diffs are still recorded for inspection and already marked applied & accepted!
    CHECK(eng.pending_diffs().size() == 3u);
    CHECK(eng.diffs().size() == 3u);
    for (size_t i = 0; i < 3; ++i) {
        CHECK(eng.is_diff_applied(i));
        CHECK(eng.is_diff_accepted(i));
        for (const auto& h : eng.pending_diffs()[i].hunks) {
            CHECK(h.decision == wh::HunkDecision::Accepted);
        }
    }

    // Idempotency: overwriting math.cpp externally and calling accept_diff(0) MUST NOT clobber newer edit!
    write_exact(td.path / "math.cpp", "int add(int a, int b) {\n    return a + b + 1;\n}\n");
    std::string aerr;
    CHECK(eng.accept_diff(0, &aerr));
    CHECK(read_exact(td.path / "math.cpp") == "int add(int a, int b) {\n    return a + b + 1;\n}\n");
}

// ============================================================================
// 2. Unique-match validation in ToolRegistry::edit_file
// ============================================================================
void test_edit_file_unique_match_validation() {
    std::cout << "[TEST 2] edit_file rejects duplicate/ambiguous target and empty target without touching disk...\n";
    TempDir td("unique_match");
    const std::string orig =
        "int f1() {\n"
        "    return 0;\n"
        "}\n"
        "int f2() {\n"
        "    return 0;\n"
        "}\n"
        "int f3() {\n"
        "    return 0;\n"
        "}\n";
    write_exact(td.path / "dup.cpp", orig);

    wh::ToolRegistry reg(td.path.string());

    // Duplicate target -> MUST fail with "Ambiguous" and count=3, leaving disk untouched!
    auto dup_er = reg.edit_file("dup.cpp", "return 0;", "return 42;", /*preview_only=*/false);
    CHECK(!dup_er.ok);
    CHECK(!dup_er.applied);
    CHECK(dup_er.error.find("Ambiguous") != std::string::npos);
    CHECK(dup_er.error.find("3 occurrences") != std::string::npos);
    CHECK(read_exact(td.path / "dup.cpp") == orig);

    // Via ToolRegistry::execute -> non-zero exit_code + Ambiguous message + untouched file
    wh::ToolCall tc_dup;
    tc_dup.id = "tc_dup";
    tc_dup.name = "edit_file";
    tc_dup.arguments_json = R"({"path":"dup.cpp","target":"return 0;","replacement":"return 42;"})";
    auto tr_dup = reg.execute(tc_dup, nullptr, nullptr, /*preview_edits=*/false);
    CHECK(tr_dup.exit_code != 0);
    CHECK(tr_dup.output.find("Ambiguous") != std::string::npos);
    CHECK(read_exact(td.path / "dup.cpp") == orig);

    // Empty target -> rejected cleanly, disk untouched
    auto empty_er = reg.edit_file("dup.cpp", "", "something", /*preview_only=*/false);
    CHECK(!empty_er.ok);
    CHECK(!empty_er.applied);
    CHECK(read_exact(td.path / "dup.cpp") == orig);

    // Disambiguated target with surrounding lines -> succeeds and updates exact function!
    auto ok_er = reg.edit_file(
        "dup.cpp",
        "int f2() {\n    return 0;\n}",
        "int f2() {\n    return 42;\n}",
        /*preview_only=*/false);
    CHECK(ok_er.ok);
    CHECK(ok_er.applied);
    const std::string after = read_exact(td.path / "dup.cpp");
    CHECK(after.find("int f1() {\n    return 0;\n}") != std::string::npos);
    CHECK(after.find("int f2() {\n    return 42;\n}") != std::string::npos);
    CHECK(after.find("int f3() {\n    return 0;\n}") != std::string::npos);
}

// ============================================================================
// 3. preview_edits=true staging + accept_diff / accept_all_diffs / apply_pending_diff / reject_diff
// ============================================================================
void test_preview_and_diff_acceptance() {
    std::cout << "[TEST 3] preview_edits=true staging + accept_diff / accept_all_diffs / apply_pending_diff write after_content...\n";
    TempDir td("preview_accept");
    write_exact(td.path / "one.cpp", "int x = 1;\n");
    write_exact(td.path / "two.cpp", "int y = 10;\n");
    write_exact(td.path / "three.cpp", "int z = 100;\n");

    auto mock = std::make_shared<wh::MockProvider>();
    mock->enqueue_tool_calls({
        {"t1", "edit_file", R"({"path":"one.cpp","target":"int x = 1;","replacement":"int x = 2;"})"},
        {"t2", "edit_file", R"({"path":"two.cpp","target":"int y = 10;","replacement":"int y = 20;"})"},
        {"t3", "edit_file", R"({"path":"three.cpp","target":"int z = 100;","replacement":"int z = 200;"})"},
        {"t4", "write_file", R"({"path":"sub/new.txt","content":"staged new file\n"})"}
    });
    mock->enqueue_text("Preview staged.");

    wh::AgentEngine eng(make_cfg(td.path), mock);
    auto res = eng.run_turn("Stage edits", {}, 32, /*preview_edits=*/true);
    CHECK(res.ok);
    CHECK(eng.pending_diffs().size() == 4u);

    // Nothing touched on disk yet!
    CHECK(read_exact(td.path / "one.cpp") == "int x = 1;\n");
    CHECK(read_exact(td.path / "two.cpp") == "int y = 10;\n");
    CHECK(read_exact(td.path / "three.cpp") == "int z = 100;\n");
    CHECK(!std::filesystem::exists(td.path / "sub/new.txt"));
    CHECK(!eng.is_diff_applied(0));
    CHECK(!eng.is_diff_accepted(0));

    // Reject diff[2] (three.cpp) -> must stay untouched even when accept_all_diffs runs!
    std::string err;
    CHECK(eng.reject_diff(2, &err));
    CHECK(read_exact(td.path / "three.cpp") == "int z = 100;\n");

    // Accept diff[0] (one.cpp) via accept_diff -> MUST write after_content ("int x = 2;\n"), NOT before_content!
    CHECK(eng.accept_diff(0, &err));
    CHECK(eng.is_diff_applied(0));
    CHECK(eng.is_diff_accepted(0));
    CHECK(read_exact(td.path / "one.cpp") == "int x = 2;\n");

    // Re-accepting diff[0] after newer disk edit is an idempotent no-op!
    write_exact(td.path / "one.cpp", "int x = 99;\n");
    CHECK(eng.accept_diff(0, &err));
    CHECK(read_exact(td.path / "one.cpp") == "int x = 99;\n");

    // accept_all_diffs applies remaining non-rejected unapplied diffs (two.cpp + sub/new.txt) = 2!
    err.clear();
    size_t applied = eng.accept_all_diffs(&err);
    CHECK(applied == 2u);
    CHECK(err.empty());
    CHECK(read_exact(td.path / "two.cpp") == "int y = 20;\n");
    CHECK(read_exact(td.path / "sub/new.txt") == "staged new file\n");
    CHECK(read_exact(td.path / "three.cpp") == "int z = 100;\n"); // rejected stayed untouched!

    // Calling accept_all_diffs again applies 0 (idempotent)
    CHECK(eng.accept_all_diffs(&err) == 0u);

    // Test TUI path: apply_pending_diff(path) when hunks are STILL Pending writes after_content (NEVER before_content)!
    write_exact(td.path / "tui_path.cpp", "const int v = 1;\n");
    mock->enqueue_tool_calls({
        {"t_tui", "edit_file", R"({"path":"tui_path.cpp","target":"const int v = 1;","replacement":"const int v = 777;"})"}
    });
    mock->enqueue_text("Ready for TUI.");
    auto res2 = eng.run_turn("Stage TUI edit", {}, 32, /*preview_edits=*/true);
    CHECK(res2.ok);
    CHECK(read_exact(td.path / "tui_path.cpp") == "const int v = 1;\n");
    // Do NOT manually flip hunk decision — simulate tui_wiring.cpp calling apply_pending_diff directly!
    err.clear();
    CHECK(eng.apply_pending_diff("tui_path.cpp", &err));
    CHECK(read_exact(td.path / "tui_path.cpp") == "const int v = 777;\n");

    // Test ToolRegistry::apply_diff TOCTOU conflict detection!
    write_exact(td.path / "race.cpp", "int r = 1;\n");
    wh::ToolRegistry reg(td.path.string());
    auto staged = reg.edit_file("race.cpp", "int r = 1;", "int r = 2;", /*preview_only=*/true);
    CHECK(staged.ok && !staged.applied);
    write_exact(td.path / "race.cpp", "int r = 500; // external\n");
    err.clear();
    CHECK(!reg.apply_diff(staged.diff, &err));
    CHECK(err.find("conflict") != std::string::npos);
    CHECK(read_exact(td.path / "race.cpp") == "int r = 500; // external\n");
}

// ============================================================================
// 4. Configurable >6 tool rounds (default 32) + clean round-limit handling
// ============================================================================
void test_many_tool_rounds_and_round_limit() {
    std::cout << "[TEST 4] Tool loop runs 10+ consecutive rounds with default 32 cap, and handles round cap cleanly...\n";
    TempDir td("many_rounds");
    write_exact(td.path / "counter.txt", "val=0\n");

    // Part A: 10 consecutive tool rounds using DEFAULT run_turn args (would have stopped at 6 before!)
    auto mock = std::make_shared<wh::MockProvider>();
    for (int i = 0; i < 10; ++i) {
        std::string args = std::string(R"({"path":"counter.txt","target":"val=)") +
                           std::to_string(i) + R"(","replacement":"val=)" +
                           std::to_string(i + 1) + R"("})";
        mock->enqueue_tool_calls({{"tc_" + std::to_string(i), "edit_file", args}});
    }
    mock->enqueue_text("Completed all 10 increments.");

    wh::AgentEngine eng(make_cfg(td.path), mock);
    auto res = eng.run_turn("Increment 10 times");
    CHECK(res.ok);
    CHECK(!res.hit_max_rounds);
    CHECK(res.tool_calls_executed == 10u);
    CHECK(read_exact(td.path / "counter.txt") == "val=10\n");
    CHECK(res.assistant_text == "Completed all 10 increments.");

    // Part B: Hitting max_tool_rounds cap returns clear summary (NEVER raw tool stdout!)
    auto mock_cap = std::make_shared<wh::MockProvider>();
    for (int i = 0; i < 5; ++i) {
        mock_cap->enqueue_tool_calls(
            {{"cap_" + std::to_string(i), "run_command", R"({"cmd":"echo RAW_TOOL_STDOUT_MARKER"})"}},
            "Step " + std::to_string(i) + " progress.");
    }
    wh::AgentEngine eng_cap(make_cfg(td.path), mock_cap);
    auto cap_res = eng_cap.run_turn("Loop beyond cap", {}, /*max_tool_rounds=*/2, /*preview_edits=*/false);
    CHECK(cap_res.ok);
    CHECK(cap_res.hit_max_rounds);
    CHECK(cap_res.stop_reason == wh::TurnStopReason::MaxToolRounds);
    CHECK(cap_res.tool_calls_executed == 2u);
    CHECK(cap_res.assistant_text.find("RAW_TOOL_STDOUT_MARKER") == std::string::npos);
    CHECK(cap_res.assistant_text.find("max tool rounds") != std::string::npos);
    CHECK(cap_res.assistant_text.find("Step 0 progress.") != std::string::npos);
}

// ============================================================================
// 5. Truncated tool-call JSON feeds explicit Role::Tool error to LLM (Mock + real SSE loopback!)
// ============================================================================
void test_truncated_tool_call_explicit_error_and_max_tokens() {
    std::cout << "[TEST 5] Truncated tool-call JSON produces explicit Role::Tool error (Mock + live SSE) & max_tokens not capped at 2048...\n";
    TempDir td("trunc_tool");
    write_exact(td.path / "code.cpp", "int a = 1;\n");

    // Part A: MockProvider truncated JSON -> explicit Role::Tool error -> LLM retries and succeeds!
    {
        auto mock = std::make_shared<wh::MockProvider>();
        wh::MockProvider::ScriptedResponse bad;
        bad.content = "Attempting edit";
        bad.tool_calls = {{"tc_bad", "edit_file", R"({"path":"code.cpp","target":"int a = 1;","replacement":"int a = )"}};
        bad.finish_reason = "length";
        mock->enqueue(std::move(bad));

        // Next round: LLM recovers after receiving explicit error
        mock->enqueue_tool_calls(
            {{"tc_good", "edit_file", R"({"path":"code.cpp","target":"int a = 1;","replacement":"int a = 2;"})"}},
            "Retrying cleanly.");
        mock->enqueue_text("Fixed after retry.");

        wh::AgentEngine eng(make_cfg(td.path), mock);
        std::vector<wh::ToolResult> results;
        wh::AgentEngine::TurnCallbacks cb;
        cb.on_tool_done = [&](const wh::ToolResult& tr) { results.push_back(tr); };

        auto res = eng.run_turn("Edit code.cpp", cb);
        CHECK(res.ok);
        CHECK(results.size() == 2u);
        CHECK(results[0].exit_code != 0);
        CHECK(results[0].output.find("truncated") != std::string::npos);
        CHECK(results[0].output.find("edit_file") != std::string::npos);
        CHECK(results[1].exit_code == 0);
        CHECK(read_exact(td.path / "code.cpp") == "int a = 2;\n");

        // Verify the LLM's 2nd request actually received a Role::Tool message with the truncation error!
        CHECK(mock->recorded_requests().size() >= 2u);
        bool saw_tool_error_msg = false;
        for (const auto& m : mock->recorded_requests()[1]) {
            if (m.role == wh::Role::Tool && m.tool_call_id == "tc_bad" &&
                m.content.find("truncated") != std::string::npos) {
                saw_tool_error_msg = true;
            }
        }
        CHECK(saw_tool_error_msg);
    }

    // Part B: OpenAICompatProvider::build_chat_request_json sends cfg.max_output_tokens directly (8192, not 2048!)
    {
        wh::HarnessConfig cfg = make_cfg(td.path);
        cfg.provider = "openai";
        cfg.max_output_tokens = 8192;
        std::vector<wh::Message> msgs;
        wh::Message u;
        u.role = wh::Role::User;
        u.content = "hi";
        msgs.push_back(u);
        wh::Message a;
        a.role = wh::Role::Assistant;
        a.tool_calls = {{"c_trunc", "edit_file", R"({"path":"x.cpp","target":"broken)"}};
        msgs.push_back(a);

        wh::Json req = wh::OpenAICompatProvider::build_chat_request_json(msgs, {}, cfg, true);
        CHECK(req.get("max_tokens").as_int(0) == 8192);
        // Ensure serialized historical assistant tool_calls.arguments is valid JSON on the wire!
        const std::string wire_args = req.get("messages").as_arr()[1]
                                         .get("tool_calls").as_arr()[0]
                                         .get("function").get("arguments").as_str();
        wh::Json parsed_wire;
        CHECK(wh::Json::try_parse(wire_args, parsed_wire) && parsed_wire.is_object());
    }

    // Part C: Live loopback HTTP SSE server -> finish_reason="length" with truncated tool call JSON
    //         is PRESERVED by OpenAICompatProvider and turned into Role::Tool error by AgentEngine!
    {
        int srv_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        CHECK(srv_fd >= 0);
        int opt = 1;
        ::setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        CHECK(::bind(srv_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        CHECK(::listen(srv_fd, 4) == 0);
        socklen_t alen = sizeof(addr);
        CHECK(::getsockname(srv_fd, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);
        const int port = ntohs(addr.sin_port);

        std::vector<std::string> captured_bodies;
        std::thread server_thr([&]() {
            int post_count = 0;
            while (post_count < 2) {
                int cfd = ::accept(srv_fd, nullptr, nullptr);
                if (cfd < 0) break;
                std::string raw_req;
                char buf[4096];
                size_t content_len = 0;
                size_t header_end = std::string::npos;
                for (;;) {
                    ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    raw_req.append(buf, static_cast<size_t>(n));
                    if (header_end == std::string::npos) {
                        header_end = raw_req.find("\r\n\r\n");
                        if (header_end != std::string::npos) {
                            std::string hdrs = raw_req.substr(0, header_end);
                            auto cl_pos = hdrs.find("Content-Length:");
                            if (cl_pos == std::string::npos) cl_pos = hdrs.find("content-length:");
                            if (cl_pos != std::string::npos) {
                                content_len = static_cast<size_t>(std::strtoull(hdrs.c_str() + cl_pos + 15, nullptr, 10));
                            }
                        }
                    }
                    if (header_end != std::string::npos && raw_req.size() >= header_end + 4 + content_len) {
                        break;
                    }
                }
                if (raw_req.rfind("GET ", 0) == 0) {
                    const std::string not_found =
                        "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                    (void)::send(cfd, not_found.data(), not_found.size(), 0);
                    ::close(cfd);
                    continue;
                }
                if (header_end != std::string::npos) {
                    captured_bodies.push_back(raw_req.substr(header_end + 4));
                }

                std::string sse;
                if (post_count == 0) {
                    // Round 0: truncated tool call JSON + finish_reason="length"
                    sse =
                        "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_sse_1\",\"function\":{\"name\":\"write_file\",\"arguments\":\"{\\\"path\\\":\\\"sse_out.txt\\\",\\\"content\\\":\\\"cut_off\"}}]}}]}\n\n"
                        "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"length\"}]}\n\n"
                        "data: [DONE]\n\n";
                } else {
                    // Round 1: recovered text answer after receiving Role::Tool error
                    sse =
                        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Recovered after truncation.\"},\"finish_reason\":\"stop\"}]}\n\n"
                        "data: [DONE]\n\n";
                }
                ++post_count;

                std::string resp =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: text/event-stream\r\n"
                    "Connection: close\r\n\r\n" + sse;
                size_t sent = 0;
                while (sent < resp.size()) {
                    ssize_t w = ::send(cfd, resp.data() + sent, resp.size() - sent, 0);
                    if (w <= 0) break;
                    sent += static_cast<size_t>(w);
                }
                ::close(cfd);
            }
            ::close(srv_fd);
        });

        wh::HarnessConfig cfg = make_cfg(td.path);
        cfg.provider          = "openai";
        cfg.endpoint          = "http://127.0.0.1:" + std::to_string(port);
        cfg.max_output_tokens = 8192;

        wh::AgentEngine eng(cfg, std::make_shared<wh::OpenAICompatProvider>());
        auto res = eng.run_turn("Write big file");
        server_thr.join();

        CHECK(res.ok);
        CHECK(res.assistant_text == "Recovered after truncation.");
        CHECK(!std::filesystem::exists(td.path / "sse_out.txt")); // truncated call NEVER executed!
        CHECK(captured_bodies.size() == 2u);
        if (captured_bodies.size() == 2u) {
            // Request 1 sent max_tokens=8192 (NOT 2048!)
            CHECK(captured_bodies[0].find("\"max_tokens\":8192") != std::string::npos);
            // Request 2 included the explicit Role::Tool truncation error!
            CHECK(captured_bodies[1].find("\"role\":\"tool\"") != std::string::npos);
            CHECK(captured_bodies[1].find("call_sse_1") != std::string::npos);
            CHECK(captured_bodies[1].find("truncated") != std::string::npos);
        }
    }
}

// ============================================================================
// 6. Multi-round assistant text newline separation
// ============================================================================
void test_multi_round_newline_separation() {
    std::cout << "[TEST 6] Multi-round assistant text emits '\\n' separator between rounds...\n";
    TempDir td("newline_sep");
    write_exact(td.path / "note.txt", "hello\n");

    // Case A: Round 0 does NOT end with '\n' -> '\n' MUST be inserted before Round 1 text!
    {
        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_tool_calls(
            {{"r0", "read_file", R"({"path":"note.txt"})"}},
            "Fixing:");
        mock->enqueue_text("The test failed so I am checking.");

        wh::AgentEngine eng(make_cfg(td.path), mock);
        std::string streamed;
        wh::AgentEngine::TurnCallbacks cb;
        cb.on_content_delta = [&](const std::string& d) { streamed += d; };

        auto res = eng.run_turn("Check note.txt", cb);
        CHECK(res.ok);
        CHECK(streamed == "Fixing:\nThe test failed so I am checking.");
        CHECK(res.full_assistant_text == "Fixing:\nThe test failed so I am checking.");
        CHECK(streamed.find("Fixing:The test") == std::string::npos);
    }

    // Case B: Round 0 ALREADY ends with '\n' -> no double newline inserted!
    {
        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_tool_calls(
            {{"r0", "read_file", R"({"path":"note.txt"})"}},
            "Checking file.\n");
        mock->enqueue_text("All good.");

        wh::AgentEngine eng(make_cfg(td.path), mock);
        std::string streamed;
        wh::AgentEngine::TurnCallbacks cb;
        cb.on_content_delta = [&](const std::string& d) { streamed += d; };

        auto res = eng.run_turn("Check again", cb);
        CHECK(res.ok);
        CHECK(streamed == "Checking file.\nAll good.");
        CHECK(res.full_assistant_text == "Checking file.\nAll good.");
    }
}

// ============================================================================
// 7. H2 Regression: FileDiff::applied single source of truth & discard/erase sync
// ============================================================================
void test_h2_diff_applied_unified_no_desync() {
    std::cout << "[TEST 7] H2: FileDiff::applied & is_new_file stay synchronized across discard_diff and erase...\n";
    TempDir td("h2_diff_sync");
    write_exact(td.path / "a.txt", "alpha = 1;\n");
    write_exact(td.path / "b.txt", "beta = 1;\n");
    write_exact(td.path / "c.txt", "gamma = 1;\n");

    auto mock = std::make_shared<wh::MockProvider>();
    // Step 1: Apply diff A directly (preview_edits=false) and create a brand-new file
    mock->enqueue_tool_calls({
        {"t_a", "edit_file", R"({"path":"a.txt","target":"alpha = 1;","replacement":"alpha = 2;"})"},
        {"t_new", "write_file", R"({"path":"created.txt","content":"fresh\n"})"}
    });
    mock->enqueue_text("Applied A and created.txt.");

    wh::AgentEngine eng(make_cfg(td.path), mock);
    auto r1 = eng.run_turn("Apply A", {}, -1, /*preview_edits=*/false);
    CHECK(r1.ok);
    CHECK(eng.pending_diffs().size() == 2u);
    CHECK(eng.pending_diffs()[0].applied);
    CHECK(!eng.pending_diffs()[0].is_new_file);
    CHECK(eng.is_diff_applied(0));
    CHECK(eng.pending_diffs()[1].applied);
    CHECK(eng.pending_diffs()[1].is_new_file);
    CHECK(eng.is_diff_applied(1));

    // Discard diff A via discard_diff(0) AND remove created.txt via direct pending_diffs().erase(...)
    CHECK(eng.discard_diff(0));
    CHECK(eng.pending_diffs().size() == 1u);
    CHECK(eng.pending_diffs()[0].path == "created.txt");
    CHECK(eng.is_diff_applied(0));
    eng.pending_diffs().erase(eng.pending_diffs().begin());
    CHECK(eng.pending_diffs().empty());

    // Step 2: Stage preview diff B -> MUST be unapplied (NOT poisoned by earlier applied slot 0!)
    mock->enqueue_tool_calls({
        {"t_b", "edit_file", R"({"path":"b.txt","target":"beta = 1;","replacement":"beta = 99;"})"}
    });
    mock->enqueue_text("Staged B.");
    auto r2 = eng.run_turn("Stage B", {}, -1, /*preview_edits=*/true);
    CHECK(r2.ok);
    CHECK(eng.pending_diffs().size() == 1u);
    CHECK(!eng.pending_diffs()[0].applied);
    CHECK(!eng.pending_diffs()[0].is_new_file);
    CHECK(!eng.is_diff_applied(0));
    CHECK(read_exact(td.path / "b.txt") == "beta = 1;\n");

    // accept_diff(0) MUST write B to disk and mark applied=true!
    std::string err;
    CHECK(eng.accept_diff(0, &err));
    CHECK(err.empty());
    CHECK(eng.is_diff_applied(0));
    CHECK(eng.pending_diffs()[0].applied);
    CHECK(read_exact(td.path / "b.txt") == "beta = 99;\n");

    // Erase B directly via pending_diffs().erase and stage preview C -> accept_diff(0) MUST write C!
    eng.pending_diffs().erase(eng.pending_diffs().begin());
    mock->enqueue_tool_calls({
        {"t_c", "edit_file", R"({"path":"c.txt","target":"gamma = 1;","replacement":"gamma = 77;"})"}
    });
    mock->enqueue_text("Staged C.");
    auto r3 = eng.run_turn("Stage C", {}, -1, /*preview_edits=*/true);
    CHECK(r3.ok);
    CHECK(!eng.is_diff_applied(0));
    CHECK(read_exact(td.path / "c.txt") == "gamma = 1;\n");
    CHECK(eng.accept_diff(0, &err));
    CHECK(eng.is_diff_applied(0));
    CHECK(read_exact(td.path / "c.txt") == "gamma = 77;\n");
}

// ============================================================================
// 8. H3 Regression: Missing/non-string content/replacement/unknown hashline op never wipe files
// ============================================================================
void test_h3_strict_tool_argument_validation() {
    std::cout << "[TEST 8] H3: Missing/non-string content/replacement & unknown hashline op fail without wiping disk...\n";
    TempDir td("h3_strict_args");
    write_exact(td.path / "a.txt", "precious content A\n");
    write_exact(td.path / "b.txt", "keep_head\ntarget_line\nkeep_tail\n");
    write_exact(td.path / "hl.txt", "line1\nline2\nline3\n");

    wh::ToolRegistry reg(td.path.string());

    // write_file: missing content key (typo) -> MUST FAIL and NOT wipe a.txt!
    auto tr_wf_miss = reg.execute(
        wh::ToolCall{"w1", "write_file", R"({"path":"a.txt","contents_typo":"x"})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(tr_wf_miss.exit_code == 1);
    CHECK(tr_wf_miss.output.find("requires string parameter 'content'") != std::string::npos);
    CHECK(read_exact(td.path / "a.txt") == "precious content A\n");

    // write_file: non-string content -> MUST FAIL and NOT wipe a.txt!
    auto tr_wf_nonstr = reg.execute(
        wh::ToolCall{"w2", "write_file", R"({"path":"a.txt","content":12345})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(tr_wf_nonstr.exit_code == 1);
    CHECK(read_exact(td.path / "a.txt") == "precious content A\n");

    // write_file: alias "contents" -> succeeds!
    auto tr_wf_alias = reg.execute(
        wh::ToolCall{"w3", "write_file", R"({"path":"a.txt","contents":"via contents alias\n"})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(tr_wf_alias.exit_code == 0);
    CHECK(read_exact(td.path / "a.txt") == "via contents alias\n");

    // write_file: explicit empty {"content":""} -> valid and writes empty file!
    auto tr_wf_empty = reg.execute(
        wh::ToolCall{"w4", "write_file", R"({"path":"a.txt","content":""})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(tr_wf_empty.exit_code == 0);
    CHECK(read_exact(td.path / "a.txt").empty());

    // edit_file: missing replacement key -> MUST FAIL and NOT delete target_line!
    auto tr_ef_miss = reg.execute(
        wh::ToolCall{"e1", "edit_file", R"({"path":"b.txt","target":"target_line"})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(tr_ef_miss.exit_code == 1);
    CHECK(tr_ef_miss.output.find("replacement") != std::string::npos);
    CHECK(read_exact(td.path / "b.txt") == "keep_head\ntarget_line\nkeep_tail\n");

    // edit_file: non-string replacement -> MUST FAIL and NOT touch b.txt!
    auto tr_ef_nonstr = reg.execute(
        wh::ToolCall{"e2", "edit_file", R"({"path":"b.txt","target":"target_line","replacement":null})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(tr_ef_nonstr.exit_code == 1);
    CHECK(read_exact(td.path / "b.txt") == "keep_head\ntarget_line\nkeep_tail\n");

    // edit_file: missing target -> MUST FAIL!
    auto tr_ef_notgt = reg.execute(
        wh::ToolCall{"e3", "edit_file", R"({"path":"b.txt","replacement":"foo"})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(tr_ef_notgt.exit_code == 1);
    CHECK(read_exact(td.path / "b.txt") == "keep_head\ntarget_line\nkeep_tail\n");

    // edit_file: explicit empty {"replacement":""} -> valid intentional deletion!
    auto tr_ef_del = reg.execute(
        wh::ToolCall{"e4", "edit_file", R"({"path":"b.txt","target":"target_line\n","replacement":""})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(tr_ef_del.exit_code == 0);
    CHECK(read_exact(td.path / "b.txt") == "keep_head\nkeep_tail\n");

    // edit_file: old_str + new_str aliases -> valid!
    auto tr_ef_alias = reg.execute(
        wh::ToolCall{"e5", "edit_file", R"({"path":"b.txt","old_str":"keep_tail","new_str":"kept_tail"})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(tr_ef_alias.exit_code == 0);
    CHECK(read_exact(td.path / "b.txt") == "keep_head\nkept_tail\n");

    // edit_file_hashline: unknown op "bogus" -> MUST FAIL without touching hl.txt!
    const std::string l2_ref = "2#" + wh::compute_line_hash("line2");
    auto tr_hl_bogus = reg.execute(
        wh::ToolCall{"h1", "edit_file_hashline",
                     std::string(R"({"path":"hl.txt","edits":[{"op":"bogus","start":")") +
                         l2_ref + R"(","content":"X"}]})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(tr_hl_bogus.exit_code == 1);
    CHECK(tr_hl_bogus.output.find("bogus") != std::string::npos);
    CHECK(read_exact(td.path / "hl.txt") == "line1\nline2\nline3\n");

    // edit_file_hashline: replace without content/new_text -> MUST FAIL without wiping line2!
    auto tr_hl_nocontent = reg.execute(
        wh::ToolCall{"h2", "edit_file_hashline",
                     std::string(R"({"path":"hl.txt","edits":[{"op":"replace","start":")") +
                         l2_ref + R"("}]})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(tr_hl_nocontent.exit_code == 1);
    CHECK(tr_hl_nocontent.output.find("content") != std::string::npos);
    CHECK(read_exact(td.path / "hl.txt") == "line1\nline2\nline3\n");

    // edit_file_hashline: valid op "replace" with string content -> succeeds!
    auto tr_hl_ok = reg.execute(
        wh::ToolCall{"h3", "edit_file_hashline",
                     std::string(R"({"path":"hl.txt","edits":[{"op":"replace","start":")") +
                         l2_ref + R"(","content":"LINE2_OK"}]})"},
        nullptr, nullptr, /*preview_edits=*/false);
    CHECK(tr_hl_ok.exit_code == 0);
    CHECK(read_exact(td.path / "hl.txt") == "line1\nLINE2_OK\nline3\n");
}

// ============================================================================
// 9. H4 Regression: Symlink-swapped subdir escape rejection & CAS conflict safety
// ============================================================================
void test_h4_dirfd_symlink_swap_and_cas_conflict() {
    std::cout << "[TEST 9] H4: Symlink-swapped subdirectory escape rejected & CAS conflict protects disk...\n";
    TempDir root("h4_dirfd_cas");
    const auto ws      = root.path / "ws";
    const auto outside = root.path / "outside";
    std::filesystem::create_directories(ws / "sub");
    std::filesystem::create_directories(ws / "protected");
    std::filesystem::create_directories(outside);
    write_exact(ws / "sub" / "doc.txt", "original_ws\n");
    write_exact(ws / "protected" / "guard.txt", "guard_original\n");
    write_exact(outside / "doc.txt", "original_ws\n"); // same content to prove symlink rejection is NOT just SHA!
    write_exact(outside / "secret.txt", "outside_secret\n");

    wh::ToolRegistry reg(ws.string());

    // Part A: Stage preview on real ws/sub/doc.txt, then swap ws/sub -> symlink to outside!
    auto staged = reg.edit_file("sub/doc.txt", "original_ws", "pwned_ws", /*preview_only=*/true);
    CHECK(staged.ok && !staged.applied);
    std::filesystem::remove_all(ws / "sub");
    std::filesystem::create_symlink(outside, ws / "sub");

    std::string err;
    CHECK(!reg.apply_diff(staged.diff, &err));
    CHECK(!err.empty());
    CHECK(read_exact(outside / "doc.txt") == "original_ws\n");

    // Direct write_file and edit_file into symlinked subdirectory pointing OUTSIDE -> rejected!
    auto wf_out = reg.write_file("sub/new_escape.txt", "escaped\n", /*preview_only=*/false);
    CHECK(!wf_out.ok && !wf_out.applied);
    CHECK(!std::filesystem::exists(outside / "new_escape.txt"));

    auto ef_out = reg.edit_file("sub/secret.txt", "outside_secret", "hacked", /*preview_only=*/false);
    CHECK(!ef_out.ok && !ef_out.applied);
    CHECK(read_exact(outside / "secret.txt") == "outside_secret\n");

    // Part B: Internal workspace symlink directory (ws/sym_inner -> ws/protected) MUST ALSO be rejected by O_NOFOLLOW!
    std::filesystem::create_symlink(ws / "protected", ws / "sym_inner");
    auto wf_in = reg.write_file("sym_inner/guard.txt", "clobbered\n", /*preview_only=*/false);
    CHECK(!wf_in.ok && !wf_in.applied);
    CHECK(wf_in.error.find("symlink") != std::string::npos);
    CHECK(read_exact(ws / "protected" / "guard.txt") == "guard_original\n");

    auto ef_in = reg.edit_file("sym_inner/guard.txt", "guard_original", "clobbered", /*preview_only=*/false);
    CHECK(!ef_in.ok && !ef_in.applied);
    CHECK(ef_in.error.find("symlink") != std::string::npos);
    CHECK(read_exact(ws / "protected" / "guard.txt") == "guard_original\n");

    // Part C: Concurrent modification before apply_diff (both existing file AND newly-created file) returns Conflict!
    write_exact(ws / "cas.txt", "v1\n");
    auto staged_cas = reg.edit_file("cas.txt", "v1", "v2", /*preview_only=*/true);
    CHECK(staged_cas.ok && !staged_cas.applied);
    write_exact(ws / "cas.txt", "v1_modified_concurrently\n");
    err.clear();
    CHECK(!reg.apply_diff(staged_cas.diff, &err));
    CHECK(err.find("Conflict: file modified concurrently on disk") != std::string::npos);
    CHECK(read_exact(ws / "cas.txt") == "v1_modified_concurrently\n");

    // New-file preview -> file created concurrently on disk -> apply_diff rejects with Conflict!
    auto staged_new = reg.write_file("brand_new.txt", "from_preview\n", /*preview_only=*/true);
    CHECK(staged_new.ok && staged_new.diff.is_new_file && !staged_new.diff.applied);
    write_exact(ws / "brand_new.txt", "created_externally\n");
    err.clear();
    CHECK(!reg.apply_diff(staged_new.diff, &err));
    CHECK(err.find("Conflict: file modified concurrently on disk") != std::string::npos);
    CHECK(read_exact(ws / "brand_new.txt") == "created_externally\n");

    // Verify no leftover .mako.tmp.* temp files remain in workspace!
    bool found_tmp = false;
    for (const auto& entry : std::filesystem::directory_iterator(ws)) {
        if (entry.path().filename().string().find(".mako.tmp.") != std::string::npos) {
            found_tmp = true;
        }
    }
    CHECK(!found_tmp);
}

// ============================================================================
// 10. H6 & H7 Regression: Exact max_tool_rounds cap (no off-by-one, well-formed history)
//     + truncated empty output failure (length / MAX_TOKENS)
// ============================================================================
void test_h6_h7_exact_tool_rounds_and_empty_truncation() {
    std::cout << "[TEST 10] H6 & H7: Exact max_tool_rounds cap (no off-by-one), cfg/setter support, & empty truncation error...\n";
    TempDir td("h6_h7_loop");
    write_exact(td.path / "n.txt", "0\n");

    // Helper verifying history has NO orphaned assistant tool_calls lacking Role::Tool responses
    auto history_is_well_formed = [](const std::vector<wh::Message>& hist) -> bool {
        for (size_t i = 0; i < hist.size(); ++i) {
            if (hist[i].role == wh::Role::Assistant && !hist[i].tool_calls.empty()) {
                for (size_t k = 0; k < hist[i].tool_calls.size(); ++k) {
                    if (i + 1 + k >= hist.size()) return false;
                    if (hist[i + 1 + k].role != wh::Role::Tool) return false;
                    if (hist[i + 1 + k].tool_call_id != hist[i].tool_calls[k].id) return false;
                }
            }
        }
        return true;
    };

    // Part A: Explicit max_tool_rounds=2 -> executes AT MOST 2 batches (NEVER 3!), well-formed history!
    {
        auto mock = std::make_shared<wh::MockProvider>();
        for (int i = 0; i < 5; ++i) {
            mock->enqueue_tool_calls(
                {{"b_" + std::to_string(i), "edit_file",
                  std::string(R"({"path":"n.txt","target":")") + std::to_string(i) +
                      R"(","replacement":")" + std::to_string(i + 1) + R"("})"}});
        }
        wh::AgentEngine eng(make_cfg(td.path), mock);
        auto res = eng.run_turn("Run loop", {}, /*max_tool_rounds=*/2, /*preview_edits=*/false);
        CHECK(res.ok);
        CHECK(res.hit_max_rounds);
        CHECK(res.tool_calls_executed == 2u);
        CHECK(read_exact(td.path / "n.txt") == "2\n"); // batch 3 NEVER executed!
        CHECK(history_is_well_formed(eng.history()));
    }

    // Part B: Exactly 2 tool batches + final text answer when max_tool_rounds=2 -> succeeds cleanly!
    {
        write_exact(td.path / "n.txt", "0\n");
        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_tool_calls({{"ok_0", "edit_file", R"({"path":"n.txt","target":"0","replacement":"1"})"}});
        mock->enqueue_tool_calls({{"ok_1", "edit_file", R"({"path":"n.txt","target":"1","replacement":"2"})"}});
        mock->enqueue_text("All 2 batches completed cleanly.");

        wh::AgentEngine eng(make_cfg(td.path), mock);
        auto res = eng.run_turn("Do 2 edits", {}, /*max_tool_rounds=*/2, /*preview_edits=*/false);
        CHECK(res.ok);
        CHECK(!res.hit_max_rounds);
        CHECK(res.tool_calls_executed == 2u);
        CHECK(res.assistant_text == "All 2 batches completed cleanly.");
        CHECK(read_exact(td.path / "n.txt") == "2\n");
        CHECK(history_is_well_formed(eng.history()));
    }

    // Part C: set_max_tool_rounds(3) + run_turn(..., -1) executes AT MOST 3 batches (NEVER 4!)
    {
        write_exact(td.path / "n.txt", "0\n");
        auto mock = std::make_shared<wh::MockProvider>();
        for (int i = 0; i < 6; ++i) {
            mock->enqueue_tool_calls(
                {{"s_" + std::to_string(i), "edit_file",
                  std::string(R"({"path":"n.txt","target":")") + std::to_string(i) +
                      R"(","replacement":")" + std::to_string(i + 1) + R"("})"}});
        }
        wh::AgentEngine eng(make_cfg(td.path), mock);
        eng.set_max_tool_rounds(3);
        CHECK(eng.max_tool_rounds() == 3);
        auto res = eng.run_turn("Cap at 3", {}, /*max_tool_rounds=*/-1, /*preview_edits=*/false);
        CHECK(res.ok);
        CHECK(res.hit_max_rounds);
        CHECK(res.tool_calls_executed == 3u);
        CHECK(read_exact(td.path / "n.txt") == "3\n");
        CHECK(history_is_well_formed(eng.history()));
    }

    // Part D: cfg.max_tool_rounds read by AgentEngine constructor & honored by run_turn(..., -1)
    {
        write_exact(td.path / "n.txt", "0\n");
        auto mock = std::make_shared<wh::MockProvider>();
        for (int i = 0; i < 6; ++i) {
            mock->enqueue_tool_calls(
                {{"c_" + std::to_string(i), "edit_file",
                  std::string(R"({"path":"n.txt","target":")") + std::to_string(i) +
                      R"(","replacement":")" + std::to_string(i + 1) + R"("})"}});
        }
        wh::HarnessConfig cfg = make_cfg(td.path);
        cfg.max_tool_rounds = 4;
        wh::AgentEngine eng(cfg, mock);
        CHECK(eng.max_tool_rounds() == 4);
        auto res = eng.run_turn("Cap from cfg");
        CHECK(res.ok);
        CHECK(res.hit_max_rounds);
        CHECK(res.tool_calls_executed == 4u);
        CHECK(read_exact(td.path / "n.txt") == "4\n");
        CHECK(history_is_well_formed(eng.history()));
    }

    // Part E (H6): finish_reason="length" and "MAX_TOKENS" with empty acc_calls & empty acc_content -> explicit error!
    for (const std::string& reason : {std::string("length"), std::string("MAX_TOKENS")}) {
        auto mock = std::make_shared<wh::MockProvider>();
        wh::MockProvider::ScriptedResponse empty_trunc;
        empty_trunc.content = "";
        empty_trunc.reasoning = "thinking cut off...";
        empty_trunc.finish_reason = reason;
        mock->enqueue(std::move(empty_trunc));

        wh::AgentEngine eng(make_cfg(td.path), mock);
        auto res = eng.run_turn("Trigger empty truncation");
        CHECK(!res.ok);
        CHECK(res.error.find("truncated") != std::string::npos);
        CHECK(res.error.find("max_tokens") != std::string::npos);
    }
}

// ============================================================================
// 11. H8 Regression: AgentEngine::restore_history preserves Zone 1 & sends restored turns
// ============================================================================
void test_h8_restore_history_preserves_zone1_and_sends_turns() {
    std::cout << "[TEST 11] H8: AgentEngine::restore_history preserves Zone 1 prefix & injects restored turns into next request...\n";
    TempDir td("h8_restore");

    auto mock = std::make_shared<wh::MockProvider>();
    mock->enqueue_text("We decided on atomic dirfd writes.");

    wh::AgentEngine eng(make_cfg(td.path), mock);
    const std::string orig_zone1 = eng.frozen_prefix();
    CHECK(!orig_zone1.empty());

    std::vector<wh::Message> prior;
    {
        wh::Message fake_sys;
        fake_sys.role = wh::Role::System;
        fake_sys.content = "SHOULD_NOT_REPLACE_ZONE1";
        prior.push_back(std::move(fake_sys));

        wh::Message u1;
        u1.role = wh::Role::User;
        u1.content = "Let's harden atomic writes with dirfd.";
        u1.turn_index = 1;
        prior.push_back(std::move(u1));

        wh::Message a1;
        a1.role = wh::Role::Assistant;
        a1.content = "Agreed: we will use openat O_NOFOLLOW and fsync(dirfd).";
        a1.turn_index = 1;
        prior.push_back(std::move(a1));
    }

    eng.restore_history(prior);
    CHECK(eng.frozen_prefix() == orig_zone1);
    CHECK(eng.turn_index() == 1u);
    CHECK(eng.history().size() == 2u);
    CHECK(eng.history()[0].role == wh::Role::User);
    CHECK(eng.history()[1].role == wh::Role::Assistant);

    auto res = eng.run_turn("What did we decide?");
    CHECK(res.ok);
    CHECK(res.assistant_text == "We decided on atomic dirfd writes.");
    CHECK(mock->recorded_requests().size() == 1u);

    const auto& sent = mock->recorded_requests()[0];
    CHECK(sent.size() >= 4u);
    // Message 0 is intact Zone 1 System prompt (NOT overwritten by fake_sys!)
    CHECK(sent[0].role == wh::Role::System);
    CHECK(sent[0].content == orig_zone1);
    CHECK(sent[0].content.find("SHOULD_NOT_REPLACE_ZONE1") == std::string::npos);
    // Restored User + Assistant turns precede the new User turn in exact order!
    CHECK(sent[1].role == wh::Role::User);
    CHECK(sent[1].content == "Let's harden atomic writes with dirfd.");
    CHECK(sent[2].role == wh::Role::Assistant);
    CHECK(sent[2].content == "Agreed: we will use openat O_NOFOLLOW and fsync(dirfd).");
    CHECK(sent[3].role == wh::Role::User);
    CHECK(sent[3].content.find("What did we decide?") != std::string::npos);
}

// =============================================================================
// 12. WarpGrid anti-loop request defaults & automatic repetition-loop recovery
// =============================================================================
void test_warpgrid_repetition_loop_recovery() {
    std::printf("[TEST 12] WarpGrid anti-loop sampling defaults & automatic loop recovery...\n");
    TempDir td("wg_loop");
    // Part A: build_chat_request_json sets anti-loop DRY + thinking budget for non-greedy WarpGrid
    {
        wh::HarnessConfig cfg = make_cfg(td.path);
        cfg.provider = "warpgrid";
        cfg.temperature = 0.6f;
        cfg.max_output_tokens = 16384;
        std::vector<wh::Message> msgs;
        wh::Message u; u.role = wh::Role::User; u.content = "Gere um jogo 8-bit";
        msgs.push_back(u);

        wh::Json req = wh::OpenAICompatProvider::build_chat_request_json(msgs, {}, cfg, true);
        CHECK(req.get("top_p").as_num(0.0) > 0.9);
        // DRY is explicitly set to 0.0 by default on normal coding turns (overrides any server-side CLI DRY
        // and prevents corrupting repeated code idioms / edit_file targets)
        CHECK(req.has("dry_multiplier"));
        CHECK(req.get("dry_multiplier").as_num(-1.0) == 0.0);
        CHECK(req.get("thinking_budget").as_int(0) == 4096);
        CHECK(req.get("reserve_answer_tokens").as_int(0) == 4096);

        // Explicit DRY opt-in (e.g. loop recovery) uses code-safe dry_allowed_length=12
        wh::CompletionOptions dry_opts;
        dry_opts.dry_multiplier = 0.5f;
        wh::Json dry_req = wh::OpenAICompatProvider::build_chat_request_json(msgs, {}, cfg, true, dry_opts);
        CHECK(dry_req.get("dry_multiplier").as_num(0.0) >= 0.49);
        CHECK(dry_req.get("dry_allowed_length").as_int(0) == 12);

        // Greedy (temperature == 0.0) explicitly disables DRY unless dry_multiplier explicitly requested
        cfg.temperature = 0.0f;
        wh::Json greedy_req = wh::OpenAICompatProvider::build_chat_request_json(msgs, {}, cfg, true);
        CHECK(greedy_req.has("dry_multiplier"));
        CHECK(greedy_req.get("dry_multiplier").as_num(-1.0) == 0.0);

        // Harness² deterministic task decomposer detects complex game/app prompts in <0.1ms (0 LLM tokens!)
        const std::string decomp = wh::Harness2Manager::build_deterministic_decomposition_plan(
            "Gere um jogo, uma copia do mario bros similar ao nintendo de 8 bits, troque os caracteres originais por curupira, uirapuru, mula sem cabeca, saci perere em html.",
            true);
        CHECK(!decomp.empty());
        CHECK(decomp.find("[HARNESS2:DECOMPOSE]") != std::string::npos);
        CHECK(wh::Harness2Manager::build_deterministic_decomposition_plan("oi", true).empty());
    }

    // Part B: Live loopback HTTP SSE server sends WarpGrid repetition-loop stop on call 1,
    //         MAKO escalates temperature/DRY/thinking_budget and recovers cleanly on call 2!
    {
        int srv_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        CHECK(srv_fd >= 0);
        int opt = 1;
        ::setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        CHECK(::bind(srv_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        CHECK(::listen(srv_fd, 4) == 0);
        socklen_t alen = sizeof(addr);
        CHECK(::getsockname(srv_fd, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);
        const int port = ntohs(addr.sin_port);

        std::vector<std::string> captured_bodies;
        std::thread server_thr([srv_fd, &captured_bodies]() {
            int chat_reqs = 0;
            while (chat_reqs < 2) {
                int cfd = ::accept(srv_fd, nullptr, nullptr);
                if (cfd < 0) break;
                std::string raw;
                char buf[4096];
                size_t content_len = 0;
                size_t hdr_end = std::string::npos;
                while (true) {
                    ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    raw.append(buf, static_cast<size_t>(n));
                    if (hdr_end == std::string::npos) {
                        hdr_end = raw.find("\r\n\r\n");
                        if (hdr_end != std::string::npos) {
                            auto cl_pos = raw.find("Content-Length:");
                            if (cl_pos == std::string::npos) cl_pos = raw.find("content-length:");
                            if (cl_pos != std::string::npos && cl_pos < hdr_end) {
                                content_len = static_cast<size_t>(std::stoul(raw.substr(cl_pos + 15)));
                            }
                        }
                    }
                    if (hdr_end != std::string::npos && raw.size() >= hdr_end + 4 + content_len) break;
                }
                if (raw.rfind("GET ", 0) == 0) {
                    const std::string ok_status =
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n{}";
                    (void)::send(cfd, ok_status.data(), ok_status.size(), 0);
                    ::close(cfd);
                    continue;
                }
                if (hdr_end != std::string::npos) {
                    captured_bodies.push_back(raw.substr(hdr_end + 4));
                }
                std::string sse;
                if (chat_reqs == 0) {
                    sse =
                        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
                        "data: {\"id\":\"c1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"[warpgrid] stopped a repetition loop; please retry with a simpler step.\"},\"finish_reason\":null}]}\n\n"
                        "data: {\"id\":\"c1\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":7198},\"warpgrid_loop\":{\"detected\":true,\"tier\":\"intra_gen\",\"repeats\":10,\"action\":\"stop\",\"detail\":\"period=24 x10\"}}\n\n"
                        "data: [DONE]\n\n";
                } else {
                    sse =
                        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
                        "data: {\"id\":\"c2\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Jogo Curupira Bros criado com sucesso!\"},\"finish_reason\":null}]}\n\n"
                        "data: {\"id\":\"c2\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":120,\"completion_tokens\":25}}\n\n"
                        "data: [DONE]\n\n";
                }
                ++chat_reqs;
                (void)::send(cfd, sse.data(), sse.size(), 0);
                ::close(cfd);
            }
            ::close(srv_fd);
        });

        wh::HarnessConfig cfg = make_cfg(td.path);
        cfg.provider = "warpgrid";
        cfg.endpoint = "http://127.0.0.1:" + std::to_string(port);
        cfg.model_name = "Qwen4-35B-A3B";
        cfg.temperature = 0.6f;
        cfg.max_output_tokens = 16384;
        auto prov = std::make_shared<wh::OpenAICompatProvider>();
        wh::AgentEngine eng(cfg, prov);

        std::string streamed;
        std::vector<std::string> logs;
        wh::AgentEngine::TurnCallbacks cb;
        cb.on_content_delta = [&](const std::string& d) { streamed += d; };
        cb.on_log = [&](const std::string& l) { logs.push_back(l); };

        auto res = eng.run_turn("Explique a ideia do jogo do Curupira em uma frase", cb);
        server_thr.join();

        CHECK(res.ok);
        CHECK(res.assistant_text == "Jogo Curupira Bros criado com sucesso!");
        CHECK(streamed.find("stopped a repetition loop") == std::string::npos);
        CHECK(captured_bodies.size() == 2u);
        if (captured_bodies.size() == 2u) {
            wh::Json r1, r2;
            CHECK(wh::Json::try_parse(captured_bodies[0], r1));
            CHECK(wh::Json::try_parse(captured_bodies[1], r2));
            CHECK(r2.get("temperature").as_num(0.0) > r1.get("temperature").as_num(0.0));
            CHECK(r2.get("dry_multiplier").as_num(0.0) > r1.get("dry_multiplier").as_num(0.0));
            CHECK(r2.get("thinking_budget").as_int(0) == 1536);
        }
        // History must NOT contain the synthetic WarpGrid loop error string!
        for (const auto& m : eng.history()) {
            CHECK(m.content.find("stopped a repetition loop") == std::string::npos);
        }
    }
}

// =============================================================================
// 13. Universal Skills (Claude/Codex/Pi/Projects/Agy) + Weak-Model Tool Enforcement
// =============================================================================
void test_universal_skills_and_harness_tool_enforcement() {
    std::printf("[TEST 13] Universal Claude/Codex/Pi skills & Harness weak-model tool enforcement...\n");
    TempDir td("skills_tools");
    const std::filesystem::path fake_home = std::filesystem::path(td.path) / "fake_home";
    const std::filesystem::path ws_dir    = std::filesystem::path(td.path) / "ws";
    std::filesystem::create_directories(ws_dir);

    auto write_skill = [](const std::filesystem::path& dir, const std::string& name, const std::string& desc, const std::string& body) {
        std::filesystem::create_directories(dir);
        std::ofstream f(dir / "SKILL.md", std::ios::binary);
        f << "---\nname: " << name << "\ndescription: \"" << desc << "\"\n---\n" << body << "\n";
    };

    write_skill(fake_home / ".claude" / "skills" / "claude-auditor",
                "claude-auditor", "Auditoria profunda de seguranca para \"auditar seguranca\".", "Checklist Claude");
    write_skill(fake_home / ".codex" / "skills" / "gpt-reviewer",
                "gpt-reviewer", "Revisao independente de codigo GPT para \"review gpt\".", "Checklist Codex");
    write_skill(fake_home / ".pi" / "agent" / "skills" / "pi-turbo",
                "pi-turbo", "Modo rapido Pi para \"otimizar pi\".", "Checklist Pi");
    write_skill(fake_home / "projects" / "skills" / "game-studio",
                "game-studio", "Build or polish a browser game; triggers: \"jogo\", \"sprites\", \"mario\".", "Use modular canvas layers and pixel-snapped sprites.");
    write_skill(fake_home / ".gemini" / "config" / "plugins" / "mako-orch" / "skills" / "agy-wave",
                "agy-wave", "Orquestracao paralela Agy.", "Checklist Agy");

    auto discovered = wh::discover_skills(ws_dir.string(), fake_home.string());
    CHECK(wh::find_skill_by_name(discovered, "claude-auditor") != nullptr);
    CHECK(wh::find_skill_by_name(discovered, "gpt-reviewer") != nullptr);
    CHECK(wh::find_skill_by_name(discovered, "pi-turbo") != nullptr);
    CHECK(wh::find_skill_by_name(discovered, "game-studio") != nullptr);
    CHECK(wh::find_skill_by_name(discovered, "agy-wave") != nullptr);

    const std::string src_sum = wh::format_skills_source_summary(discovered);
    CHECK(src_sum.find("Claude: 1") != std::string::npos);
    CHECK(src_sum.find("Codex/GPT: 1") != std::string::npos);
    CHECK(src_sum.find("Pi: 1") != std::string::npos);
    CHECK(src_sum.find("Projects: 1") != std::string::npos);

    // Deterministic skill auto-router activates game-studio on game prompt, 0 on casual greeting
    std::vector<std::string> activated;
    const std::string auto_blk = wh::build_auto_loaded_skills_block(
        discovered, "Gere um jogo 8-bit estilo mario com sprites do Curupira", 2, 1800, &activated);
    CHECK(!activated.empty());
    CHECK(auto_blk.find("SKILL: game-studio") != std::string::npos);
    CHECK(auto_blk.find("pixel-snapped sprites") != std::string::npos);
    CHECK(wh::match_skills_for_prompt(discovered, "oi tudo bem", 2).empty());

    // Live loopback SSE test:
    //   Call 1: weak model ignores tools and replies with prose only -> Harness enforces retry!
    //   Call 2: weak model emits Qwen XML <tool_call><function=create_file> (alias -> write_file) -> Harness parses & writes disk!
    //   Call 3: model confirms file creation -> Turn succeeds with real file on disk!
    {
        int srv_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        CHECK(srv_fd >= 0);
        int opt = 1;
        ::setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        CHECK(::bind(srv_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        CHECK(::listen(srv_fd, 4) == 0);
        socklen_t alen = sizeof(addr);
        CHECK(::getsockname(srv_fd, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);
        const int port = ntohs(addr.sin_port);

        std::vector<std::string> captured_bodies;
        std::thread server_thr([srv_fd, &captured_bodies]() {
            int chat_reqs = 0;
            while (chat_reqs < 3) {
                int cfd = ::accept(srv_fd, nullptr, nullptr);
                if (cfd < 0) break;
                std::string raw;
                char buf[4096];
                size_t content_len = 0;
                size_t hdr_end = std::string::npos;
                while (true) {
                    ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    raw.append(buf, static_cast<size_t>(n));
                    if (hdr_end == std::string::npos) {
                        hdr_end = raw.find("\r\n\r\n");
                        if (hdr_end != std::string::npos) {
                            auto cl_pos = raw.find("Content-Length:");
                            if (cl_pos == std::string::npos) cl_pos = raw.find("content-length:");
                            if (cl_pos != std::string::npos && cl_pos < hdr_end) {
                                content_len = static_cast<size_t>(std::stoul(raw.substr(cl_pos + 15)));
                            }
                        }
                    }
                    if (hdr_end != std::string::npos && raw.size() >= hdr_end + 4 + content_len) break;
                }
                if (raw.rfind("GET ", 0) == 0) {
                    const std::string ok_status =
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n{}";
                    (void)::send(cfd, ok_status.data(), ok_status.size(), 0);
                    ::close(cfd);
                    continue;
                }
                if (hdr_end != std::string::npos) {
                    captured_bodies.push_back(raw.substr(hdr_end + 4));
                }
                std::string sse;
                if (chat_reqs == 0) {
                    // Weak model replies with prose only (no tool call!)
                    sse =
                        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
                        "data: {\"id\":\"e1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Vou criar o arquivo curupira.txt para voce agora.\"},\"finish_reason\":null}]}\n\n"
                        "data: {\"id\":\"e1\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":15}}\n\n"
                        "data: [DONE]\n\n";
                } else if (chat_reqs == 1) {
                    // Weak model obeys Harness enforcement using Qwen XML parameter format + alias 'create_file'!
                    sse =
                        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
                        "data: {\"id\":\"e2\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"<tool_call><function=create_file><parameter=path>curupira.txt</parameter><parameter=content>Curupira 8-bit OK</parameter></function></tool_call>\"},\"finish_reason\":null}]}\n\n"
                        "data: {\"id\":\"e2\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":140,\"completion_tokens\":30}}\n\n"
                        "data: [DONE]\n\n";
                } else {
                    sse =
                        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
                        "data: {\"id\":\"e3\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Arquivo curupira.txt gravado com sucesso.\"},\"finish_reason\":null}]}\n\n"
                        "data: {\"id\":\"e3\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":170,\"completion_tokens\":12}}\n\n"
                        "data: [DONE]\n\n";
                }
                ++chat_reqs;
                (void)::send(cfd, sse.data(), sse.size(), 0);
                ::close(cfd);
            }
            ::close(srv_fd);
        });

        wh::HarnessConfig cfg = make_cfg(ws_dir.string());
        cfg.provider = "warpgrid";
        cfg.endpoint = "http://127.0.0.1:" + std::to_string(port);
        cfg.model_name = "Qwen4-35B-A3B";
        cfg.temperature = 0.6f;
        auto prov = std::make_shared<wh::OpenAICompatProvider>();
        wh::AgentEngine eng(cfg, prov);

        std::vector<std::string> logs;
        wh::AgentEngine::TurnCallbacks cb;
        cb.on_log = [&](const std::string& l) { logs.push_back(l); };

        auto res = eng.run_turn("Crie o arquivo curupira.txt com o texto Curupira 8-bit OK", cb);
        server_thr.join();

        CHECK(res.ok);
        CHECK(res.tool_calls_executed == 1u);
        CHECK(captured_bodies.size() == 3u);
        // Verify load_skill schema was exposed even on local WarpGrid!
        if (!captured_bodies.empty()) {
            CHECK(captured_bodies[0].find("\"load_skill\"") != std::string::npos);
            CHECK(captured_bodies[0].find("[HARNESS:TOOL_PROTOCOL]") != std::string::npos);
        }
        // Verify call 2 received the [HARNESS:TOOL_REQUIRED] enforcement directive!
        if (captured_bodies.size() >= 2u) {
            CHECK(captured_bodies[1].find("[HARNESS:TOOL_REQUIRED]") != std::string::npos);
        }
        // Verify curupira.txt was REALLY created on disk via alias 'create_file' -> 'write_file'!
        std::ifstream created(ws_dir / "curupira.txt");
        CHECK(created.is_open());
        std::string disk_text;
        std::getline(created, disk_text);
        CHECK(disk_text == "Curupira 8-bit OK");
    }
}

} // namespace

// ============================================================================
// Wave 1: prefix cache, loop guard, graceful wrap-up
// ============================================================================

// MockProvider that also records how many tool schemas each request carried.
class SchemaCountingProvider : public wh::MockProvider {
public:
    std::vector<size_t> schema_counts;

    bool stream_chat(const std::vector<wh::Message>& messages,
                     const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
                     const wh::HarnessConfig& cfg,
                     const std::function<void(const wh::ProviderChunk&)>& on_chunk,
                     std::string& err_out) override {
        schema_counts.push_back(tool_schemas_json.size());
        return wh::MockProvider::stream_chat(messages, tool_schemas_json, cfg, on_chunk, err_out);
    }
};

wh::ToolCall shell_call(const std::string& id, const std::string& cmd) {
    wh::Json args = wh::Json::object();
    args["cmd"] = cmd;
    return wh::ToolCall{id, "run_command", args.dump()};
}

size_t count_tool_messages_with(const std::vector<wh::Message>& hist, const std::string& needle) {
    size_t n = 0;
    for (const auto& m : hist) {
        if (m.role == wh::Role::Tool && m.content.find(needle) != std::string::npos) ++n;
    }
    return n;
}

void test_wave1_turn2_wire_prefix_is_byte_identical() {
    std::cout << "[TEST W1.1] Turn 2 re-sends turn 1 byte for byte (warm prefix cache)...\n";
    TempDir td("w1_prefix");
    write_exact(td.path / "a.txt", "alpha\n");
    CHECK(std::system(("git -C '" + td.path.string() + "' init -q").c_str()) == 0); // => [live_git ...] suffix

    auto mock = std::make_shared<wh::MockProvider>();
    mock->enqueue_tool_calls({{"r1", "read_file", R"({"path":"a.txt"})"}});
    mock->enqueue_text("Turno 1 pronto.");
    mock->enqueue_text("Turno 2 pronto.");
    mock->enqueue_text("Turno 3 pronto.");

    wh::AgentEngine eng(make_cfg(td.path), mock);
    const std::string prompt1 = "Leia a.txt";
    CHECK(eng.run_turn(prompt1).ok);
    write_exact(td.path / "b.txt", "muda o estado do git\n"); // turn 2 gets a different live_git suffix
    CHECK(eng.run_turn("E agora?").ok);
    CHECK(eng.run_turn("Mais uma").ok);

    const auto& reqs = mock->recorded_requests();
    CHECK(reqs.size() == 4u);
    if (reqs.size() != 4u) return;
    CHECK(reqs[0].back().content.find("[live_git ") != std::string::npos); // otherwise this test proves nothing
    for (size_t r = 1; r < reqs.size(); ++r) {
        CHECK(reqs[r].size() > reqs[r - 1].size());
        bool same = true;
        for (size_t i = 0; i < reqs[r - 1].size(); ++i) {
            same = same && reqs[r][i].role == reqs[r - 1][i].role && reqs[r][i].content == reqs[r - 1][i].content;
        }
        CHECK(same); // every request extends the previous one
    }
    // The history (what the TUI shows) keeps the bare prompt; the suffix is stored apart.
    CHECK(eng.history()[0].content == prompt1);
    CHECK(eng.history()[0].wire_suffix.find("[live_git ") != std::string::npos);
    CHECK(reqs[3][1].content == prompt1 + "\n\n" + eng.history()[0].wire_suffix);
    CHECK(reqs[3][1].wire_suffix.empty());
}

void test_wave1_loop_guard_units() {
    std::cout << "[TEST W1.2] LoopGuard: shell classifier, command template and counters...\n";
    const char* const inspect[] = {
        "cat games/a.js | grep -c \"needle\"", "sed -n '10,40p' src/a.cpp", "cd games && ls -la | head -5",
        "git diff --stat", "git -C . log --oneline -3", "find . -name '*.js' -exec grep -l foo {} \\;",
        "grep -rn \"a > b\" src 2>/dev/null", "wc -l < a.txt", "cat a.txt 2>&1 | tail -3", "find . | xargs -n 1 wc -l"};
    for (const char* c : inspect) {
        if (!wh::is_inspection_shell_command(c)) std::cerr << "  expected inspection: " << c << "\n";
        CHECK(wh::is_inspection_shell_command(c));
    }
    const char* const acts[] = {
        "", "make test", "echo x > out.txt", "cat a >> b", "sed -i 's/a/b/' f", "sed -n -i p f", "rm -rf x",
        "grep -c x f && node run.js", "cat $(ls)", "cat `ls`", "find . -delete", "find . -exec rm {} +",
        "git commit -m x", "git checkout .", "git branch nova", "sort -o f f", "cat <<EOF", "ls | xargs rm",
        "awk '{print > \"o\"}' f", "python3 -c 'print(1)'", "tee out.txt"};
    for (const char* c : acts) {
        if (wh::is_inspection_shell_command(c)) std::cerr << "  expected NOT inspection: " << c << "\n";
        CHECK(!wh::is_inspection_shell_command(c));
    }

    CHECK(wh::shell_command_template("cat a.js |  grep -c \"foo\"") == "cat a.js | grep -c <STR>");
    CHECK(wh::shell_command_template("cat a.js | grep -c 'bar baz'") == "cat a.js | grep -c <STR>");
    CHECK(wh::shell_command_template("head -n 20 a2.js") == "head -n <NUM> a2.js"); // digits in names survive
    CHECK(wh::shell_command_template("cat b.js | grep -c \"foo\"") != wh::shell_command_template("cat a.js | grep -c \"foo\""));

    // Same-shape greps: warn at 6, force at 10; an edit resets
    {
        wh::LoopGuard g;
        wh::LoopGuard::RoundVerdict v;
        for (int i = 1; i <= 10; ++i) {
            v = g.observe_round({shell_call("g", "cat a.js | grep -c \"s" + std::to_string(i) + "\"")});
            CHECK(v.warning.empty() == (i < 6));
            CHECK(v.force_wrapup == (i >= 10));
        }
        CHECK(v.warning.find("[MAKO:LOOP_GUARD]") == 0);
        v = g.observe_round({wh::ToolCall{"e", "edit_file", R"({"path":"a.js"})"}});
        CHECK(v.warning.empty() && !v.force_wrapup);
        CHECK(g.consecutive_same_template() == 0u && g.consecutive_readonly_rounds() == 0u);
    }
    // One parallel batch of similar greps is a single strike
    {
        wh::LoopGuard g;
        std::vector<wh::ToolCall> batch;
        for (int i = 0; i < 12; ++i) batch.push_back(shell_call("b", "grep -c \"k" + std::to_string(i) + "\" a.js"));
        CHECK(g.observe_round(batch).warning.empty());
        CHECK(g.consecutive_same_template() == 1u && g.consecutive_readonly_rounds() == 1u);
    }
    // Different reads every round: warn at 12, force at 16
    {
        wh::LoopGuard g;
        for (int i = 1; i <= 16; ++i) {
            const auto v = g.observe_round({wh::ToolCall{"r", "read_file", R"({"path":"f)" + std::to_string(i) + R"("})"}});
            CHECK(v.warning.empty() == (i < 12));
            CHECK(v.force_wrapup == (i >= 16));
        }
    }
    // Exact no-op: 2nd identical (tool, args, output) is flagged even with exit 0
    {
        wh::LoopGuard g;
        const auto c = shell_call("n", "node fix.js");
        CHECK(g.observe_result(c, "ok", 0).empty());
        CHECK(g.observe_result(c, "ok 2", 0).empty()); // new output = new information
        CHECK(g.observe_result(c, "ok 2", 0).find("[MAKO:LOOP_GUARD]") == 0);
        // An edit in between makes the same test run legitimate again
        CHECK(g.observe_result(wh::ToolCall{"e", "edit_file", R"({"path":"a"})"}, "edited", 0).empty());
        CHECK(g.observe_result(c, "ok 2", 0).empty());
    }
}

void test_wave1_noop_guard_in_turn() {
    std::cout << "[TEST W1.3] Repeated no-op command with exit 0 is flagged on the 2nd run...\n";
    TempDir td("w1_noop");
    auto mock = std::make_shared<wh::MockProvider>();
    for (int i = 0; i < 2; ++i) {
        mock->enqueue_tool_calls({shell_call("n" + std::to_string(i), "true; echo nada mudou; test -d .")});
    }
    mock->enqueue_text("Mudei de abordagem.");
    wh::AgentEngine eng(make_cfg(td.path), mock);
    const auto res = eng.run_turn("Aplique o script");
    CHECK(res.ok);
    CHECK(res.assistant_text == "Mudei de abordagem.");
    CHECK(res.stop_reason == wh::TurnStopReason::Completed);
    const auto& hist = eng.history();
    CHECK(count_tool_messages_with(hist, "nada mudou") == 2u);
    CHECK(count_tool_messages_with(hist, "[MAKO:LOOP_GUARD]") == 1u);
    CHECK(hist.size() == 6u && hist[4].content.find("[MAKO:LOOP_GUARD]") != std::string::npos);
    CHECK(hist[2].tool_summary == "true; echo nada mudou; test -d .");
}

void test_wave1_readonly_grep_spin_forces_wrapup() {
    std::cout << "[TEST W1.4] Same-shape `cat | grep -c` spin: warning at 6, answer without tools after 10...\n";
    TempDir td("w1_grep");
    std::string js;
    for (int i = 0; i < 20; ++i) js += "sym" + std::to_string(i) + "();\n";
    write_exact(td.path / "a.js", js);

    auto mock = std::make_shared<SchemaCountingProvider>();
    for (int i = 0; i < 10; ++i) {
        mock->enqueue_tool_calls({shell_call("g" + std::to_string(i),
                                             "cat a.js | grep -c \"sym" + std::to_string(i) + "()\"")});
    }
    mock->enqueue_text("Resumo: os 10 simbolos existem; falta editar a.js.");
    wh::AgentEngine eng(make_cfg(td.path), mock);
    const auto res = eng.run_turn("Verifique os simbolos");
    CHECK(res.ok);
    CHECK(!res.hit_max_rounds);
    CHECK(res.tool_calls_executed == 10u);
    CHECK(res.assistant_text == "Resumo: os 10 simbolos existem; falta editar a.js.");
    CHECK(res.stop_reason == wh::TurnStopReason::LoopGuardWrapup);

    const auto& reqs = mock->recorded_requests();
    CHECK(reqs.size() == 11u);
    CHECK(count_tool_messages_with(eng.history(), "[MAKO:LOOP_GUARD]") == 5u); // strikes 6..10
    if (reqs.size() == 11u && mock->schema_counts.size() == 11u) {
        CHECK(reqs[5].back().content.find("[MAKO:LOOP_GUARD]") == std::string::npos); // after strike 5
        CHECK(reqs[6].back().content.find("[MAKO:LOOP_GUARD]") != std::string::npos); // after strike 6
        CHECK(mock->schema_counts[9] > 0u);
        CHECK(mock->schema_counts[10] == 0u);
        CHECK(reqs[10].back().content.find("[MAKO:WRAP_UP]") != std::string::npos);
    }
    CHECK(count_tool_messages_with(eng.history(), "[MAKO:WRAP_UP]") == 0u); // nudge is never persisted

    // A model that keeps asking for tools anyway does not get them, and the user still gets an answer
    auto stubborn = std::make_shared<SchemaCountingProvider>();
    for (int i = 0; i < 14; ++i) {
        stubborn->enqueue_tool_calls({shell_call("s" + std::to_string(i),
                                                 "cat a.js | grep -c \"sym" + std::to_string(i) + "()\"")});
    }
    wh::AgentEngine eng2(make_cfg(td.path), stubborn);
    const auto res2 = eng2.run_turn("Verifique os simbolos");
    CHECK(res2.ok);
    CHECK(res2.tool_calls_executed == 10u);
    CHECK(stubborn->recorded_requests().size() == 11u);
    CHECK(res2.assistant_text.find("Loop guard ended the turn") != std::string::npos);
    CHECK(eng2.history().back().role == wh::Role::Assistant && eng2.history().back().tool_calls.empty());
}

void test_wave1_max_rounds_graceful_wrapup() {
    std::cout << "[TEST W1.5] Last round of max_tool_rounds runs without tools and returns a summary...\n";
    TempDir td("w1_cap");
    write_exact(td.path / "n.txt", "0\n");
    auto edit = [](int i) {
        return wh::ToolCall{"e" + std::to_string(i), "edit_file",
                            R"({"path":"n.txt","target":")" + std::to_string(i) + R"(","replacement":")" +
                                std::to_string(i + 1) + R"("})"};
    };
    {
        auto mock = std::make_shared<SchemaCountingProvider>();
        mock->enqueue_tool_calls({edit(0)});
        mock->enqueue_tool_calls({edit(1)});
        mock->enqueue_text("Concluido: n.txt = 2. Falta: rodar os testes.");
        wh::AgentEngine eng(make_cfg(td.path), mock);
        const auto res = eng.run_turn("Incremente", {}, /*max_tool_rounds=*/2, /*preview_edits=*/false);
        CHECK(res.ok);
        CHECK(!res.hit_max_rounds);
        CHECK(res.assistant_text == "Concluido: n.txt = 2. Falta: rodar os testes.");
        CHECK(res.stop_reason == wh::TurnStopReason::MaxToolRounds);
        const auto& reqs = mock->recorded_requests();
        CHECK(reqs.size() == 3u && mock->schema_counts.size() == 3u);
        if (reqs.size() == 3u) {
            CHECK(mock->schema_counts[1] > 0u && mock->schema_counts[2] == 0u);
            CHECK(reqs[1].back().content.find("[MAKO:WRAP_UP]") == std::string::npos);
            CHECK(reqs[2].back().content.find("[MAKO:WRAP_UP]") != std::string::npos);
        }
    }
    // Empty final answer: the user gets the limit note, never a blank turn
    {
        write_exact(td.path / "n.txt", "0\n");
        auto mock = std::make_shared<SchemaCountingProvider>();
        mock->enqueue_tool_calls({edit(0)});
        mock->enqueue_text("");
        wh::AgentEngine eng(make_cfg(td.path), mock);
        const auto res = eng.run_turn("Incremente", {}, /*max_tool_rounds=*/1, /*preview_edits=*/false);
        CHECK(res.ok);
        CHECK(res.hit_max_rounds);
        CHECK(res.assistant_text.find("max tool rounds") != std::string::npos);
    }
}

void test_wave1_context_tokens_follow_server_down() {
    std::cout << "[TEST W1.6] CTX follows the server's token count down as well as up...\n";
    TempDir td("w1_ctx");
    auto mock = std::make_shared<wh::MockProvider>();
    wh::UsageStats big, small;
    big.prompt_tokens       = 50000;
    big.completion_tokens   = 100;
    small.prompt_tokens     = 900;
    small.completion_tokens = 50;
    mock->enqueue_text("um", "", big);
    mock->enqueue_text("dois", "", small);
    wh::AgentEngine eng(make_cfg(td.path), mock);
    CHECK(eng.run_turn("a").ok);
    CHECK(eng.cockpit().snapshot().ctx_used_tokens == 50100u);
    CHECK(eng.run_turn("b").ok);
    CHECK(eng.cockpit().snapshot().ctx_used_tokens == 950u);
}

// Never sends usage, like servers that ignore stream_options.include_usage.
class NoUsageProvider : public wh::MockProvider {
public:
    bool stream_chat(const std::vector<wh::Message>& messages,
                     const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
                     const wh::HarnessConfig& cfg,
                     const std::function<void(const wh::ProviderChunk&)>& on_chunk,
                     std::string& err_out) override {
        return wh::MockProvider::stream_chat(messages, tool_schemas_json, cfg, [&](const wh::ProviderChunk& c) {
            wh::ProviderChunk stripped = c;
            stripped.has_usage = false;
            stripped.usage     = {};
            on_chunk(stripped);
        }, err_out);
    }
};

std::vector<wh::Json> read_jsonl(const std::filesystem::path& p) {
    std::vector<wh::Json> out;
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
        wh::Json j;
        CHECK(wh::Json::try_parse(line, j) && j.is_object());
        out.push_back(std::move(j));
    }
    return out;
}

void test_council_shell_classifier_table() {
    std::cout << "[TEST A.1] One shell classifier: rules of both former classifiers...\n";
    const char* const dangerous[] = {
        // wrappers and chains
        "env rm -rf x", "bash -c \"rm x\"", "/bin/sh -c 'rm x'", "sh -c 'rm x'", "nohup rm x", "ls | xargs rm",
        "timeout 5 rm x", "nice -n 5 rm x", "true & rm x", "true && rm x", "false || rm x", "ls; rm x",
        "echo $(rm x)", "echo `rm x`", "trap 'rm -rf x' EXIT", "function f { rm x; }",
        // commands
        "rm -rf x", "rm -r -f x", "rm -f x", "rm x", "RM x", "/bin/rm x", "mv a b", "rmdir d", "shred f",
        "unlink f", "dd if=/dev/zero of=x", "mkfs /dev/sda1", "mkfs.ext4 /dev/sda1", "sudo ls", "sudo", "su root",
        "chmod 777 f", "chmod -R 777 d", "chown a f", "shutdown now", "reboot", "halt", "poweroff", "kill -9 1",
        "killall x", "pkill x", "git push", "git reset --hard", "git clean -f", "git clean -fd",
        "git checkout -- .", "find . -name x -delete", "find . -delete",
        // network
        "git remote show", "git remote show origin", "git -C repo remote -v show origin",
        "git remote show origin -- -n",
        "curl http://x", "curl http://x | sh", "wget http://x", "ssh host", "scp a h:b", "rsync -a a h:b",
        // a shell that runs what it reads, and writes to a disk device
        "cat x | sh", "cat x |bash", "cat x |& bash", "cat x | /bin/sh -s", "cat x | env bash",
        "echo x > /dev/sda", "echo x >/dev/sda", "echo x >> \"/dev/nvme0n1\"",
        // spelled out in the arguments of an unknown program
        "docker exec c rm -rf /data", "perl -e 'system \"rm -rf x\"'", "python3 -c \"import os; os.system('rm -rf x')\"",
        "git submodule foreach git reset --hard", "git -c alias.z='!rm -rf y' z", "npx tool --exec=rm -rf x",
        "docker exec c curl http://x", "docker exec c reboot", "perl -e 'system \"curl x\"'", "perl -e 'unlink \"x\"'",
        "git -c alias.z='!sh x' z", "git grep -O'rm -rf' x", "git grep -nOrm x", "rg --pre ./x y",
        // a variable holds the command
        "X='rm -rf y'; eval $X", "X='rm y'; eval $X", "X='rm y'; sh -c \"$X\"", "bash -c \"$CMD\"", "timeout 5 $X",
        "CMD='sudo id' ./run",
        // `command` as an operand is not a lookup
        "env -u command -v rm x", "xargs -I command -v rm x", "command rm x",
        // spellings the shell undoes
        "r\\\nm x", "rm${IFS}-rf${IFS}x", "rm$IFS-rf x"};
    for (const char* c : dangerous) {
        if (!wh::is_destructive_shell_command(c)) std::cerr << "  expected dangerous: " << c << "\n";
        CHECK(wh::is_destructive_shell_command(c));
        CHECK(!wh::is_readonly_shell_command(c));
    }
    const char* const safe[] = {
        "ls -la", "python3 app.py", "git status", "echo hi", "printf ok", "make -j2 test 2>&1 | tail -5",
        "git commit -m \"drop the rm -rf step\"", "grep -rn \"rm -rf\" src", "echo 'sudo is not needed'",
        "command -v curl", "if command -v curl >/dev/null; then echo yes; fi", "cat a | grep sh", "npm run build",
        "bash build.sh", "echo x > /dev/null", "ls 2>/dev/null", "git checkout main", "cat curl.txt", "make install",
        "command -v curl >/dev/null && echo yes", "which curl wget", "ls ssh src", "rg --pretty x", "git grep -eO x",
        "bash -c 'echo $HOME'", "python3 -c 'print(2+2)'", "FOO=1 make $T", "time ls $HOME", "X=1", "env FOO=1 make",
        "git -c user.name=x commit -m y",
        "gcc -o rm_tool rm_tool.c", "", "|", "| |", ">", "> /dev/", "git", "x="};
    for (const char* c : safe) {
        if (wh::is_destructive_shell_command(c)) std::cerr << "  expected safe: " << c << "\n";
        CHECK(!wh::is_destructive_shell_command(c));
    }
    for (const char* c : {"ls -la", "git status", "git remote show -n origin", "grep -rn \"rm -rf\" src"})
        CHECK(wh::is_readonly_shell_command(c));
    CHECK(!wh::is_readonly_shell_command("python3 app.py"));
}

void test_council_auto_fails_closed_without_approver() {
    std::cout << "[TEST A.2] AUTO without an approver blocks dangerous shell commands...\n";
    TempDir td("a_auto");
    wh::ToolRegistry reg(td.path.string());
    const auto victim = td.path / "victim";
    std::filesystem::create_directories(victim);
    write_exact(victim / "keep.txt", "keep\n");

    // AutoWorktree allows every run_command, so this proves the policy cannot undo the block.
    const wh::SafetyPolicy worktree(wh::SafetyMode::AutoWorktree, td.path.string());
    const wh::SafetyPolicy ask(wh::SafetyMode::AskWrites, td.path.string());
    const wh::ToolRegistry::ApprovalFn empty_fn;
    std::set<std::string> session_ok{"run_command"};  // a session-wide approval must not help either
    CHECK(worktree.check_tool("run_command").action == wh::HookAction::Allow);
    for (const wh::SafetyPolicy* policy : {&worktree, &ask, static_cast<const wh::SafetyPolicy*>(nullptr)}) {
        for (const wh::ToolRegistry::ApprovalFn* fn : {static_cast<const wh::ToolRegistry::ApprovalFn*>(nullptr), &empty_fn}) {
            for (const char* cmd : {"env rm -rf victim", "rm -r -f victim", "bash -c \"rm -rf victim\""}) {
                auto tr = reg.execute(shell_call("d", cmd), policy, nullptr, false, nullptr, fn, &session_ok,
                                      wh::AgentExecutionMode::Auto);
                CHECK(tr.exit_code == 3);
                CHECK(tr.output == std::string("Blocked dangerous shell command in headless AUTO mode "
                                               "(no interactive approver): ") + cmd);
                CHECK(std::filesystem::exists(victim / "keep.txt"));
            }
            auto ok = reg.execute(shell_call("s", "echo safe"), policy, nullptr, false, nullptr, fn, &session_ok,
                                  wh::AgentExecutionMode::Auto);
            CHECK(ok.exit_code == 0 && ok.output.find("safe") != std::string::npos);
        }
    }
    // With an approver the command is asked once, and runs when allowed
    int asked = 0;
    const wh::ToolRegistry::ApprovalFn allow = [&](const wh::ApprovalRequest& req) {
        ++asked;
        CHECK(req.mode_label == "AUTO");
        return wh::ApprovalDecision::AllowOnce;
    };
    auto tr = reg.execute(shell_call("a", "env rm -rf victim"), &worktree, nullptr, false, nullptr, &allow,
                          &session_ok, wh::AgentExecutionMode::Auto);
    CHECK(asked == 1 && tr.exit_code == 0);
    CHECK(!std::filesystem::exists(victim));
}

void test_council_no_usage_means_no_cache_hit() {
    std::cout << "[TEST A.3] A server without usage yields zero cached tokens and zero savings...\n";
    TempDir td("a_usage");
    const auto trace = td.path / "t.jsonl";
    auto mock = std::make_shared<NoUsageProvider>();
    mock->enqueue_text("um");
    mock->enqueue_text("dois");
    wh::AgentEngine eng(make_cfg(td.path), mock);
    eng.trace_exporter().enable(trace.string());
    CHECK(eng.run_turn("a").ok);
    CHECK(eng.run_turn("b").ok);
    CHECK(eng.guardian().frozen_token_count() > 0u); // the number that used to be reported as a hit
    const auto s = eng.cockpit().snapshot();
    CHECK(!s.usage_measured);
    CHECK(s.total_input_tokens > 0u);
    CHECK(s.total_cached_tokens == 0u);
    CHECK(s.cache_hit_pct == 0.0f);
    CHECK(s.tokens_saved_cache == 0u);
    CHECK(s.usd_saved_total == 0.0);
    const auto spans = read_jsonl(trace);
    CHECK(spans.size() == 2u);
    for (const auto& sp : spans) {
        CHECK(sp.get("gen_ai.usage.cache_read_input_tokens").as_int(-1) == 0);
        CHECK(sp.get("gen_ai.usage.input_tokens").as_int(0) > 0);
    }

    // The cockpit refuses a cache claim that comes with an estimate, and keeps a measured one
    wh::CockpitEngine ck;
    wh::UsageStats u;
    u.decode_tok_s = 42.0f;
    u.cached_tokens = 900;
    ck.record_turn_usage(u);
    CHECK(!ck.snapshot().usage_measured && ck.snapshot().cache_hit_pct == 0.0f);
    CHECK(ck.snapshot().total_cached_tokens == 0u && ck.snapshot().decode_tok_s == 42.0f);

    u.prompt_tokens = 1000;
    u.measured      = false;
    ck.record_turn_usage(u);
    CHECK(ck.snapshot().total_cached_tokens == 0u && ck.snapshot().usd_saved_total == 0.0);
    CHECK(!ck.snapshot().usage_measured);
    u.measured = true;
    ck.record_turn_usage(u);
    CHECK(ck.snapshot().total_cached_tokens == 900u && ck.snapshot().usage_measured);
}

void test_council_trace_covers_failed_and_limited_rounds() {
    std::cout << "[TEST A.4] Every LLM request leaves a span: error, round limit, unwritable path...\n";
    TempDir td("a_trace");
    const auto trace = td.path / "t.jsonl";
    std::string err;
    {
        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_error("HTTP 500: boom");
        wh::AgentEngine eng(make_cfg(td.path), mock);
        CHECK(eng.trace_exporter().enable_checked(trace.string(), err));
        const auto failed = eng.run_turn("a");
        CHECK(!failed.ok && failed.stop_reason == wh::TurnStopReason::Error);
        const auto spans = read_jsonl(trace);
        CHECK(spans.size() == 1u);
        if (!spans.empty()) {
            CHECK(!spans[0].get("ok").as_bool(true));
            CHECK(spans[0].get("status").as_str() == "ERROR");
            CHECK(spans[0].get("error").as_str() == "HTTP 500: boom");
        }
    }
    {
        std::filesystem::remove(trace);
        auto mock = std::make_shared<wh::MockProvider>();
        for (int i = 0; i < 6; ++i) mock->enqueue_tool_calls({shell_call("c" + std::to_string(i), "echo " + std::to_string(i))});
        wh::AgentEngine eng(make_cfg(td.path), mock);
        CHECK(eng.trace_exporter().enable_checked(trace.string(), err));
        (void)eng.run_turn("a", {}, /*max_tool_rounds=*/2);
        CHECK(mock->call_count() >= 3u);
        CHECK(read_jsonl(trace).size() == mock->call_count());
    }
    wh::JsonlTraceExporter ex;
    CHECK(!ex.enable_checked((td.path / "missing" / "t.jsonl").string(), err));
    CHECK(err.find("missing") != std::string::npos);
    CHECK(!ex.enable_checked(td.path.string(), err)); // a directory
    CHECK(!ex.is_enabled());
    CHECK(!std::filesystem::exists(td.path / "missing"));
}

void test_council_supervisor_evidence() {
    std::cout << "[TEST B.1] L5 uses executed commands and successful edits in order...\n";
    TempDir td("b_evidence");
    const std::string claim = "All tests pass and the bug is completely fixed!";
    auto mock = std::make_shared<wh::MockProvider>();
    auto cfg = make_cfg(td.path);
    cfg.resume_session_id = "evidence-session";
    wh::AgentEngine eng(cfg, mock);
    std::vector<std::string> alerts;
    wh::AgentTurnCallbacks cb;
    cb.on_log = [&](const std::string& line) {
        if (line.starts_with("[supervisor]")) alerts.push_back(line);
    };

    mock->enqueue_tool_calls({shell_call("failed", "exit 1")});
    mock->enqueue_text(claim);
    const auto failed = eng.run_turn("Check", cb);
    CHECK(failed.ok && failed.stop_reason == wh::TurnStopReason::Completed);
    CHECK(failed.supervisor_verdict.session_id == "evidence-session");
    CHECK(failed.supervisor_verdict.triggered_layer == wh::supervisor::SupervisorLayer::L5);
    CHECK(failed.supervisor_verdict.signal_code == "l5.hallucinated_test_pass.nonzero_exit");
    CHECK(failed.supervisor_alert.find("last_test_exit_code=1") != std::string::npos);
    CHECK(alerts.size() == 1 && alerts[0].find(failed.supervisor_alert) != std::string::npos);

    mock->enqueue_tool_calls({{"write", "write_file", R"({"path":"n.txt","content":"one"})"}});
    mock->enqueue_tool_calls({shell_call("green", "test -f n.txt")});
    mock->enqueue_tool_calls({{"edit", "edit_file", R"({"path":"n.txt","target":"one","replacement":"two"})"}});
    mock->enqueue_text(claim);
    const auto stale = eng.run_turn("Update", cb);
    CHECK(stale.ok && stale.tool_calls_executed == 3u && read_exact(td.path / "n.txt") == "two");
    CHECK(!stale.last_test_passed_after_edit);
    CHECK(stale.supervisor_verdict.signal_code == "l5.hallucinated_test_pass.stale_test");
    CHECK(stale.supervisor_alert.find("edited after") != std::string::npos);
    CHECK(alerts.size() == 2 && alerts.back().find(stale.supervisor_alert) != std::string::npos);

    // The same session must remember the stale result even on the next turn.
    mock->enqueue_text("The bug is fixed.");
    CHECK(eng.run_turn("Status?", cb).supervisor_verdict.signal_code == "l5.unverified_fix.no_post_edit_test");
    // Non-verification shell commands — including test words in arguments (`echo pytest`, `touch verify.tmp`)
    // and short-circuit/masking chains (`true || pytest`, `pytest || true`, `test -f n.txt ; true`) —
    // must NOT count as passing test evidence for L5.
    mock->enqueue_tool_calls({{"write2", "write_file", R"({"path":"n.txt","content":"three"})"}});
    mock->enqueue_tool_calls({shell_call("noop_touch", "touch verify.tmp")});
    mock->enqueue_tool_calls({shell_call("noop_echo", "echo pytest")});
    mock->enqueue_tool_calls({shell_call("noop_or_skip", "true || pytest")});
    mock->enqueue_tool_calls({shell_call("noop_or_mask", "false || true")});
    mock->enqueue_tool_calls({shell_call("noop_semi_mask", "test -f n.txt ; true")});
    mock->enqueue_text(claim);
    const auto non_verify = eng.run_turn("Touch, echo, and masked chains", cb);
    CHECK(!non_verify.last_test_passed_after_edit);
    CHECK(non_verify.supervisor_verdict.triggered_layer == wh::supervisor::SupervisorLayer::L5);
    CHECK(non_verify.supervisor_verdict.signal_code == "l5.hallucinated_test_pass.stale_test");

    mock->enqueue_tool_calls({shell_call("again", "test -f n.txt")});
    mock->enqueue_tool_calls({{"miss", "edit_file", R"({"path":"n.txt","target":"missing","replacement":"x"})"}});
    mock->enqueue_text(claim);
    const auto verified = eng.run_turn("Verify", cb);
    CHECK(verified.last_test_passed_after_edit);
    CHECK(verified.supervisor_alert.empty());
    CHECK(alerts.size() == 4);

    // A new session must forget the previous green test. L7 selects L4 but still reports L5.
    eng.config().resume_session_id = "other-session";
    mock->set_status_json(R"({"schema_version":1,"loop_stop_events":1})");
    mock->enqueue_text(claim, "", wh::UsageStats{100, 80, 10});
    const auto combined = eng.run_turn("Check", cb);
    CHECK(combined.supervisor_verdict.triggered_layer == wh::supervisor::SupervisorLayer::L4);
    CHECK(combined.supervisor_verdict.layers[4].code == "l5.hallucinated_test_pass.no_test_run");
    CHECK(combined.supervisor_alert.find("L5") != std::string::npos);
    CHECK(alerts.size() == 5 && alerts.back().find(combined.supervisor_alert) != std::string::npos);
    mock->enqueue_text("Next", "", wh::UsageStats{50, 30, 5});
    const auto next = eng.run_turn("Next", cb);
    CHECK(next.supervisor_verdict.features.l3_weighted_burn == 48.0); // 20 uncached + 0.1*30 + 5*5
    CHECK(next.supervisor_alert.empty());

    std::atomic<bool> cancel{true};
    cb.cancel_flag = &cancel;
    CHECK(eng.run_turn("Cancel", cb).stop_reason == wh::TurnStopReason::Cancelled);
}

void test_mid_turn_supervision() {
    std::cout << "[TEST D.1] Live supervision, next request, usage deltas and forced wrap-up...\n";
    TempDir td("mid_turn");
    write_exact(td.path / "a.txt", "alpha\n");
    write_exact(td.path / "b.txt", "beta\n");
    {
        auto mock = std::make_shared<wh::MockProvider>();
        mock->set_status_json(R"({"schema_version":1,"loop_stop_events":1})");
        mock->enqueue_tool_calls({{"first", "read_file", R"({"path":"a.txt"})"},
                                  {"last", "read_file", R"({"path":"b.txt"})"}},
                                 "All tests pass.", "", wh::UsageStats{100, 80, 10});
        mock->enqueue_tool_calls({shell_call("more", "echo more")}, "", "", wh::UsageStats{80, 70, 7});
        mock->enqueue_text("Only inspected the files.", "", wh::UsageStats{50, 30, 5});
        wh::AgentEngine eng(make_cfg(td.path), mock);
        wh::AgentTurnCallbacks cb;
        std::vector<std::string> live;
        cb.on_log = [&](const std::string& line) {
            if (!line.starts_with("[supervisor][mid-turn]")) return;
            // MockProvider records the request at stream_chat entry, before emitting any chunks.
            CHECK(mock->call_count() == 1u);
            CHECK(line.find("round=0") != std::string::npos);
            CHECK(line.find("l4.warpgrid_loop_stop") != std::string::npos);
            live.push_back(line);
        };
        const auto res = eng.run_turn("Inspect", cb);
        CHECK(res.ok && res.tool_calls_executed == 3u && mock->call_count() == 3u);
        CHECK(live.size() == 1 && live == res.mid_turn_supervisor_alerts);
        CHECK(!live.empty() && res.supervisor_alert == live.back());
        CHECK(res.supervisor_verdict.turn_index == 1u && eng.turn_index() == 1u);
        CHECK(!res.supervisor_verdict.layers[4].triggered);
        CHECK(res.supervisor_verdict.features.l3_weighted_burn == 48.0);
        // Uncached input + output across all three requests: 30 + 17 + 25, charged once.
        CHECK(res.supervisor_verdict.features.budget_ratio_tokens ==
              72.0 / eng.supervisor_funnel().config().max_total_tokens);
        if (mock->call_count() >= 2) {
            const auto& next = mock->recorded_requests()[1];
            CHECK(count_tool_messages_with(next, "[MAKO:SUPERVISOR]") == 1u);
            for (const auto& m : next) {
                if (m.role == wh::Role::Tool && m.content.find("[MAKO:SUPERVISOR]") != std::string::npos) {
                    CHECK(m.tool_call_id == "last" && m.content.find("beta") != std::string::npos);
                }
            }
        }
    }
    {
        auto mock = std::make_shared<SchemaCountingProvider>();
        mock->enqueue_tool_calls({{"bad1", "read_file", "{"}});
        mock->enqueue_tool_calls({{"bad2", "read_file", "{"}});
        mock->enqueue_text("Unable to inspect.");
        wh::AgentEngine eng(make_cfg(td.path), mock);
        const auto res = eng.run_turn("Inspect");
        CHECK(res.ok && res.stop_reason == wh::TurnStopReason::LoopGuardWrapup);
        CHECK(res.mid_turn_supervisor_alerts.size() == 2u);
        CHECK(mock->schema_counts.size() == 3u && mock->schema_counts[1] > 0 && mock->schema_counts[2] == 0);
        if (mock->call_count() == 3u) {
            CHECK(count_tool_messages_with(mock->recorded_requests()[1], "[MAKO:SUPERVISOR] l1.malformed_tool_json") == 1u);
            CHECK(count_tool_messages_with(mock->recorded_requests()[2], "[MAKO:SUPERVISOR] l1.malformed_tool_json") == 2u);
        }
    }
    {
        auto mock = std::make_shared<wh::MockProvider>();
        for (int i = 0; i < 3; ++i) {
            mock->enqueue_tool_calls({{std::to_string(i), "read_file", R"({"path":"a.txt"})"}});
        }
        mock->enqueue_text("All tests pass.");
        wh::AgentEngine eng(make_cfg(td.path), mock);
        const auto res = eng.run_turn("Inspect");
        CHECK(res.mid_turn_supervisor_alerts.size() == 1u);
        CHECK(mock->call_count() == 4u);
        if (mock->call_count() == 4u) {
            CHECK(count_tool_messages_with(mock->recorded_requests()[2], "[MAKO:SUPERVISOR]") == 0u);
            CHECK(count_tool_messages_with(mock->recorded_requests()[3], "[MAKO:SUPERVISOR] l2.repeat_tool_streak") == 1u);
        }
        CHECK(res.supervisor_verdict.signal_code == "l5.hallucinated_test_pass.no_test_run");
        CHECK(res.supervisor_alert.find("Supervisor L5") != std::string::npos);
    }
}

void test_council_identical_output_cutoff() {
    std::cout << "[TEST B.2] Identical-output cutoff, changing polls and raw result comparison...\n";
    TempDir td("b_loop");
    for (bool stubborn : {false, true}) {
        auto mock = std::make_shared<SchemaCountingProvider>();
        for (int i = 0; i < (stubborn ? 5 : 4); ++i) {
            mock->enqueue_tool_calls({shell_call(std::to_string(i), "echo still_checking")});
        }
        if (!stubborn) mock->enqueue_text("Still waiting.");
        wh::AgentEngine eng(make_cfg(td.path), mock);
        const auto res = eng.run_turn("Poll");
        CHECK(res.ok && !res.hit_max_rounds);
        CHECK(res.stop_reason == wh::TurnStopReason::LoopGuardWrapup);
        CHECK(res.tool_calls_executed == 4 && count_tool_messages_with(eng.history(), "still_checking") == 4);
        CHECK(mock->schema_counts.size() == 5 && mock->schema_counts.back() == 0u);
        CHECK(res.assistant_text.find(stubborn ? "Loop guard ended" : "Still waiting.") != std::string::npos);
    }
    {
        auto mock = std::make_shared<SchemaCountingProvider>();
        for (int i = 0; i < 10; ++i) mock->enqueue_tool_calls({shell_call(std::to_string(i), "cat poll.txt")});
        mock->enqueue_text("Finished polling.");
        wh::AgentEngine eng(make_cfg(td.path), mock);
        wh::AgentTurnCallbacks cb;
        cb.on_tool_start = [&](const wh::ToolCall& tc) { write_exact(td.path / "poll.txt", tc.id); };
        const auto res = eng.run_turn("Poll", cb);
        CHECK(res.ok && res.tool_calls_executed == 10);
        CHECK(res.stop_reason == wh::TurnStopReason::LoopGuardWrapup);
        CHECK(mock->schema_counts.size() == 11 && mock->schema_counts[9] > 0 && mock->schema_counts[10] == 0);
    }
    wh::LoopGuard guard;
    for (int i = 0; i < 7; ++i) {
        const wh::ToolCall tc{"r", "read_file", i % 2 ? R"({"path":"a","limit":2})" : R"({ "limit":2, "path":"a" })"};
        guard.observe_round({tc});
        guard.observe_result(tc, "same", i < 3 ? 1 : 0);
        CHECK(guard.identical_wrapup() == (i == 6));
    }
    const wh::ToolCall write{"w", "write_file", R"({"path":"a","content":"new"})"};
    guard.observe_round({write});
    guard.observe_result(write, "ok", 0);
    CHECK(!guard.identical_wrapup());
    const std::vector<wh::ToolCall> batch(4, wh::ToolCall{"r", "read_file", R"({"path":"a"})"});
    for (int round = 1; round <= 4; ++round) {
        guard.observe_round(batch);
        for (const auto& read : batch) guard.observe_result(read, "new", 0);
        CHECK(guard.identical_wrapup() == (round == 4));
    }
}

int main() {
    test_mid_turn_supervision();
    test_council_supervisor_evidence();
    test_council_identical_output_cutoff();
    test_council_shell_classifier_table();
    test_council_auto_fails_closed_without_approver();
    test_council_no_usage_means_no_cache_hit();
    test_council_trace_covers_failed_and_limited_rounds();
    test_wave1_turn2_wire_prefix_is_byte_identical();
    test_wave1_loop_guard_units();
    test_wave1_noop_guard_in_turn();
    test_wave1_readonly_grep_spin_forces_wrapup();
    test_wave1_max_rounds_graceful_wrapup();
    test_wave1_context_tokens_follow_server_down();
    test_real_disk_persistence_defaults();
    test_edit_file_unique_match_validation();
    test_preview_and_diff_acceptance();
    test_many_tool_rounds_and_round_limit();
    test_truncated_tool_call_explicit_error_and_max_tokens();
    test_multi_round_newline_separation();
    test_h2_diff_applied_unified_no_desync();
    test_h3_strict_tool_argument_validation();
    test_h4_dirfd_symlink_swap_and_cas_conflict();
    test_h6_h7_exact_tool_rounds_and_empty_truncation();
    test_h8_restore_history_preserves_zone1_and_sends_turns();
    test_warpgrid_repetition_loop_recovery();
    test_universal_skills_and_harness_tool_enforcement();

    std::printf("\n[P0-Disk-Tools] %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
