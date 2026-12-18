// Comprehensive unit & live read-only smoke tests for Workstream A1
// (AgenFK Native CLI Integration Layer: include/harness/agenfk.hpp).

#include "harness/agenfk.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace {

int g_tests_run    = 0;
int g_tests_passed = 0;
int g_tests_failed = 0;

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        ++g_tests_run;                                                                        \
        if (cond) {                                                                           \
            ++g_tests_passed;                                                                 \
        } else {                                                                              \
            ++g_tests_failed;                                                                 \
            std::fprintf(stderr, "[FAIL] %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__,      \
                         #cond);                                                              \
        }                                                                                     \
    } while (0)

struct RecordedCall {
    std::string              binary;
    std::vector<std::string> args;
    std::string              cwd;
    int                      timeout_ms = 0;
};

struct MockHarness {
    std::vector<RecordedCall>     calls;
    wh::IsolatedProcessResult     next_result;

    wh::AgenFkClient::ExecFn make_exec() {
        return [this](const std::string& binary,
                      const std::vector<std::string>& args,
                      const std::string& cwd,
                      int timeout_ms) -> wh::IsolatedProcessResult {
            calls.push_back(RecordedCall{binary, args, cwd, timeout_ms});
            return next_result;
        };
    }

    bool has_forbidden_update_status_call() const {
        for (const auto& c : calls) {
            if (wh::agenfk_detail::is_forbidden_status_mutation(c.args)) {
                return true;
            }
        }
        return false;
    }
};

// ============================================================================
// 1. list_projects JSON parsing (bare array, wrapped object, noise, errors)
// ============================================================================

void test_list_projects(MockHarness& mock) {
    wh::AgenFkClient client("/mock/bin/agenfk", mock.make_exec());
    CHECK(client.is_available());

    // 1a. Bare JSON array (matches real `agenfk list-projects --json`)
    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = R"([
      {
        "id": "ef5f9e00-b80d-4f9a-9a82-846479156f2d",
        "name": "agenfkplus",
        "description": "Dogfooding board",
        "projectRoot": "/home/pin/projects/agenfk",
        "verifyCommand": "npm run build && npm test",
        "flowId": "915627c2-cf90-4a9f-9942-16d586a5a710"
      },
      {
        "id": "87b84258-39d4-4b3b-98fc-db11cd2d5455",
        "name": "letsmeet",
        "description": "Meeting scheduler",
        "projectRoot": "/home/pin/projects/letsmeet",
        "verifyCommand": "pnpm ci:local",
        "flowId": "8f5628d2-0c91-414c-8d7a-48ea81f51549"
      }
    ])";

    std::string err = "stale-error";
    auto projects = client.list_projects(&err);
    CHECK(err.empty());
    CHECK(projects.size() == 2);
    CHECK(projects[0].id == "ef5f9e00-b80d-4f9a-9a82-846479156f2d");
    CHECK(projects[0].name == "agenfkplus");
    CHECK(projects[0].description == "Dogfooding board");
    CHECK(projects[0].project_root == "/home/pin/projects/agenfk");
    CHECK(projects[0].verify_command == "npm run build && npm test");
    CHECK(projects[0].flow_id == "915627c2-cf90-4a9f-9942-16d586a5a710");
    CHECK(projects[1].name == "letsmeet");
    CHECK(projects[1].verify_command == "pnpm ci:local");

    CHECK(!mock.calls.empty());
    CHECK(mock.calls.back().args.size() == 2);
    CHECK(mock.calls.back().args[0] == "list-projects");
    CHECK(mock.calls.back().args[1] == "--json");
    CHECK(mock.calls.back().timeout_ms > 0 && mock.calls.back().timeout_ms <= 5000);

    // 1b. Wrapped JSON object {"projects":[...]} with snake_case fields
    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = R"({
      "projects": [
        {
          "id": "proj-wrapped-1",
          "name": "warp-harness",
          "description": "Local C++20 harness",
          "project_root": "/home/pin/projects/warp-harness",
          "verify_command": "make test",
          "flow_id": "flow-default"
        }
      ]
    })";
    auto wrapped = client.list_projects(&err);
    CHECK(err.empty());
    CHECK(wrapped.size() == 1);
    CHECK(wrapped[0].id == "proj-wrapped-1");
    CHECK(wrapped[0].project_root == "/home/pin/projects/warp-harness");
    CHECK(wrapped[0].verify_command == "make test");
    CHECK(wrapped[0].flow_id == "flow-default");

    // 1c. Noisy prefix before JSON array
    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = "Notice: server warmed up\n[{\"id\":\"p3\",\"name\":\"demo\"}]\n";
    auto noisy = client.list_projects(&err);
    CHECK(err.empty());
    CHECK(noisy.size() == 1);
    CHECK(noisy[0].id == "p3");

    // 1d. Malformed JSON sets error
    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = "{not valid json";
    auto bad = client.list_projects(&err);
    CHECK(bad.empty());
    CHECK(!err.empty());

    // 1e. Non-zero exit propagates stderr
    mock.next_result = {};
    mock.next_result.exit_code = 1;
    mock.next_result.stderr_data = "  AgenFK server unreachable  \n";
    auto failed = client.list_projects(&err);
    CHECK(failed.empty());
    CHECK(err == "AgenFK server unreachable");
}

