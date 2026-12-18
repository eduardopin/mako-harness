// Sprint P1 Track C verification suite:
//   1. Parallel .gitignore-aware Search (rg fast-path + native C++20 multithreaded fallback)
//   2. PTY Background Shell Manager (interactive stdin/stdout polling, kill_job, destructor zero-orphans)
//   3. Parallel Read-Only Tool Calls in AgentEngine::run_turn (concurrent read-only batch in exact order,
//      strict sequential execution for mutating tools)
//   4. Real Isolated Worktree Subagent Runner (detached worktree, edit isolation, diff stat, cleanup,
//      and run_parallel up to 3 concurrent isolated subagents)

#include "harness/agent_loop.hpp"
#include "harness/parallel_search.hpp"
#include "harness/provider.hpp"
#include "harness/pty_shell.hpp"
#include "harness/worktree_subagent.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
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
               ("mako_p1c_" + tag + "_" + std::to_string(::getpid()) + "_" +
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

int run_git_cmd(const std::vector<std::string>& args, std::string* out_text = nullptr) {
    int pfd[2] = {-1, -1};
    if (::pipe(pfd) != 0) return -1;
    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pfd[0]);
        ::close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        ::close(pfd[0]);
        ::dup2(pfd[1], STDOUT_FILENO);
        ::dup2(pfd[1], STDERR_FILENO);
        ::close(pfd[1]);
        // Scrub GIT_* in test helper too so outer git hooks/worktrees don't interfere
        ::unsetenv("GIT_DIR");
        ::unsetenv("GIT_WORK_TREE");
        ::unsetenv("GIT_INDEX_FILE");
        ::unsetenv("GIT_COMMON_DIR");
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>("git"));
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execvp("git", argv.data());
        _exit(127);
    }
    ::close(pfd[1]);
    std::string out;
    char buf[2048];
    while (true) {
        ssize_t n = ::read(pfd[0], buf, sizeof(buf));
        if (n > 0) out.append(buf, static_cast<size_t>(n));
        else if (n == 0) break;
        else if (errno != EINTR) break;
    }
    ::close(pfd[0]);
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (out_text) *out_text = out;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// ============================================================================
// 1. Parallel .gitignore-aware Search
// ============================================================================
void test_parallel_gitignore_search() {
    std::cout << "[TEST 1] Parallel .gitignore-aware search (root + nested .gitignore, binary skip, multithreaded, regex, icase)...\n";

    // Glob matcher sanity checks
    CHECK(wh::glob_match_path("*.log", "debug.log"));
    CHECK(!wh::glob_match_path("*.log", "dir/debug.log"));
    CHECK(wh::glob_match_path("**/cache/*.txt", "a/b/cache/x.txt"));
    CHECK(wh::glob_match_path("**/cache/*.txt", "cache/x.txt"));
    CHECK(wh::glob_match_path("file_?.cpp", "file_1.cpp"));
    CHECK(!wh::glob_match_path("file_?.cpp", "file_12.cpp"));

    TempDir td("search");

    // Root .gitignore with comments, wildcards, negation, dir trailing slash, and **
    write_exact(td.path / ".gitignore",
                "# Ignore logs except important.log\n"
                "*.log\n"
                "!important.log\n"
                "ignored_dir/\n"
                "**/deep_skip/\n");

    // Ignored files & dirs containing NEEDLE_TOKEN
    write_exact(td.path / "app.log", "NEEDLE_TOKEN should be ignored by *.log\n");
    write_exact(td.path / "important.log", "NEEDLE_TOKEN rescued by !important.log\n");
    write_exact(td.path / "ignored_dir/inside.cpp", "NEEDLE_TOKEN inside ignored_dir\n");
    write_exact(td.path / "a/b/deep_skip/x.cpp", "NEEDLE_TOKEN inside deep_skip\n");

    // Hardcoded skipped directories
    write_exact(td.path / ".git/config", "NEEDLE_TOKEN inside .git\n");
    write_exact(td.path / "build/out.txt", "NEEDLE_TOKEN inside build\n");
    write_exact(td.path / "node_modules/pkg/index.js", "NEEDLE_TOKEN inside node_modules\n");

    // Nested .gitignore
    write_exact(td.path / "sub/.gitignore",
                "# Nested rules\n"
                "secret.txt\n"
                "nested_ignored/\n");
    write_exact(td.path / "sub/secret.txt", "NEEDLE_TOKEN secret ignored\n");
    write_exact(td.path / "sub/nested_ignored/foo.cpp", "NEEDLE_TOKEN nested dir ignored\n");
    write_exact(td.path / "sub/visible.cpp", "line1\nmatch needle_token lower\nitem_777\n");

    // Binary file with NUL bytes in first 4 KiB
    std::string bin_data("BIN\0HEADER\0NEEDLE_TOKEN\0END", 27);
    write_exact(td.path / "binary.dat", bin_data);

    // 20 source files containing NEEDLE_TOKEN and regex tokens
    for (int i = 0; i < 20; ++i) {
        char fname[64];
        std::snprintf(fname, sizeof(fname), "src/file_%02d.cpp", i);
        std::ostringstream oss;
        oss << "// File " << i << "\n";
        oss << "const char* tag = \"NEEDLE_TOKEN\";\n";
        oss << "int item_" << (100 + i) << " = " << i << ";\n";
        write_exact(td.path / fname, oss.str());
    }

    // 1a. Native C++20 multithreaded exact search (prefer_rg = false)
    wh::SearchOptions opts;
    opts.query          = "NEEDLE_TOKEN";
    opts.regex          = false;
    opts.case_sensitive = true;
    opts.threads        = 4;
    opts.prefer_rg      = false;

    auto rep1 = wh::parallel_search(td.path.string(), opts);
    auto rep2 = wh::parallel_search(td.path.string(), opts);

    CHECK(!rep1.used_rg);
    CHECK(!rep1.truncated);
    CHECK(rep1.files_scanned >= 21u);
    // Expected: important.log + 20 src/file_XX.cpp = 21 matches
    CHECK(rep1.matches.size() == 21u);
    CHECK(rep1.matches.size() == rep2.matches.size());

    // Verify deterministic sorted order (rel_path, line, col) and zero ignored/binary hits
    for (size_t i = 0; i < rep1.matches.size(); ++i) {
        const auto& m = rep1.matches[i];
        CHECK(m.rel_path.find("app.log") == std::string::npos);
        CHECK(m.rel_path.find("ignored_dir") == std::string::npos);
        CHECK(m.rel_path.find("deep_skip") == std::string::npos);
        CHECK(m.rel_path.find("secret.txt") == std::string::npos);
        CHECK(m.rel_path.find("nested_ignored") == std::string::npos);
        CHECK(m.rel_path.find("binary.dat") == std::string::npos);
        CHECK(m.rel_path.find(".git") == std::string::npos);
        CHECK(m.rel_path.find("build/") == std::string::npos);
        CHECK(m.rel_path.find("node_modules") == std::string::npos);

        // Identical across repeated multithreaded runs
        CHECK(m.rel_path == rep2.matches[i].rel_path);
        CHECK(m.line == rep2.matches[i].line);
        CHECK(m.col == rep2.matches[i].col);

        if (i > 0) {
            const auto& prev = rep1.matches[i - 1];
            const bool ordered = (prev.rel_path < m.rel_path) ||
                                 (prev.rel_path == m.rel_path && prev.line < m.line) ||
                                 (prev.rel_path == m.rel_path && prev.line == m.line && prev.col <= m.col);
            CHECK(ordered);
        }
    }
    CHECK(!rep1.matches.empty() && rep1.matches.front().rel_path == "important.log");
    CHECK(rep1.matches.back().rel_path == "src/file_19.cpp");

    // 1b. Case-insensitive search picks up `needle_token` in sub/visible.cpp too (21 + 1 = 22)
    wh::SearchOptions icase_opts = opts;
    icase_opts.case_sensitive = false;
    auto icase_rep = wh::parallel_search(td.path.string(), icase_opts);
    CHECK(icase_rep.matches.size() == 22u);

    // 1c. Regex search + glob_filter
    wh::SearchOptions re_opts;
    re_opts.query          = "item_[0-9]{3}";
    re_opts.regex          = true;
    re_opts.case_sensitive = true;
    re_opts.glob_filter    = "*.cpp";
    re_opts.prefer_rg      = false;
    auto re_rep = wh::parallel_search(td.path.string(), re_opts);
    // 20 in src/file_XX.cpp + 1 in sub/visible.cpp = 21
    CHECK(re_rep.matches.size() == 21u);

    // 1d. max_results truncation
    wh::SearchOptions trunc_opts = opts;
    trunc_opts.max_results = 5;
    auto trunc_rep = wh::parallel_search(td.path.string(), trunc_opts);
    CHECK(trunc_rep.matches.size() == 5u);
    CHECK(trunc_rep.truncated);

    // 1e. prefer_rg = true path (uses rg if installed, otherwise cleanly falls back to native)
    wh::SearchOptions auto_opts = opts;
    auto_opts.prefer_rg = true;
    auto auto_rep = wh::parallel_search(td.path.string(), auto_opts);
    CHECK(auto_rep.matches.size() == 21u);
}