// ============================================================================
// 2. current_project
// ============================================================================

void test_current_project(MockHarness& mock) {
    wh::AgenFkClient client("/mock/bin/agenfk", mock.make_exec());

    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = "  ef5f9e00-b80d-4f9a-9a82-846479156f2d \r\n";

    std::string err;
    const std::string pid = client.current_project("/home/pin/projects/agenfk", &err);
    CHECK(err.empty());
    CHECK(pid == "ef5f9e00-b80d-4f9a-9a82-846479156f2d");
    CHECK(mock.calls.back().cwd == "/home/pin/projects/agenfk");
    CHECK(mock.calls.back().args.size() == 1);
    CHECK(mock.calls.back().args[0] == "current-project");

    // Empty output -> ""
    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = "   \n";
    CHECK(client.current_project("/tmp", &err).empty());
    CHECK(err.empty());

    // Non-zero exit -> "" + err_out
    mock.next_result = {};
    mock.next_result.exit_code = 1;
    mock.next_result.stderr_data = "no .agenfk/project.json found\n";
    CHECK(client.current_project("/tmp", &err).empty());
    CHECK(err == "no .agenfk/project.json found");
}

// ============================================================================
// 3. list_items (active_only true/false, shortId derivation, jiraItem variants)
// ============================================================================

void test_list_items(MockHarness& mock) {
    wh::AgenFkClient client("/mock/bin/agenfk", mock.make_exec());

    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = R"([
      {
        "id": "7d83c768-7717-4f34-8cb8-c5f0a6a6ab64",
        "projectId": "ef5f9e00-b80d-4f9a-9a82-846479156f2d",
        "type": "STORY",
        "title": "Phase A — Bootstrap",
        "status": "IN_PROGRESS",
        "branchName": "feature/7d83c768_phase-a",
        "description": "Bootstrap story details",
        "jiraItem": "CGLAB-163"
      },
      {
        "id": "abcdef12-9999-4000-8000-1234567890ab",
        "shortId": "CUSTOM99",
        "project_id": "ef5f9e00-b80d-4f9a-9a82-846479156f2d",
        "type": "TASK",
        "title": "Implement CLI client",
        "status": "REVIEW",
        "branch_name": "feat/cli-client",
        "description": "Pure C++20 CLI wrapper",
        "jiraItem": {"key": "CGLAB-200"}
      }
    ])";

    std::string err;
    auto active_items = client.list_items("ef5f9e00-b80d-4f9a-9a82-846479156f2d", true, &err);
    CHECK(err.empty());
    CHECK(active_items.size() == 2);

    // Item 0: derived 8-char short_id
    CHECK(active_items[0].id == "7d83c768-7717-4f34-8cb8-c5f0a6a6ab64");
    CHECK(active_items[0].short_id == "7d83c768");
    CHECK(active_items[0].type == "STORY");
    CHECK(active_items[0].title == "Phase A — Bootstrap");
    CHECK(active_items[0].status == "IN_PROGRESS");
    CHECK(active_items[0].branch_name == "feature/7d83c768_phase-a");
    CHECK(active_items[0].project_id == "ef5f9e00-b80d-4f9a-9a82-846479156f2d");
    CHECK(active_items[0].description == "Bootstrap story details");
    CHECK(active_items[0].jira_item == "CGLAB-163");

    // Item 1: explicit shortId & object jiraItem
    CHECK(active_items[1].short_id == "CUSTOM99");
    CHECK(active_items[1].branch_name == "feat/cli-client");
    CHECK(active_items[1].jira_item == "CGLAB-200");

    // Verify exact CLI arguments with --active
    const auto& args_active = mock.calls.back().args;
    CHECK(args_active.size() == 5);
    CHECK(args_active[0] == "list");
    CHECK(args_active[1] == "--project");
    CHECK(args_active[2] == "ef5f9e00-b80d-4f9a-9a82-846479156f2d");
    CHECK(args_active[3] == "--active");
    CHECK(args_active[4] == "--json");

    // active_only = false + wrapped {"items":[...]}
    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = R"({"items":[{"id":"12345","type":"BUG","title":"Short ID bug","status":"TODO"}]})";
    auto all_items = client.list_items("proj-1", false, &err);
    CHECK(err.empty());
    CHECK(all_items.size() == 1);
    CHECK(all_items[0].short_id == "12345"); // id shorter than 8 chars
    const auto& args_all = mock.calls.back().args;
    CHECK(args_all.size() == 4);
    CHECK(args_all[0] == "list");
    CHECK(args_all[1] == "--project");
    CHECK(args_all[2] == "proj-1");
    CHECK(args_all[3] == "--json");
}

// ============================================================================
// 4. get_flow
// ============================================================================

void test_get_flow(MockHarness& mock) {
    wh::AgenFkClient client("/mock/bin/agenfk", mock.make_exec());

    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = R"({
      "id": "915627c2-cf90-4a9f-9942-16d586a5a710",
      "name": "agenfkplus-risco",
      "steps": [
        {"name": "TODO", "label": "To Do", "order": 0},
        {"name": "IN_PROGRESS", "label": "In progress", "order": 1, "exitCriteria": "Build and unit tests green"},
        {"name": "REVIEW", "order": 2, "exit_criteria": "Cross-model review clean"},
        {"name": "DONE", "label": "Done", "order": 3}
      ]
    })";

    std::string err;
    auto steps = client.get_flow("proj-flow-1", &err);
    CHECK(err.empty());
    CHECK(steps.size() == 4);
    CHECK(steps[0].name == "TODO");
    CHECK(steps[0].label == "To Do");
    CHECK(steps[0].exit_criteria.empty());
    CHECK(steps[1].name == "IN_PROGRESS");
    CHECK(steps[1].exit_criteria == "Build and unit tests green");
    CHECK(steps[2].name == "REVIEW");
    CHECK(steps[2].label == "REVIEW"); // fallback to name
    CHECK(steps[2].exit_criteria == "Cross-model review clean");
    CHECK(steps[3].name == "DONE");

    const auto& args = mock.calls.back().args;
    CHECK(args.size() == 5);
    CHECK(args[0] == "flow");
    CHECK(args[1] == "show");
    CHECK(args[2] == "--project");
    CHECK(args[3] == "proj-flow-1");
    CHECK(args[4] == "--json");

    // Bare array fallback
    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = R"([{"name":"TODO","label":"Backlog"}])";
    auto bare_steps = client.get_flow("proj-flow-1", &err);
    CHECK(err.empty());
    CHECK(bare_steps.size() == 1);
    CHECK(bare_steps[0].label == "Backlog");
}