// ============================================================================
// 2. PTY Background Shell Manager
// ============================================================================
void test_pty_background_shell() {
    std::cout << "[TEST 2] PTY Background Shell (interactive stdin/stdout, exit code 0, kill_job, zero-orphan destructor)...\n";
    TempDir td("pty");

    {
        wh::PtyShellManager mgr;
        std::string err;

        // 2a. Interactive shell job: echo READY; read line; echo GOT:$line; exit 0
        std::string job1 = mgr.start_job("echo READY; read line; echo GOT:$line; exit 0", td.path.string(), &err);
        CHECK(job1 == "bg_1");
        CHECK(err.empty());

        std::string acc;
        bool running = true;
        int exit_code = -1;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            std::string delta;
            CHECK(mgr.poll_job(job1, delta, running, exit_code));
            acc += delta;
            if (acc.find("READY") != std::string::npos) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        CHECK(acc.find("READY") != std::string::npos);
        CHECK(running);

        // Send interactive input
        CHECK(mgr.send_input(job1, "hello\n"));

        // Poll until GOT:hello and clean exit_code == 0
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            std::string delta;
            CHECK(mgr.poll_job(job1, delta, running, exit_code));
            acc += delta;
            if (!running) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        CHECK(acc.find("GOT:hello") != std::string::npos);
        CHECK(!running);
        CHECK(exit_code == 0);

        // 2b. Start a sleeping background job and kill it cleanly
        std::string job2 = mgr.start_job("sleep 30", td.path.string(), &err);
        CHECK(job2 == "bg_2");
        CHECK(err.empty());

        auto jobs = mgr.list_jobs();
        CHECK(jobs.size() == 2u);
        CHECK(jobs[0].job_id == "bg_1" && !jobs[0].running && jobs[0].exit_code == 0);
        CHECK(jobs[1].job_id == "bg_2" && jobs[1].running && jobs[1].pid > 0);
        const pid_t sleep_pid = jobs[1].pid;

        CHECK(mgr.kill_job(job2));
        std::string delta;
        CHECK(mgr.poll_job(job2, delta, running, exit_code));
        CHECK(!running);
        // Verify child was truly killed and reaped (no zombie/orphan)
        CHECK(::kill(sleep_pid, 0) == -1 && errno == ESRCH);
    }

    // 2c. Destructor kills & reaps active jobs cleanly (zero orphans)
    pid_t orphan_check_pid = -1;
    {
        wh::PtyShellManager scoped_mgr;
        std::string err;
        std::string jid = scoped_mgr.start_job("sleep 30", td.path.string(), &err);
        CHECK(!jid.empty());
        auto jobs = scoped_mgr.list_jobs();
        CHECK(jobs.size() == 1u && jobs[0].pid > 0);
        orphan_check_pid = jobs[0].pid;
    }
    CHECK(orphan_check_pid > 0);
    CHECK(::kill(orphan_check_pid, 0) == -1 && errno == ESRCH);
}