// ============================================================================
// 5. Actions: gatekeeper, verify_item, comment_item, create_item, open_ui
// ============================================================================

void test_actions(MockHarness& mock) {
    wh::AgenFkClient client("/mock/bin/agenfk", mock.make_exec());

    // 5a. gatekeeper (allowed)
    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = "ALLOWED: item 7d83c768 is IN_PROGRESS on branch feat/a1\n";
    auto gk = client.gatekeeper("7d83c768", "implement agenfk.hpp", "/repo");
    CHECK(gk.ok);
    CHECK(gk.exit_code == 0);
    CHECK(gk.message == "ALLOWED: item 7d83c768 is IN_PROGRESS on branch feat/a1");
    CHECK(gk.raw_stdout.find("ALLOWED") != std::string::npos);
    CHECK(mock.calls.back().cwd == "/repo");
    CHECK(mock.calls.back().args == std::vector<std::string>(
              {"gatekeeper", "--intent", "implement agenfk.hpp", "--item-id", "7d83c768"}));

    // gatekeeper empty intent guard
    const size_t calls_before = mock.calls.size();
    auto gk_empty = client.gatekeeper("7d83c768", "", "/repo");
    CHECK(!gk_empty.ok);
    CHECK(mock.calls.size() == calls_before);

    // 5b. verify_item (ONLY legal way to advance forward!)
    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = "Verified and advanced 7d83c768 -> REVIEW\n";
    auto ver = client.verify_item("7d83c768", "make test-a1 passed (0 warnings)", "/repo");
    CHECK(ver.ok);
    CHECK(ver.exit_code == 0);
    CHECK(ver.message == "Verified and advanced 7d83c768 -> REVIEW");
    CHECK(mock.calls.back().cwd == "/repo");
    CHECK(mock.calls.back().args == std::vector<std::string>(
              {"verify", "7d83c768", "--evidence", "make test-a1 passed (0 warnings)"}));

    // verify_item validation guards
    CHECK(!client.verify_item("", "evidence").ok);
    CHECK(!client.verify_item("7d83c768", "").ok);

    // 5c. comment_item
    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = "Comment added\n";
    auto cmt = client.comment_item("7d83c768", "Review notes attached", "/repo");
    CHECK(cmt.ok);
    CHECK(cmt.message == "Comment added");
    CHECK(mock.calls.back().args == std::vector<std::string>(
              {"comment", "7d83c768", "Review notes attached"}));
    CHECK(!client.comment_item("", "hi").ok);
    CHECK(!client.comment_item("7d83c768", "").ok);

    // 5d. create_item
    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = "Created TASK 11223344: Add tests\n";
    auto crt = client.create_item("proj-1", "task", "Add tests", "/repo");
    CHECK(crt.ok);
    CHECK(crt.message == "Created TASK 11223344: Add tests");
    CHECK(mock.calls.back().args == std::vector<std::string>(
              {"create", "task", "Add tests", "--project", "proj-1"}));
    CHECK(!client.create_item("proj-1", "", "Add tests").ok);
    CHECK(!client.create_item("proj-1", "task", "").ok);

    // 5e. open_ui (without & with item_id, short timeout)
    mock.next_result = {};
    mock.next_result.exit_code = 0;
    mock.next_result.stdout_data = "Dashboard opened\n";
    auto ui1 = client.open_ui();
    CHECK(ui1.ok);
    CHECK(mock.calls.back().args == std::vector<std::string>({"ui"}));
    CHECK(mock.calls.back().timeout_ms <= wh::AgenFkClient::kUiTimeoutMs);

    auto ui2 = client.open_ui("7d83c768");
    CHECK(ui2.ok);
    CHECK(mock.calls.back().args == std::vector<std::string>({"ui", "--open", "7d83c768"}));
    CHECK(mock.calls.back().timeout_ms <= wh::AgenFkClient::kUiTimeoutMs);
}

// ============================================================================
// 6. build_card_prompt
// ============================================================================

void test_build_card_prompt() {
    wh::AgenFkItem item;
    item.id = "7d83c768-7717-4f34-8cb8-c5f0a6a6ab64";
    item.type = "TASK";
    item.title = "Integrate AgenFK CLI";
    item.status = "IN_PROGRESS";
    item.branch_name = "feature/a1-agenfk";
    item.jira_item = "CGLAB-42";
    item.description = "Build pure C++20 wrapper around agenfk CLI.";

    const std::string p1 = wh::build_card_prompt(item, "ALLOWED: active work confirmed");
    const std::string p2 = wh::AgenFkClient::build_card_prompt(item, "ALLOWED: active work confirmed");
    CHECK(p1 == p2);
    CHECK(p1.find("[AgenFK TASK 7d83c768] Integrate AgenFK CLI") != std::string::npos);
    CHECK(p1.find("ID: 7d83c768-7717-4f34-8cb8-c5f0a6a6ab64") != std::string::npos);
    CHECK(p1.find("Status: IN_PROGRESS") != std::string::npos);
    CHECK(p1.find("Branch: feature/a1-agenfk") != std::string::npos);
    CHECK(p1.find("Jira: CGLAB-42") != std::string::npos);
    CHECK(p1.find("Context: Build pure C++20 wrapper around agenfk CLI.") != std::string::npos);
    CHECK(p1.find("Gatekeeper: ALLOWED: active work confirmed") != std::string::npos);
    CHECK(p1.find("agenfk verify 7d83c768-7717-4f34-8cb8-c5f0a6a6ab64 --evidence") != std::string::npos);

    // Token-efficiency truncation check on huge description
    wh::AgenFkItem long_item = item;
    long_item.description = std::string(1500, 'x');
    const std::string p_long = wh::build_card_prompt(long_item);
    CHECK(p_long.size() < 1100);
    CHECK(p_long.find("...") != std::string::npos);
}

// ============================================================================
// 7. Missing binary, timeout bounds & safeguard verification
// ============================================================================

void test_errors_timeouts_and_safeguards(MockHarness& mock) {
    // 7a. Missing binary (empty path)
    wh::AgenFkClient missing_empty("", mock.make_exec());
    CHECK(!missing_empty.is_available());
    const size_t calls_before = mock.calls.size();
    std::string err;
    CHECK(missing_empty.list_projects(&err).empty());
    CHECK(!err.empty());
    CHECK(missing_empty.current_project(".", &err).empty());
    CHECK(!err.empty());
    CHECK(missing_empty.list_items("p1", true, &err).empty());
    CHECK(!err.empty());
    CHECK(missing_empty.get_flow("p1", &err).empty());
    CHECK(!err.empty());
    CHECK(!missing_empty.gatekeeper("id", "intent").ok);
    CHECK(!missing_empty.verify_item("id", "ev").ok);
    CHECK(!missing_empty.comment_item("id", "txt").ok);
    CHECK(!missing_empty.create_item("p1", "task", "t").ok);
    CHECK(!missing_empty.open_ui().ok);
    CHECK(mock.calls.size() == calls_before); // Never attempted execution

    // 7b. Missing real binary path (no mock ExecFn)
    wh::AgenFkClient missing_real("/nonexistent/path/to/agenfk-does-not-exist");
    CHECK(!missing_real.is_available());
    auto res_missing = missing_real.verify_item("id1", "ev1");
    CHECK(!res_missing.ok);
    CHECK(!res_missing.message.empty());

    // 7c. Timeout clamping <= 5000 ms
    wh::AgenFkClient bounded("/mock/bin/agenfk", mock.make_exec(), 999999);
    CHECK(bounded.timeout_ms() == 5000);
    bounded.set_timeout_ms(10);
    CHECK(bounded.timeout_ms() == 100);
    bounded.set_timeout_ms(12000);
    CHECK(bounded.timeout_ms() == 5000);

    // 7d. Timed-out subprocess handling
    mock.next_result = {};
    mock.next_result.timed_out = true;
    mock.next_result.exit_code = -1;
    mock.next_result.error = "process timed out after 5000 ms";
    auto to_res = bounded.gatekeeper("id1", "check timeout");
    CHECK(!to_res.ok);
    CHECK(to_res.message.find("timed out") != std::string::npos);

    // 7e. Safeguard check: zero `update --status` calls in entire test suite
    CHECK(!mock.has_forbidden_update_status_call());
    CHECK(wh::agenfk_detail::is_forbidden_status_mutation({"update", "123", "--status", "DONE"}));
    CHECK(wh::agenfk_detail::is_forbidden_status_mutation({"update", "123", "--status=REVIEW"}));
    CHECK(!wh::agenfk_detail::is_forbidden_status_mutation({"verify", "123", "--evidence", "tests green"}));
    CHECK(!wh::agenfk_detail::is_forbidden_status_mutation({"list", "--status", "TODO", "--json"}));
}