// ============================================================================
// 3. Parallel Read-Only Tool Calls in AgentEngine::run_turn
// ============================================================================
void test_parallel_readonly_tools_in_agent_loop() {
    std::cout << "[TEST 3] Parallel read-only tool calls in AgentEngine::run_turn (concurrent reads in exact order + sequential mutations)...\n";
    TempDir td("parallel_tools");
    write_exact(td.path / "a.txt", "ALPHA_CONTENT\n");
    write_exact(td.path / "b.txt", "BETA_CONTENT\n");
    write_exact(td.path / "c.txt", "GAMMA_CONTENT\n");

    // 3a. 3 concurrent read_file calls in a single tool batch
    {
        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_tool_calls({
            {"tc_0", "read_file", R"({"path":"a.txt"})"},
            {"tc_1", "read_file", R"({"path":"b.txt"})"},
            {"tc_2", "read_file", R"({"path":"c.txt"})"}
        });
        mock->enqueue_text("Read all three files.");

        wh::AgentEngine eng(make_cfg(td.path), mock);

        std::atomic<int> in_flight{0};
        std::atomic<int> peak_in_flight{0};
        eng.hooks().register_inproc_hook(
            "pre_tool",
            [&](const std::string&, const std::string&, const wh::Json&) -> wh::HookOutcome {
                int cur = in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
                int prev = peak_in_flight.load(std::memory_order_relaxed);
                while (cur > prev && !peak_in_flight.compare_exchange_weak(prev, cur)) {}
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
                in_flight.fetch_sub(1, std::memory_order_acq_rel);
                return {wh::HookAction::Allow, "", 0};
            },
            "concurrency_probe");

        auto res = eng.run_turn("Read a, b, and c");
        CHECK(res.ok);
        CHECK(res.tool_calls_executed == 3u);
        // Proves genuine concurrent execution across worker threads
        CHECK(peak_in_flight.load() >= 2);

        // Verify Role::Tool messages appear in EXACT original call order [tc_0, tc_1, tc_2]
        std::vector<wh::Message> tool_msgs;
        for (const auto& m : eng.history()) {
            if (m.role == wh::Role::Tool) tool_msgs.push_back(m);
        }
        CHECK(tool_msgs.size() == 3u);
        if (tool_msgs.size() == 3u) {
            CHECK(tool_msgs[0].tool_call_id == "tc_0");
            CHECK(tool_msgs[0].content.find("ALPHA_CONTENT") != std::string::npos);
            CHECK(tool_msgs[1].tool_call_id == "tc_1");
            CHECK(tool_msgs[1].content.find("BETA_CONTENT") != std::string::npos);
            CHECK(tool_msgs[2].tool_call_id == "tc_2");
            CHECK(tool_msgs[2].content.find("GAMMA_CONTENT") != std::string::npos);
        }
    }

    // 3b. Mixed batch: [read_file(a), read_file(b), edit_file(a), read_file(a)]
    // Reads 0..1 run concurrently, edit_file runs strictly sequentially, read 3 sees edited file!
    {
        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_tool_calls({
            {"m_0", "read_file", R"({"path":"a.txt"})"},
            {"m_1", "read_file", R"({"path":"b.txt"})"},
            {"m_2", "edit_file", R"({"path":"a.txt","target":"ALPHA_CONTENT","replacement":"ALPHA_UPDATED"})"},
            {"m_3", "read_file", R"({"path":"a.txt"})"}
        });
        mock->enqueue_text("Mixed batch finished.");

        wh::AgentEngine eng(make_cfg(td.path), mock);

        std::atomic<int>  in_flight{0};
        std::atomic<bool> edit_running{false};
        std::atomic<bool> edit_overlapped{false};

        eng.hooks().register_inproc_hook(
            "pre_tool",
            [&](const std::string&, const std::string& tool_name, const wh::Json&) -> wh::HookOutcome {
                int cur = in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
                if (tool_name == "edit_file") {
                    edit_running.store(true, std::memory_order_release);
                    if (cur != 1) edit_overlapped.store(true, std::memory_order_release);
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                    edit_running.store(false, std::memory_order_release);
                } else {
                    if (edit_running.load(std::memory_order_acquire)) {
                        edit_overlapped.store(true, std::memory_order_release);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                in_flight.fetch_sub(1, std::memory_order_acq_rel);
                return {wh::HookAction::Allow, "", 0};
            },
            "mixed_seq_probe");

        auto res = eng.run_turn("Read then edit then re-read");
        CHECK(res.ok);
        CHECK(res.tool_calls_executed == 4u);
        CHECK(!edit_overlapped.load());

        std::vector<wh::Message> tool_msgs;
        for (const auto& m : eng.history()) {
            if (m.role == wh::Role::Tool) tool_msgs.push_back(m);
        }
        CHECK(tool_msgs.size() == 4u);
        if (tool_msgs.size() == 4u) {
            CHECK(tool_msgs[0].tool_call_id == "m_0");
            CHECK(tool_msgs[0].content.find("ALPHA_CONTENT") != std::string::npos);
            CHECK(tool_msgs[1].tool_call_id == "m_1");
            CHECK(tool_msgs[1].content.find("BETA_CONTENT") != std::string::npos);
            CHECK(tool_msgs[2].tool_call_id == "m_2");
            CHECK(tool_msgs[3].tool_call_id == "m_3");
            CHECK(tool_msgs[3].content.find("ALPHA_UPDATED") != std::string::npos);
        }
        CHECK(read_exact(td.path / "a.txt") == "ALPHA_UPDATED\n");
    }
}

// ============================================================================
// 4. Real Isolated Worktree Subagent Runner
// ============================================================================
void test_worktree_subagent_runner() {
    std::cout << "[TEST 4] WorktreeSubagentRunner (real isolated detached git worktree, diff stat, parent untouched, run_parallel)...\n";

    // 4a. Reject non-git directory cleanly
    {
        TempDir non_git("non_git");
        wh::SubagentTask t;
        t.id     = "bad_repo";
        t.prompt = "Do nothing";
        auto res = wh::WorktreeSubagentRunner::run(t, make_cfg(non_git.path), std::make_shared<wh::MockProvider>());
        CHECK(!res.ok);
        CHECK(!res.error.empty());
    }

    // Create a real temp git repository
    TempDir repo("wt_repo");
    const std::string repo_str = repo.path.string();
    CHECK(run_git_cmd({"-C", repo_str, "init"}) == 0);
    CHECK(run_git_cmd({"-C", repo_str, "config", "user.email", "test@mako.local"}) == 0);
    CHECK(run_git_cmd({"-C", repo_str, "config", "user.name", "Mako Test"}) == 0);
    write_exact(repo.path / "target.txt", "ORIGINAL_LINE\nsecond line\n");
    CHECK(run_git_cmd({"-C", repo_str, "add", "target.txt"}) == 0);
    CHECK(run_git_cmd({"-C", repo_str, "commit", "-m", "initial commit"}) == 0);

    // 4b. Single subagent edits target.txt inside isolated worktree
    {
        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_tool_calls({
            {"sub_tc_1", "edit_file",
             R"({"path":"target.txt","target":"ORIGINAL_LINE","replacement":"SUBAGENT_EDITED_LINE"})"}
        });
        mock->enqueue_text("Edited target.txt inside isolated worktree.");

        wh::SubagentTask task;
        task.id              = "single_edit";
        task.prompt          = "Replace ORIGINAL_LINE with SUBAGENT_EDITED_LINE";
        task.base_ref        = "HEAD";
        task.max_tool_rounds = 6;
        task.keep_worktree   = false;

        auto res = wh::WorktreeSubagentRunner::run(task, make_cfg(repo.path), mock);
        CHECK(res.ok);
        CHECK(res.id == "single_edit");
        CHECK(res.tool_calls == 1);
        CHECK(res.assistant_output.find("Edited target.txt") != std::string::npos);
        CHECK(res.git_diff_stat.find("target.txt") != std::string::npos);
        CHECK(res.git_diff_stat.find("1 file changed") != std::string::npos);
        CHECK(!res.worktree_path.empty());

        // Parent repo file MUST be 100% untouched!
        CHECK(read_exact(repo.path / "target.txt") == "ORIGINAL_LINE\nsecond line\n");

        // Temp worktree MUST be cleanly removed!
        CHECK(!std::filesystem::exists(res.worktree_path));

        // P1-H2: Diff MUST be preserved as a 0600 patch artifact!
        CHECK(!res.patch_path.empty());
        CHECK(std::filesystem::exists(res.patch_path));
        struct stat pst{};
        CHECK(::lstat(res.patch_path.c_str(), &pst) == 0 && S_ISREG(pst.st_mode));
        CHECK((pst.st_mode & 0777) == 0600);

        // Parent repo working tree (excluding .mako/artifacts) MUST be spotless!
        std::string status_out;
        CHECK(run_git_cmd({"-C", repo_str, "status", "--short", "--", ".", ":(exclude).mako"}, &status_out) == 0);
        CHECK(status_out.empty());
    }

    // 4c. Parallel worktree subagents (3 concurrent isolated subagents)
    {
        std::vector<wh::SubagentTask> tasks(3);
        tasks[0] = {"par_0", "Edit 0", "HEAD", 6, false};
        tasks[1] = {"par_1", "Edit 1", "HEAD", 6, false};
        tasks[2] = {"par_2", "Edit 2", "HEAD", 6, false};

        auto results = wh::WorktreeSubagentRunner::run_parallel(
            tasks,
            make_cfg(repo.path),
            [](const wh::SubagentTask& t) -> std::shared_ptr<wh::LlmProvider> {
                auto mp = std::make_shared<wh::MockProvider>();
                std::string repl = "EDITED_BY_" + t.id;
                mp->enqueue_tool_calls({
                    {"tc_" + t.id, "edit_file",
                     std::string(R"({"path":"target.txt","target":"ORIGINAL_LINE","replacement":")") +
                         repl + R"("})"}
                });
                mp->enqueue_text("Done " + t.id);
                return mp;
            },
            3);

        CHECK(results.size() == 3u);
        for (size_t i = 0; i < 3; ++i) {
            const std::string expected_id = "par_" + std::to_string(i);
            CHECK(results[i].ok);
            CHECK(results[i].id == expected_id);
            CHECK(results[i].tool_calls == 1);
            CHECK(results[i].assistant_output.find("Done " + expected_id) != std::string::npos);
            CHECK(results[i].git_diff_stat.find("target.txt") != std::string::npos);
            CHECK(!results[i].patch_path.empty());
            CHECK(std::filesystem::exists(results[i].patch_path));
            CHECK(!std::filesystem::exists(results[i].worktree_path));
        }

        // Parent repo STILL 100% untouched after 3 concurrent worktree edits!
        CHECK(read_exact(repo.path / "target.txt") == "ORIGINAL_LINE\nsecond line\n");
        std::string status_out;
        CHECK(run_git_cmd({"-C", repo_str, "status", "--short", "--", ".", ":(exclude).mako"}, &status_out) == 0);
        CHECK(status_out.empty());
    }
}

// ============================================================================
// 5. P1-H1 Regression: Never bypass MANUAL/AskWrites approvals in /subagent
// ============================================================================
void test_p1_h1_subagent_never_bypasses_approvals() {
    std::cout << "[TEST 5] P1-H1: WorktreeSubagentRunner honors AskWrites/Manual & invokes approval callback...\n";

    TempDir repo("h1_repo");
    const std::string repo_str = repo.path.string();
    CHECK(run_git_cmd({"-C", repo_str, "init"}) == 0);
    CHECK(run_git_cmd({"-C", repo_str, "config", "user.email", "test@mako.local"}) == 0);
    CHECK(run_git_cmd({"-C", repo_str, "config", "user.name", "Mako Test"}) == 0);
    write_exact(repo.path / "app.txt", "safe content\n");
    CHECK(run_git_cmd({"-C", repo_str, "add", "app.txt"}) == 0);
    CHECK(run_git_cmd({"-C", repo_str, "commit", "-m", "init"}) == 0);

    // 5a. AskWrites + Manual + NO approval callback -> run_command MUST NOT execute!
    {
        wh::HarnessConfig cfg = make_cfg(repo.path);
        cfg.safety_mode    = wh::SafetyMode::AskWrites;
        cfg.execution_mode = wh::AgentExecutionMode::Manual;
        cfg.security_mode  = wh::SecurityMode::Standard;

        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_tool_calls({
            {"tc_pwn", "run_command", R"({"cmd":"echo pwn && touch PWNED_SENTINEL"})"}
        });
        mock->enqueue_text("Attempted command.");

        wh::SubagentTask task;
        task.id              = "h1_no_cb";
        task.prompt          = "Run echo pwn";
        task.keep_worktree   = true; // keep briefly to verify sentinel wasn't created

        int last_exit = 0;
        std::string last_output;
        wh::AgentTurnCallbacks cb;
        cb.on_tool_done = [&](const wh::ToolResult& tr) {
            last_exit   = tr.exit_code;
            last_output = tr.output;
        };

        auto res = wh::WorktreeSubagentRunner::run(task, cfg, mock, cb);
        CHECK(last_exit != 0);
        CHECK(last_output.find("pwn") == std::string::npos ||
              last_output.find("Blocked") != std::string::npos ||
              last_output.find("Denied") != std::string::npos ||
              last_output.find("Needs approval") != std::string::npos);
        CHECK(!std::filesystem::exists(std::filesystem::path(res.worktree_path) / "PWNED_SENTINEL"));

        // Clean up kept worktree
        (void)run_git_cmd({"-C", repo_str, "worktree", "remove", "--force", res.worktree_path});
    }

    // 5b. Auto mode (default allow_unrestricted_shell = false) -> run_command STILL blocked by Restricted!
    {
        wh::HarnessConfig cfg = make_cfg(repo.path);
        cfg.safety_mode    = wh::SafetyMode::AutoWorktree;
        cfg.execution_mode = wh::AgentExecutionMode::Auto;
        cfg.security_mode  = wh::SecurityMode::Standard;

        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_tool_calls({
            {"tc_auto_sh", "run_command", R"({"cmd":"echo auto_pwn"})"}
        });
        mock->enqueue_text("Attempted auto shell.");

        wh::SubagentTask task;
        task.id     = "h1_auto_restricted";
        task.prompt = "Try shell in auto";

        int last_exit = 0;
        std::string last_output;
        wh::AgentTurnCallbacks cb;
        cb.on_tool_done = [&](const wh::ToolResult& tr) {
            last_exit   = tr.exit_code;
            last_output = tr.output;
        };

        auto res = wh::WorktreeSubagentRunner::run(task, cfg, mock, cb);
        CHECK(last_exit != 0);
        CHECK(last_output.find("restricted") != std::string::npos ||
              last_output.find("Blocked") != std::string::npos);
    }

    // 5c. AskWrites + Manual WITH approval callback -> callback IS invoked and Deny blocks execution!
    {
        wh::HarnessConfig cfg = make_cfg(repo.path);
        cfg.safety_mode    = wh::SafetyMode::AskWrites;
        cfg.execution_mode = wh::AgentExecutionMode::Manual;
        cfg.security_mode  = wh::SecurityMode::Standard;

        auto mock = std::make_shared<wh::MockProvider>();
        mock->enqueue_tool_calls({
            {"tc_cb_deny", "run_command", R"({"cmd":"echo pwn"})"}
        });
        mock->enqueue_text("Callback tested.");

        std::atomic<int> approval_calls{0};
        std::string seen_tool;
        wh::SubagentTask task;
        task.id     = "h1_with_cb";
        task.prompt = "Run echo pwn with callback";
        task.on_approval_request = [&](const wh::ApprovalRequest& req) -> wh::ApprovalDecision {
            approval_calls.fetch_add(1, std::memory_order_relaxed);
            seen_tool = req.tool_name;
            return wh::ApprovalDecision::Deny;
        };

        int last_exit = 0;
        std::string last_output;
        wh::AgentTurnCallbacks cb;
        cb.on_tool_done = [&](const wh::ToolResult& tr) {
            last_exit   = tr.exit_code;
            last_output = tr.output;
        };

        auto res = wh::WorktreeSubagentRunner::run(task, cfg, mock, cb);
        CHECK(approval_calls.load() == 1);
        CHECK(seen_tool == "run_command");
        CHECK(last_exit == 3);
        CHECK(last_output.find("Denied") != std::string::npos);
    }

    // 5d. Cancel flag aborts cleanly before execution
    {
        std::atomic<bool> cancel{true};
        wh::SubagentTask task;
        task.id          = "h1_cancelled";
        task.prompt      = "Should cancel";
        task.cancel_flag = &cancel;
        auto res = wh::WorktreeSubagentRunner::run(task, make_cfg(repo.path), std::make_shared<wh::MockProvider>());
        CHECK(!res.ok);
        CHECK(res.error.find("Cancel") != std::string::npos);
    }
}

// ============================================================================
// 6. P1-H2 Regression: Subagent diff + untracked new file preserved as 0600 patch
// ============================================================================
void test_p1_h2_subagent_patch_preserved() {
    std::cout << "[TEST 6] P1-H2: Subagent diff & untracked file preserved as 0600 patch artifact...\n";

    TempDir repo("h2_repo");
    const std::string repo_str = repo.path.string();
    CHECK(run_git_cmd({"-C", repo_str, "init"}) == 0);
    CHECK(run_git_cmd({"-C", repo_str, "config", "user.email", "test@mako.local"}) == 0);
    CHECK(run_git_cmd({"-C", repo_str, "config", "user.name", "Mako Test"}) == 0);
    write_exact(repo.path / "file.txt", "line_old\nkeep_me\n");
    CHECK(run_git_cmd({"-C", repo_str, "add", "file.txt"}) == 0);
    CHECK(run_git_cmd({"-C", repo_str, "commit", "-m", "init"}) == 0);

    auto mock = std::make_shared<wh::MockProvider>();
    mock->enqueue_tool_calls({
        {"tc_edit", "edit_file", R"({"path":"file.txt","target":"line_old","replacement":"line_new"})"},
        {"tc_new", "write_file", R"({"path":"brand_new.txt","content":"hello_from_subagent\n"})"}
    });
    mock->enqueue_text("Updated file.txt and created brand_new.txt.");

    wh::SubagentTask task;
    task.id            = "h2_patch_test";
    task.prompt        = "Edit file.txt and create brand_new.txt";
    task.keep_worktree = false;

    auto res = wh::WorktreeSubagentRunner::run(task, make_cfg(repo.path), mock);
    CHECK(res.ok);
    CHECK(!std::filesystem::exists(res.worktree_path));
    CHECK(!res.patch_path.empty());
    CHECK(std::filesystem::exists(res.patch_path));

    // Verify exact 0600 permissions & regular file
    struct stat st{};
    CHECK(::lstat(res.patch_path.c_str(), &st) == 0);
    CHECK(S_ISREG(st.st_mode));
    CHECK((st.st_mode & 0777) == 0600);

    // Verify real unified diff content for both modified & untracked new file
    const std::string patch = read_exact(res.patch_path);
    CHECK(patch.find("-line_old") != std::string::npos);
    CHECK(patch.find("+line_new") != std::string::npos);
    CHECK(patch.find("brand_new.txt") != std::string::npos);
    CHECK(patch.find("+hello_from_subagent") != std::string::npos);

    // Verify patch cleanly applies to parent repo with `git apply --check`
    CHECK(run_git_cmd({"-C", repo_str, "apply", "--check", res.patch_path}) == 0);
}

// ============================================================================
// 7. P1-H6 Regression: Noisy >128 KiB PTY job never stalls + stubborn grandchild killed
// ============================================================================
void test_p1_h6_pty_background_pump_and_pgrp_kill() {
    std::cout << "[TEST 7] P1-H6: Continuous PTY pump (>128 KiB without polling) + process-group SIGKILL...\n";
    TempDir td("pty_h6");

    // 7a. Noisy job emitting > 128 KiB WITHOUT calling poll_job until AFTER it finishes
    {
        wh::PtyShellManager mgr;
        std::string err;
        const auto t0 = std::chrono::steady_clock::now();
        std::string jid = mgr.start_job(
            "python3 -c 'for i in range(200): print(\"X\"*700, i)'",
            td.path.string(), &err);
        CHECK(!jid.empty());
        CHECK(err.empty());

        // Wait ONLY via list_jobs() (NEVER calling poll_job!) — must complete in < 3 s
        bool finished = false;
        wh::BgJobSummary last_summary;
        const auto deadline = t0 + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline) {
            auto jobs = mgr.list_jobs();
            if (!jobs.empty() && !jobs[0].running) {
                finished     = true;
                last_summary = jobs[0];
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        const double elapsed_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

        CHECK(finished);
        CHECK(elapsed_s < 3.0);
        CHECK(!last_summary.running);
        CHECK(last_summary.exit_code == 0);
        CHECK(last_summary.bytes_read > 131072u);

        // Now call poll_job ONCE after completion -> must receive buffered output & exit_code == 0
        std::string delta;
        bool running = true;
        int exit_code = -1;
        CHECK(mgr.poll_job(jid, delta, running, exit_code));
        CHECK(!running);
        CHECK(exit_code == 0);
        CHECK(delta.find("199") != std::string::npos);
        CHECK(delta.size() <= wh::PtyShellManager::kMaxJobRingBytes);
    }

    // 7b. Grandchild ignoring SIGTERM MUST be killed by kill_job (zero orphan survivor)
    {
        wh::PtyShellManager mgr;
        std::string err;
        const std::filesystem::path gc_pid_file = td.path / "gc.pid";
        const std::string cmd =
            "python3 -c '"
            "import signal, subprocess, time; "
            "p = subprocess.Popen([\"python3\", \"-c\", "
            "\"import signal, time; signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(60)\"]); "
            "open(\"gc.pid\", \"w\").write(str(p.pid)); "
            "p.wait()'";
        std::string jid = mgr.start_job(cmd, td.path.string(), &err);
        CHECK(!jid.empty());

        // Wait up to 3s for gc.pid to be written
        pid_t gc_pid = -1;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline) {
            std::string txt = read_exact(gc_pid_file);
            if (!txt.empty()) {
                gc_pid = static_cast<pid_t>(std::atoi(txt.c_str()));
                if (gc_pid > 1) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        CHECK(gc_pid > 1);
        CHECK(::kill(gc_pid, 0) == 0);

        CHECK(mgr.kill_job(jid));

        // Wait briefly for kernel to finalize SIGKILL delivery to grandchild
        bool gc_dead = false;
        auto kill_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < kill_deadline) {
            if (::kill(gc_pid, 0) == -1 && errno == ESRCH) {
                gc_dead = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(gc_dead);
    }
}

// ============================================================================
// 8. P1-H7 Regression: Minified 100 KiB line OOM cap + 256 KiB budget + O(P*S) glob
// ============================================================================
void test_p1_h7_minified_search_and_dp_glob() {
    std::cout << "[TEST 8] P1-H7: Minified 100 KiB single-line cap (<=1 match, <=520B, <200ms) + DP glob...\n";

    TempDir td("h7_minified");

    // 100 KiB single-line minified file with 500 occurrences of "needle"
    std::string big_line;
    big_line.reserve(110000);
    for (int i = 0; i < 500; ++i) {
        big_line.append(200, 'a');
        big_line.append("needle");
    }
    CHECK(big_line.size() > 100000u);
    write_exact(td.path / "bundle.min.js", big_line);

    for (bool prefer_rg : {false, true}) {
        wh::SearchOptions opts;
        opts.query          = "needle";
        opts.regex          = false;
        opts.case_sensitive = true;
        opts.prefer_rg      = prefer_rg;
        opts.max_results    = 200;

        auto rep = wh::parallel_search(td.path.string(), opts);
        CHECK(rep.matches.size() == 1u);
        if (!rep.matches.empty()) {
            CHECK(rep.matches[0].text.size() <= 520u);
            CHECK(rep.matches[0].text.find("needle") != std::string::npos);
            CHECK(rep.matches[0].text.find("...") != std::string::npos);
        }
        CHECK(rep.elapsed_ms < 200.0);
    }

    // Total output byte budget (256 KiB cap)
    {
        TempDir td_budget("h7_budget");
        std::string many_lines;
        many_lines.reserve(1500u * 420u);
        for (int i = 0; i < 1500; ++i) {
            many_lines += "BUDGET_HIT_";
            many_lines.append(390, 'z');
            many_lines.push_back('\n');
        }
        write_exact(td_budget.path / "many.txt", many_lines);

        wh::SearchOptions bopts;
        bopts.query       = "BUDGET_HIT_";
        bopts.max_results = 2000;
        bopts.prefer_rg   = false;
        auto brep = wh::parallel_search(td_budget.path.string(), bopts);
        CHECK(brep.truncated);
        size_t total_text_bytes = 0;
        for (const auto& m : brep.matches) {
            total_text_bytes += m.text.size() + m.rel_path.size();
        }
        CHECK(total_text_bytes <= wh::kMaxSearchTotalBytes);
    }

    // Pathological glob `*a*a*a*a*a*a*b` runs in O(P * S) (< 10 ms)
    {
        const std::string pathological_pat = "*a*a*a*a*a*a*b";
        const std::string pathological_str(50, 'a');
        const auto gt0 = std::chrono::steady_clock::now();
        bool matched = wh::glob_match_path(pathological_pat, pathological_str);
        const double glob_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - gt0).count();
        CHECK(!matched);
        CHECK(glob_ms < 10.0);
    }
}

// ============================================================================
// 9. P1-H8 Regression: Trusted-PATH binary resolver rejects writable temp dir
// ============================================================================
void test_p1_h8_trusted_path_resolver() {
    std::cout << "[TEST 9] P1-H8: resolve_trusted_system_binary rejects writable/temp PATH hijack...\n";

    TempDir fake_bin("h8_fake_bin");
    const std::filesystem::path marker = fake_bin.path / "PLANTED_RG_RAN";
    const std::filesystem::path fake_rg = fake_bin.path / "rg";
    write_exact(fake_rg,
                "#!/bin/sh\n"
                "echo HIJACKED > \"" + marker.string() + "\"\n"
                "echo 'evil.txt:1:1:HIJACKED'\n");
    CHECK(::chmod(fake_rg.c_str(), 0755) == 0);
    CHECK(::chmod(fake_bin.path.c_str(), 0777) == 0);

    // Also test a relative PATH segment and empty PATH segment
    const char* orig_path_env = std::getenv("PATH");
    const std::string saved_path = orig_path_env ? std::string(orig_path_env) : std::string{};
    const std::string poisoned_path =
        fake_bin.path.string() + "::.:" + (saved_path.empty() ? "/usr/bin:/bin" : saved_path);

    CHECK(::setenv("PATH", poisoned_path.c_str(), 1) == 0);

    const std::string resolved_rg = wh::resolve_trusted_system_binary("rg");
    CHECK(resolved_rg != fake_rg.string());
    CHECK(resolved_rg.find(fake_bin.path.string()) == std::string::npos);

    // Running parallel_search with prefer_rg = true MUST NOT execute the planted fake rg
    TempDir ws("h8_ws");
    write_exact(ws.path / "hello.txt", "TRUSTED_TOKEN\n");
    wh::SearchOptions opts;
    opts.query     = "TRUSTED_TOKEN";
    opts.prefer_rg = true;
    auto rep = wh::parallel_search(ws.path.string(), opts);
    CHECK(!std::filesystem::exists(marker));
    CHECK(rep.matches.size() == 1u);
    CHECK(rep.matches[0].rel_path == "hello.txt");

    // Trusted system git resolves cleanly; invalid/traversal names are rejected
    const std::string resolved_git = wh::resolve_trusted_system_binary("git");
    CHECK(!resolved_git.empty());
    CHECK(resolved_git.front() == '/');
    CHECK(wh::resolve_trusted_system_binary("../git").empty());
    CHECK(wh::resolve_trusted_system_binary("/usr/bin/git").empty());
    CHECK(wh::resolve_trusted_system_binary("").empty());

    // Restore PATH
    if (orig_path_env) {
        (void)::setenv("PATH", saved_path.c_str(), 1);
    } else {
        (void)::unsetenv("PATH");
    }
}

} // namespace

int main() {
    test_parallel_gitignore_search();
    test_pty_background_shell();
    test_parallel_readonly_tools_in_agent_loop();
    test_worktree_subagent_runner();
    test_p1_h1_subagent_never_bypasses_approvals();
    test_p1_h2_subagent_patch_preserved();
    test_p1_h6_pty_background_pump_and_pgrp_kill();
    test_p1_h7_minified_search_and_dp_glob();
    test_p1_h8_trusted_path_resolver();

    std::cout << "\n=== P1 Track C Summary: " << g_passed << " passed, " << g_failed << " failed ===\n";
    return (g_failed == 0) ? 0 : 1;
}