// ============================================================================
// 8. scan_local_project_dirs
// ============================================================================

void test_scan_local_project_dirs() {
    namespace fs = std::filesystem;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
#if !defined(_WIN32)
    const std::string tag = "wh_test_a1_" + std::to_string(::getpid()) + "_" + std::to_string(stamp);
#else
    const std::string tag = "wh_test_a1_" + std::to_string(stamp);
#endif
    const fs::path tmp_root = fs::temp_directory_path() / tag;

    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(tmp_root / "zeta-app", ec);
    fs::create_directories(tmp_root / "alpha-app", ec);
    fs::create_directories(tmp_root / "middle-app" / "nested-child", ec);
    fs::create_directories(tmp_root / ".hidden-dir", ec);
    fs::create_directories(tmp_root / ".git", ec);
    {
        std::ofstream f(tmp_root / "README.md");
        f << "not a directory\n";
    }

    const auto found = wh::scan_local_project_dirs(tmp_root.string());
    CHECK(found.size() == 3);
    if (found.size() == 3) {
        CHECK(found[0].first == "alpha-app");
        CHECK(found[0].second == (tmp_root / "alpha-app").string());
        CHECK(found[1].first == "middle-app");
        CHECK(found[1].second == (tmp_root / "middle-app").string());
        CHECK(found[2].first == "zeta-app");
        CHECK(found[2].second == (tmp_root / "zeta-app").string());
    }

    // Regular file passed as root_dir -> empty, no crash
    CHECK(wh::scan_local_project_dirs((tmp_root / "README.md").string()).empty());

    // Non-existent path -> empty, no crash
    CHECK(wh::scan_local_project_dirs((tmp_root / "does-not-exist").string()).empty());

    fs::remove_all(tmp_root, ec);
}

// ============================================================================
// 9. Live read-only smoke test against real `agenfk list-projects --json`
// ============================================================================

void test_live_readonly_smoke() {
    wh::AgenFkClient live_client;
    if (!live_client.is_available()) {
        std::printf("[INFO] agenfk binary not in PATH; skipping live smoke test.\n");
        return;
    }

    std::string err;
    const auto projects = live_client.list_projects(&err);
    if (err.empty()) {
        // Server responded cleanly with valid JSON array
        std::printf("[INFO] Live read-only agenfk smoke test: %zu project(s) parsed cleanly.\n",
                    projects.size());
        for (const auto& p : projects) {
            CHECK(!p.id.empty() || !p.name.empty());
        }
        CHECK(true);
    } else {
        // Binary exists, server may simply be offline — ensure graceful error handling
        std::printf("[INFO] Live read-only agenfk smoke test (server offline/unreachable): %s\n",
                    err.c_str());
        CHECK(!err.empty());
    }
}

} // namespace

int main() {
    MockHarness mock;

    test_list_projects(mock);
    test_current_project(mock);
    test_list_items(mock);
    test_get_flow(mock);
    test_actions(mock);
    test_build_card_prompt();
    test_errors_timeouts_and_safeguards(mock);
    test_scan_local_project_dirs();
    test_live_readonly_smoke();

    std::printf("[test_a1_agenfk] %d/%d checks passed (%d failed)\n",
                g_tests_passed, g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
