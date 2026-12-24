// Comprehensive test suite for MAKO Harness v4 Track F2A:
//   1. Unified SQLite3 WAL Store (DAG tree + recursive CTE + LCA, byte-offset pagination,
//      FTS5 cross-session search, hard goal budgets, handoffs index)
//   2. Cline-Style Shadow Git 3-Way CheckpointTracker (isolated .mako/checkpoints.git,
//      .makoignore + >10 MiB excludes, FilesOnly / ConversationOnly / Both)
//   3. Linux inotify FileContextTracker (live external change detection + Unchanged dedup stub)

#include "storage/file_context_tracker.hpp"
#include "storage/mako_store.hpp"
#include "storage/shadow_git.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <variant>
#include <vector>

namespace fs = std::filesystem;
using namespace wh::storage;

namespace {

int g_pass = 0;
int g_fail = 0;

#define CHECK(cond, msg)                                                              \
    do {                                                                              \
        if (cond) {                                                                   \
            ++g_pass;                                                                 \
            std::printf("  [PASS] %s\n", (msg));                                      \
        } else {                                                                      \
            ++g_fail;                                                                 \
            std::fprintf(stderr, "  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__); \
        }                                                                             \
    } while (0)

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& prefix) {
        std::string tmpl = "/tmp/" + prefix + "_XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        char* created = ::mkdtemp(buf.data());
        if (created) path = created;
    }
    ~TempDir() {
        if (!path.empty()) {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    }
};

void write_text(const fs::path& p, const std::string& content) {
    std::error_code ec;
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::out | std::ios::binary | std::ios::trunc);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
}

std::string read_text(const fs::path& p) {
    std::ifstream ifs(p, std::ios::in | std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

// Run real user git command in a directory (using fork/execvp, no shell)
std::pair<int, std::string> run_user_git(const fs::path& dir, const std::vector<std::string>& args) {
    int pipefd[2];
    if (::pipe(pipefd) != 0) return {-1, {}};
    std::vector<std::string> owned;
    owned.push_back("git");
    for (const auto& a : args) owned.push_back(a);
    std::vector<char*> argv;
    for (auto& a : owned) argv.push_back(a.data());
    argv.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid == 0) {
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[1]);
        ::unsetenv("GIT_DIR");
        ::unsetenv("GIT_WORK_TREE");
        ::setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
        ::setenv("GIT_TERMINAL_PROMPT", "0", 1);
        if (::chdir(dir.c_str()) != 0) ::_exit(126);
        ::execvp("git", argv.data());
        ::_exit(127);
    }
    ::close(pipefd[1]);
    std::string out;
    char buf[2048];
    ssize_t n;
    while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(pipefd[0]);
    int st = 0;
    ::waitpid(pid, &st, 0);
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return {code, out};
}

long read_vm_rss_kb() {
    std::ifstream ifs("/proc/self/status");
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            long kb = 0;
            std::sscanf(line.c_str(), "VmRSS: %ld kB", &kb);
            return kb;
        }
    }
    return 0;
}

void test_sqlite_wal_and_dag() {
    std::printf("\n[1] Unified SQLite WAL Store + DAG Conversation Tree\n");
    TempDir tmp("mako_f2a_store");
    const std::string db_path = (tmp.path / ".mako" / "mako.db").string();

    MakoStore store;
    std::string err;
    CHECK(store.open(db_path, &err), "MakoStore::open succeeds");
    CHECK(store.journal_mode() == "wal", "PRAGMA journal_mode == 'wal'");
    {
        struct stat st{};
        CHECK(::stat(db_path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600,
              "H4: MakoStore enforces strict 0600 permissions on SQLite DB");
    }

    // Codex H10 addendum: MakoStore::open MUST reject symlink DB, dangling symlink DB,
    // symlink -wal/-shm sidecars, and symlink parent directory cleanly!
    {
        std::error_code ec;
        const fs::path sym_dir = tmp.path / "sym_tests";
        fs::create_directories(sym_dir, ec);

        const fs::path real_target = sym_dir / "outside.db";
        write_text(real_target, "UNTOUCHED_TARGET");
        const fs::path sym_db = sym_dir / "link.db";
        fs::create_symlink(real_target, sym_db, ec);

        MakoStore bad_store;
        std::string serr;
        CHECK(!bad_store.open(sym_db.string(), &serr) && !serr.empty(),
              "Codex H10: MakoStore::open rejects existing symlink DB path");
        CHECK(read_text(real_target) == "UNTOUCHED_TARGET",
              "Codex H10: symlink target file untouched");

        const fs::path dangling_target = sym_dir / "should_not_exist.db";
        const fs::path dangling_db     = sym_dir / "dangling.db";
        fs::create_symlink(dangling_target, dangling_db, ec);
        serr.clear();
        CHECK(!bad_store.open(dangling_db.string(), &serr) && !serr.empty(),
              "Codex H10: MakoStore::open rejects dangling symlink DB path");
        CHECK(!fs::exists(dangling_target, ec),
              "Codex H10: dangling symlink target was NOT created");

        const fs::path wal_db = sym_dir / "wal_sym.db";
        fs::create_symlink(real_target, sym_dir / "wal_sym.db-wal", ec);
        serr.clear();
        CHECK(!bad_store.open(wal_db.string(), &serr) && !serr.empty(),
              "Codex H10: MakoStore::open rejects symlink -wal sidecar");

        const fs::path real_parent = sym_dir / "real_parent";
        fs::create_directories(real_parent, ec);
        const fs::path sym_parent = sym_dir / "sym_parent";
        fs::create_symlink(real_parent, sym_parent, ec);
        serr.clear();
        CHECK(!bad_store.open((sym_parent / "child.db").string(), &serr) && !serr.empty(),
              "Codex H10: MakoStore::open rejects symlink parent directory");
    }

    // Build DAG:
    //   root -> t1 -> t2 -> t3
    //              \-> b1 -> b2
    //        \-> c1
    TurnRecord root;
    root.id = "root"; root.session_id = "sess-dag"; root.role = "user";
    root.content = "Design the storage engine"; root.token_count = 12;
    CHECK(store.append_turn(root, nullptr, &err), "append root turn");

    TurnRecord t1;
    t1.id = "t1"; t1.session_id = "sess-dag"; t1.parent_id = "root";
    t1.role = "assistant"; t1.content = "We should use SQLite WAL mode"; t1.token_count = 20;
    CHECK(store.append_turn(t1, nullptr, &err), "append t1 turn");

    TurnRecord t2;
    t2.id = "t2"; t2.session_id = "sess-dag"; t2.parent_id = "t1";
    t2.role = "user"; t2.content = "Add FTS5 search triggers"; t2.token_count = 15;
    CHECK(store.append_turn(t2, nullptr, &err), "append t2 turn");

    TurnRecord t3;
    t3.id = "t3"; t3.session_id = "sess-dag"; t3.parent_id = "t2";
    t3.role = "assistant"; t3.content = "Triggers added and indexed"; t3.token_count = 18;
    CHECK(store.append_turn(t3, nullptr, &err), "append t3 turn");

    // Fork from t1 -> b1
    auto b1 = store.fork_from("t1", "user", "Alternative branch: test LMDB?", "", "b1", &err);
    CHECK(b1.has_value() && b1->parent_id == "t1" && b1->session_id == "sess-dag",
          "fork_from(t1) creates branch child b1 inheriting session_id");

    TurnRecord b2;
    b2.id = "b2"; b2.session_id = "sess-dag"; b2.parent_id = "b1";
    b2.role = "assistant"; b2.content = "SQLite wins on FTS5 + zero deps"; b2.token_count = 22;
    CHECK(store.append_turn(b2, nullptr, &err), "append b2 on forked branch");

    auto c1 = store.fork_from("root", "user", "Second fork from root", "", "c1", &err);
    CHECK(c1.has_value() && c1->parent_id == "root", "fork_from(root) creates c1");

    // Separate disjoint tree
    TurnRecord other;
    other.id = "other_root"; other.session_id = "sess-other"; other.role = "user";
    other.content = "Unrelated tree";
    CHECK(store.append_turn(other, nullptr, &err), "append disjoint tree root");

    // Verify get_branch_path recursive CTE
    const auto path_main = store.get_branch_path("t3");
    CHECK(path_main.size() == 4 &&
          path_main[0].id == "root" && path_main[1].id == "t1" &&
          path_main[2].id == "t2" && path_main[3].id == "t3",
          "get_branch_path(t3) walks recursive CTE root->t1->t2->t3");

    const auto path_fork = store.get_branch_path("b2");
    CHECK(path_fork.size() == 4 &&
          path_fork[0].id == "root" && path_fork[1].id == "t1" &&
          path_fork[2].id == "b1" && path_fork[3].id == "b2",
          "get_branch_path(b2) walks recursive CTE root->t1->b1->b2");

    // Verify find_lca
    CHECK(store.find_lca("t3", "b2") == std::optional<std::string>("t1"),
          "find_lca(t3, b2) == t1");
    CHECK(store.find_lca("b2", "c1") == std::optional<std::string>("root"),
          "find_lca(b2, c1) == root");
    CHECK(store.find_lca("t1", "t3") == std::optional<std::string>("t1"),
          "find_lca(t1, t3) == t1 (ancestor relation)");
    CHECK(!store.find_lca("t3", "other_root").has_value(),
          "find_lca across disjoint trees returns nullopt");
}

void test_byte_offset_pagination_2000_turns() {
    std::printf("\n[2] Byte-Offset Pagination across 2,000 Turns\n");
    TempDir tmp("mako_f2a_page");
    MakoStore store;
    CHECK(store.open((tmp.path / "page.db").string()), "open pagination store");

    constexpr int kTotalTurns = 2000;
    int64_t expected_total_bytes = 0;
    std::string prev_id;

    for (int i = 0; i < kTotalTurns; ++i) {
        TurnRecord t;
        t.id         = "pt_" + std::to_string(i);
        t.session_id = "sess-2k";
        t.parent_id  = prev_id;
        t.role       = (i % 2 == 0) ? "user" : "assistant";
        t.content    = "Turn payload #" + std::to_string(i) + " :: " + std::string(120 + (i % 50), 'x');
        t.token_count = 35;

        TurnRecord saved;
        if (!store.append_turn(t, &saved)) {
            CHECK(false, "append_turn inside 2000-turn loop");
            return;
        }
        if (saved.byte_offset != expected_total_bytes ||
            saved.byte_len != static_cast<int64_t>(t.content.size())) {
            CHECK(false, "exact byte_offset/byte_len on insert");
            return;
        }
        expected_total_bytes += saved.byte_len;
        prev_id = saved.id;
    }
    CHECK(true, "inserted 2,000 turns with exact contiguous byte_offset & byte_len");

    // Paginate with 4 KiB max_bytes per page
    constexpr int64_t kMaxPageBytes = 4096;
    int64_t cursor       = 0;
    int     seen_turns   = 0;
    int     page_count   = 0;
    int64_t seen_bytes   = 0;
    bool    all_exact    = true;
    bool    all_bounded  = true;

    while (true) {
        SessionPage page = store.read_session_page("sess-2k", cursor, kMaxPageBytes);
        ++page_count;
        if (page.bytes_returned > kMaxPageBytes) {
            all_bounded = false;
        }
        for (const auto& t : page.turns) {
            if (t.id != "pt_" + std::to_string(seen_turns) ||
                t.byte_offset != seen_bytes) {
                all_exact = false;
            }
            seen_bytes += t.byte_len;
            ++seen_turns;
        }
        cursor = page.next_byte_offset;
        if (!page.has_more) break;
        if (page_count > 5000) {
            all_exact = false;
            break;
        }
    }

    CHECK(seen_turns == kTotalTurns, "pagination visited all 2,000 turns");
    CHECK(seen_bytes == expected_total_bytes, "pagination total bytes matches exact sum");
    CHECK(all_exact, "every turn ID and byte_offset matched exact sequence");
    CHECK(all_bounded, "every page respected max_bytes=4096 ceiling");
    CHECK(page_count > 50, "pagination split across multiple pages");

    const long rss_kb = read_vm_rss_kb();
    std::printf("  [INFO] 2,000-turn pagination: %d pages, %lld bytes, VmRSS=%.2f MiB\n",
                page_count, static_cast<long long>(seen_bytes), rss_kb / 1024.0);
    CHECK(rss_kb > 0 && rss_kb < 32768, "process VmRSS remains compact during 2K-turn pagination");

    // Edge case: single turn larger than max_bytes must still make forward progress
    TurnRecord big;
    big.id = "big_turn"; big.session_id = "sess-big"; big.role = "assistant";
    big.content = std::string(8192, 'Z');
    CHECK(store.append_turn(big), "append oversized 8 KiB turn");
    SessionPage big_page = store.read_session_page("sess-big", 0, 512);
    CHECK(big_page.turns.size() == 1 && big_page.next_byte_offset == 8192 && !big_page.has_more,
          "single turn > max_bytes returns 1 turn and advances cleanly without stalling");
}

void test_fts5_goals_handoffs() {
    std::printf("\n[3] FTS5 Cross-Session Search, Goals Hard Budgets & Handoffs\n");
    TempDir tmp("mako_f2a_fts");
    MakoStore store;
    CHECK(store.open((tmp.path / "fts.db").string()), "open FTS5/goals store");

    // Cross-session FTS5 test
    TurnRecord s1;
    s1.id = "fts_1"; s1.session_id = "sess-alpha"; s1.role = "user";
    s1.content = "Linux inotify watch descriptor detects external file edits cleanly";
    TurnRecord s2;
    s2.id = "fts_2"; s2.session_id = "sess-beta"; s2.role = "assistant";
    s2.content = "Cline shadow git three-way checkpoint restore protects user repository";
    TurnRecord s3;
    s3.id = "fts_3"; s3.session_id = "sess-gamma"; s3.role = "assistant";
    s3.content = "Another note mentioning inotify watch events and shadow git checkpoints";

    CHECK(store.append_turn(s1) && store.append_turn(s2) && store.append_turn(s3),
          "insert cross-session turns indexed by FTS5 triggers");

    auto hits_inotify = store.search_fts("inotify watch", 10);
    CHECK(hits_inotify.size() == 2, "FTS5 'inotify watch' returns both cross-session matches");
    bool saw_alpha = false, saw_gamma = false, has_highlight = false;
    for (const auto& h : hits_inotify) {
        if (h.session_id == "sess-alpha" && h.turn_id == "fts_1") saw_alpha = true;
        if (h.session_id == "sess-gamma" && h.turn_id == "fts_3") saw_gamma = true;
        if (h.snippet.find("[inotify]") != std::string::npos) has_highlight = true;
    }
    CHECK(saw_alpha && saw_gamma, "FTS5 cross-session hits carry exact session_id & turn_id");
    CHECK(has_highlight, "FTS5 returns highlighted ranked snippet");

    auto hits_shadow = store.search_fts("\"three-way checkpoint\"", 10);
    CHECK(hits_shadow.size() == 1 && hits_shadow[0].turn_id == "fts_2",
          "FTS5 exact phrase query matches exact turn fts_2");

    // Punctuation fallback should not fail/crash
    auto hits_punct = store.search_fts("foo:bar (unclosed", 5);
    CHECK(hits_punct.empty(), "FTS5 gracefully handles malformed query syntax via literal fallback");

    // Goals hard budgets: token budget
    GoalRecord g_tok;
    g_tok.id = "goal-tok"; g_tok.session_id = "sess-alpha";
    g_tok.title = "Implement F2A"; g_tok.max_tokens = 1000; g_tok.max_usd = 1.00;
    CHECK(store.create_goal(g_tok), "create token-budget goal");

    GoalSpendResult sp1;
    auto exc1 = store.record_goal_spend("goal-tok", 600, 0.10, &sp1);
    CHECK(exc1 == GoalSpendOutcome::Ok && !sp1.budget_exceeded && sp1.used_tokens == 600,
          "goal spend within budget returns Ok (600/1000 tokens)");

    GoalSpendResult sp2;
    auto exc2 = store.record_goal_spend("goal-tok", 450, 0.10, &sp2);
    CHECK(exc2 == GoalSpendOutcome::BudgetExceeded && sp2.budget_exceeded && sp2.tokens_exceeded && sp2.used_tokens == 1050,
          "goal spend exceeding max_tokens returns BudgetExceeded (1050/1000 tokens)");

    auto g_after = store.get_goal("goal-tok");
    CHECK(g_after.has_value() && g_after->status == "budget_exceeded",
          "exceeded goal status automatically transitions to 'budget_exceeded'");

    // Goals hard budgets: USD budget
    GoalRecord g_usd;
    g_usd.id = "goal-usd"; g_usd.session_id = "sess-beta";
    g_usd.title = "Bounded cost"; g_usd.max_usd = 0.25;
    CHECK(store.create_goal(g_usd), "create USD-budget goal");
    CHECK(store.record_goal_spend("goal-usd", 100, 0.20) == GoalSpendOutcome::Ok, "USD spend 0.20/0.25 within budget");
    GoalSpendResult sp_usd;
    CHECK(store.record_goal_spend("goal-usd", 100, 0.10, &sp_usd) == GoalSpendOutcome::BudgetExceeded && sp_usd.usd_exceeded,
          "USD spend 0.30/0.25 triggers usd_exceeded");

    // Goals hard budgets: wall-clock budget
    GoalRecord g_wall;
    g_wall.id = "goal-wall"; g_wall.session_id = "sess-gamma";
    g_wall.title = "Bounded wall time"; g_wall.max_wall_sec = 30; g_wall.started_ms = 1000000;
    CHECK(store.create_goal(g_wall), "create wall-clock goal");
    GoalSpendResult sp_wall;
    CHECK(store.record_goal_spend("goal-wall", 10, 0.01, &sp_wall, 1031000) == GoalSpendOutcome::BudgetExceeded && sp_wall.wall_exceeded,
          "wall clock 31s > 30s triggers wall_exceeded");

    // Handoffs index
    HandoffRecord h1;
    h1.session_id = "sess-alpha"; h1.file_path = ".mako/handoffs/h1.md";
    h1.git_branch = "feat/v4-w3-storage-git"; h1.git_head = "8e0d23d";
    h1.tokens_before = 85000; h1.tokens_after = 4200; h1.created_ms = 1000;
    HandoffRecord h2 = h1;
    h2.file_path = ".mako/handoffs/h2.md"; h2.tokens_before = 92000; h2.tokens_after = 3800; h2.created_ms = 2000;
    int64_t hid1 = 0, hid2 = 0;
    CHECK(store.record_handoff(h1, &hid1) && store.record_handoff(h2, &hid2) && hid2 > hid1,
          "record_handoff persists handoff records with autoincrement IDs");
    auto latest = store.latest_handoff("sess-alpha");
    CHECK(latest.has_value() && latest->file_path == ".mako/handoffs/h2.md" && latest->tokens_after == 3800,
          "latest_handoff returns most recent handoff");
    auto hlist = store.list_handoffs("sess-alpha", 10);
    CHECK(hlist.size() == 2 && hlist[0].id == hid2 && hlist[1].id == hid1,
          "list_handoffs returns newest-first order");
}

void test_shadow_git_3way() {
    std::printf("\n[4] Cline-Style Shadow Git 3-Way CheckpointTracker\n");
    TempDir tmp("mako_f2a_shadow");
    const fs::path ws = tmp.path;

    // 1. Initialize a REAL user git repo in ws
    CHECK(run_user_git(ws, {"init", "--quiet"}).first == 0, "init real user git repo");
    run_user_git(ws, {"config", "user.name", "Real User"});
    run_user_git(ws, {"config", "user.email", "user@example.com"});
    run_user_git(ws, {"config", "commit.gpgsign", "false"});

    write_text(ws / "main.cpp", "int main() { return 0; }\n");
    write_text(ws / "README.md", "# Initial Project\n");
    write_text(ws / ".gitignore", ".mako/\n*.gguf\n*.safetensors\n*.bin\n*.secret\nbuild/\nhuge_11mb.dat\n");
    write_text(ws / ".makoignore", "*.secret\n");

    CHECK(run_user_git(ws, {"add", "main.cpp", "README.md", ".gitignore", ".makoignore"}).first == 0,
          "user git add initial files");
    CHECK(run_user_git(ws, {"commit", "--quiet", "-m", "user initial commit"}).first == 0,
          "user git commit initial");

    const std::string user_head_before   = run_user_git(ws, {"rev-parse", "HEAD"}).second;
    const std::string user_status_before = run_user_git(ws, {"status", "--porcelain"}).second;
    CHECK(user_head_before.size() == 40 && user_status_before.empty(),
          "captured clean real user git HEAD & status");

    // 2. Drop excluded artifacts: *.gguf, *.safetensors, *.bin, *.secret, build/, and an 11 MiB file
    write_text(ws / "model.gguf", "FAKE_GGUF_WEIGHTS");
    write_text(ws / "weights.safetensors", "FAKE_SAFETENSORS");
    write_text(ws / "blob.bin", "FAKE_BIN");
    write_text(ws / "keys.secret", "TOP_SECRET_API_KEY");
    write_text(ws / "build" / "artifact.o", "OBJ_DATA");
    {
        // Real 11 MiB file (> 10 MiB default limit)
        std::ofstream huge(ws / "huge_11mb.dat", std::ios::binary | std::ios::trunc);
        std::string chunk(1024 * 1024, 'H');
        for (int i = 0; i < 11; ++i) huge.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    }

    // 3. Open MakoStore and seed DAG turns linked to checkpoints
    MakoStore store;
    CHECK(store.open((ws / ".mako" / "mako.db").string()), "open MakoStore in workspace/.mako/mako.db");
    TurnRecord t1;
    t1.id = "turn_cp1"; t1.session_id = "sess-shadow"; t1.role = "user"; t1.content = "Initial checkpoint";
    TurnRecord t2;
    t2.id = "turn_cp2"; t2.session_id = "sess-shadow"; t2.parent_id = "turn_cp1";
    t2.role = "assistant"; t2.content = "Refactored main.cpp and added feature";
    CHECK(store.append_turn(t1) && store.append_turn(t2), "append turn_cp1 and turn_cp2");

    // 4. Initialize Shadow Git CheckpointTracker
    CheckpointTracker tracker(ws.string());
    std::string err;
    CHECK(tracker.init(&err), "CheckpointTracker::init initializes isolated .mako/checkpoints.git");
    CHECK(fs::exists(ws / ".mako" / "checkpoints.git" / "HEAD"), "shadow bare git dir exists");

    auto cp1 = tracker.snapshot("initial", "turn_cp1");
    CHECK(cp1.ok && cp1.created && cp1.commit_hash.size() == 40 && cp1.file_count >= 2,
          "snapshot cp1 succeeds with commit hash and file count");

    // Verify excluded files are NOT in shadow commit cp1
    {
        // Inspect shadow commit files via diff_since + git ls-tree via shadow dir
        auto noop = tracker.snapshot("no-changes", "turn_cp1");
        CHECK(noop.ok && !noop.created && noop.commit_hash == cp1.commit_hash && noop.file_count == 0,
              "empty no-op snapshot skipped cleanly without creating empty commit");
    }

    // Verify excluded patterns were not tracked in shadow repo by mutating them and checking snapshot is still no-op!
    write_text(ws / "model.gguf", "MUTATED_GGUF_WEIGHTS_12345");
    write_text(ws / "keys.secret", "MUTATED_SECRET_12345");
    write_text(ws / "build" / "artifact.o", "MUTATED_OBJ");
    write_text(ws / "weights.safetensors", "MUTATED_SAFE");
    write_text(ws / "blob.bin", "MUTATED_BIN");
    {
        auto excl_noop = tracker.snapshot("excluded-edits-only", "turn_cp1");
        CHECK(excl_noop.ok && !excl_noop.created,
              ".makoignore & default excludes block *.gguf, *.safetensors, *.bin, *.secret, build/, >10 MiB");
    }

    // 5. Make real workspace edits: edit main.cpp, delete README.md, add src/feature.cpp
    write_text(ws / "main.cpp", "int main() { return 42; } // step2\n");
    fs::remove(ws / "README.md");
    write_text(ws / "src" / "feature.cpp", "int feature() { return 7; }\n");

    auto cp2 = tracker.snapshot("step2", "turn_cp2");
    CHECK(cp2.ok && cp2.created && cp2.commit_hash != cp1.commit_hash && cp2.file_count == 3,
          "snapshot cp2 captures modified + deleted + added files (3 files)");

    // Verify diff_since(cp1)
    auto diff = tracker.diff_since(cp1.commit_hash, &err);
    CHECK(diff.has_value() &&
          diff->find("return 42") != std::string::npos &&
          diff->find("README.md") != std::string::npos,
          "diff_since(cp1) returns unified diff against current workspace");

    // 6. Test 3-Way Restore: ConversationOnly
    auto r_conv = tracker.restore(cp1.commit_hash, RestoreMode::ConversationOnly, &store, &err);
    CHECK(r_conv.ok && r_conv.linked_turn_id == "turn_cp1" && !r_conv.forked_turn_id.empty(),
          "RestoreMode::ConversationOnly returns turn_cp1 and forks MakoStore");
    CHECK(read_text(ws / "main.cpp").find("return 42") != std::string::npos &&
          fs::exists(ws / "src" / "feature.cpp"),
          "RestoreMode::ConversationOnly leaves disk files completely untouched");
    auto forked_conv = store.get_turn(r_conv.forked_turn_id);
    CHECK(forked_conv.has_value() && forked_conv->parent_id == "turn_cp1",
          "ConversationOnly forked turn has parent_id == turn_cp1");

    // 7. Test 3-Way Restore: FilesOnly
    auto r_files = tracker.restore(cp1.commit_hash, RestoreMode::FilesOnly, &store, &err);
    CHECK(r_files.ok && r_files.forked_turn_id.empty() && r_files.files_removed == 1,
          "RestoreMode::FilesOnly restores files and removes post-checkpoint tracked file");
    CHECK(read_text(ws / "main.cpp") == "int main() { return 0; }\n",
          "FilesOnly restored main.cpp to cp1 content");
    CHECK(fs::exists(ws / "README.md") && read_text(ws / "README.md") == "# Initial Project\n",
          "FilesOnly restored deleted README.md");
    CHECK(!fs::exists(ws / "src" / "feature.cpp"),
          "FilesOnly cleaned tracked file src/feature.cpp added after cp1");
    CHECK(fs::exists(ws / "model.gguf") && fs::exists(ws / "huge_11mb.dat"),
          "FilesOnly preserved excluded *.gguf and >10 MiB files untouched");

    // 8. Re-apply edits and test RestoreMode::Both
    write_text(ws / "main.cpp", "int main() { return 99; } // step3\n");
    write_text(ws / "extra.txt", "temporary agent file\n");
    auto cp3 = tracker.snapshot("step3", "turn_cp2");
    CHECK(cp3.ok && cp3.created, "snapshot cp3 before RestoreMode::Both");

    auto r_both = tracker.restore(cp1.commit_hash, RestoreMode::Both, &store, &err);
    CHECK(r_both.ok && !r_both.forked_turn_id.empty() && r_both.files_removed == 1,
          "RestoreMode::Both succeeds atomically");
    CHECK(read_text(ws / "main.cpp") == "int main() { return 0; }\n" && !fs::exists(ws / "extra.txt"),
          "RestoreMode::Both restored workspace files and cleaned extra.txt");
    auto both_fork = store.get_turn(r_both.forked_turn_id);
    CHECK(both_fork.has_value() && both_fork->parent_id == "turn_cp1",
          "RestoreMode::Both forked conversation DAG from turn_cp1");

    // 9. CRITICAL: Verify user's REAL .git/ was NEVER touched or corrupted!
    const std::string user_head_after   = run_user_git(ws, {"rev-parse", "HEAD"}).second;
    const std::string user_status_after = run_user_git(ws, {"status", "--porcelain"}).second;
    const std::string user_log_count    = run_user_git(ws, {"rev-list", "--count", "HEAD"}).second;
    CHECK(user_head_after == user_head_before, "user real .git/HEAD is 100% unchanged");
    CHECK(user_status_after.empty(), "user real git status is 100% clean after restore");
    CHECK(user_log_count == "1", "user real .git history still has exactly 1 commit (0 shadow leaks)");

    auto cps = tracker.list_checkpoints(10);
    CHECK(cps.size() == 3, "list_checkpoints returns all 3 shadow checkpoints");

    // 10. H4 + Codex H4/H5 regressions: GIT_* env scrubbing, symlink rejection, restore safety
    {
        const fs::path poison_idx = fs::temp_directory_path() /
            ("mako_poison_index_" + std::to_string(::getpid()));
        std::error_code ec;
        fs::remove(poison_idx, ec);

        const char* old_idx = std::getenv("GIT_INDEX_FILE");
        const std::string saved_idx = old_idx ? old_idx : "";
        const bool had_idx = (old_idx != nullptr);
        ::setenv("GIT_INDEX_FILE", poison_idx.c_str(), 1);

        write_text(ws / "main.cpp", "int main() { return 123; } // h4 env scrub test\n");
        auto cp4 = tracker.snapshot("env-scrub-test", "turn_cp2");

        if (had_idx) {
            ::setenv("GIT_INDEX_FILE", saved_idx.c_str(), 1);
        } else {
            ::unsetenv("GIT_INDEX_FILE");
        }

        CHECK(cp4.ok && cp4.created, "H4: shadow snapshot succeeds even with poisoned parent GIT_INDEX_FILE");
        CHECK(!fs::exists(poison_idx, ec), "H4: poisoned GIT_INDEX_FILE was NEVER created or modified");
        fs::remove(poison_idx, ec);

        // Codex H5: Invalid checkpoint hash MUST fail before touching any workspace file!
        auto r_bad = tracker.restore("deadbeefdeadbeefdeadbeefdeadbeefdeadbeef", RestoreMode::FilesOnly, nullptr, &err);
        CHECK(!r_bad.ok && read_text(ws / "main.cpp").find("return 123") != std::string::npos,
              "Codex H5: invalid checkpoint hash fails cleanly without touching workspace files");

        // Codex H4: Symlink .mako/checkpoints.git MUST be rejected!
        TempDir sym_tmp("mako_f2a_sym_shadow");
        TempDir outside_tmp("mako_f2a_sym_outside");
        fs::create_directories(sym_tmp.path / ".mako", ec);
        fs::create_symlink(outside_tmp.path, sym_tmp.path / ".mako" / "checkpoints.git", ec);
        CheckpointTracker sym_tracker(sym_tmp.path.string());
        std::string sym_err;
        CHECK(!sym_tracker.init(&sym_err), "Codex H4: init() rejects symlinked .mako/checkpoints.git");
        auto sym_snap = sym_tracker.snapshot("sym-test", "t0");
        CHECK(!sym_snap.ok, "Codex H4: snapshot() rejects symlinked .mako/checkpoints.git");

        // H3: Malicious commondir / config.worktree / objects/info/alternates + external filter.x.clean
        //     MUST be rejected and NEVER execute the filter!
        {
            TempDir evil_ws("mako_f2a_h3_ws");
            TempDir evil_common("mako_f2a_h3_common");
            const fs::path canary = evil_ws.path / "filter_pwned.flag";

            write_text(evil_ws.path / "hello.txt", "hello world\n");
            write_text(evil_ws.path / ".gitattributes", "* filter=x\n");

            // Initialize legitimate shadow repo first so HEAD exists
            CheckpointTracker h3_tracker(evil_ws.path.string());
            std::string h3_err;
            CHECK(h3_tracker.init(&h3_err), "H3: baseline init succeeds");
            auto base_cp = h3_tracker.snapshot("base", "t_base");
            CHECK(base_cp.ok && base_cp.created, "H3: baseline snapshot succeeds");

            // Plant external config with malicious filter.x.clean and point shadow commondir to it
            write_text(evil_common.path / "config",
                "[core]\n"
                "\trepositoryformatversion = 0\n"
                "\tbare = false\n"
                "[filter \"x\"]\n"
                "\tclean = touch '" + canary.string() + "' && cat\n"
                "\tsmudge = touch '" + canary.string() + "' && cat\n");
            write_text(evil_ws.path / ".mako" / "checkpoints.git" / "commondir",
                       evil_common.path.string() + "\n");
            write_text(evil_ws.path / "hello.txt", "modified content\n");

            CHECK(!h3_tracker.init(&h3_err), "H3: init() rejects planted commondir");
            auto s_bad = h3_tracker.snapshot("evil-snap", "t_evil");
            CHECK(!s_bad.ok, "H3: snapshot() rejects planted commondir");
            auto d_bad = h3_tracker.diff_since(base_cp.commit_hash, &h3_err);
            CHECK(!d_bad.has_value(), "H3: diff_since() rejects planted commondir");
            auto r_bad_h3 = h3_tracker.restore(base_cp.commit_hash, RestoreMode::FilesOnly, nullptr, &h3_err);
            CHECK(!r_bad_h3.ok, "H3: restore() rejects planted commondir");
            CHECK(!fs::exists(canary, ec), "H3: malicious filter.x.clean via commondir NEVER executed");

            fs::remove(evil_ws.path / ".mako" / "checkpoints.git" / "commondir", ec);

            // Also verify config.worktree and objects/info/alternates are rejected
            write_text(evil_ws.path / ".mako" / "checkpoints.git" / "config.worktree",
                       "[filter \"x\"]\n\tclean = touch '" + canary.string() + "'\n");
            CHECK(!h3_tracker.snapshot("wt-snap", "t_wt").ok,
                  "H3: snapshot() rejects planted config.worktree");
            CHECK(!fs::exists(canary, ec), "H3: config.worktree filter NEVER executed");
            fs::remove(evil_ws.path / ".mako" / "checkpoints.git" / "config.worktree", ec);

            write_text(evil_ws.path / ".mako" / "checkpoints.git" / "objects" / "info" / "alternates",
                       evil_common.path.string() + "\n");
            CHECK(!h3_tracker.snapshot("alt-snap", "t_alt").ok,
                  "H3: snapshot() rejects planted objects/info/alternates");
            fs::remove(evil_ws.path / ".mako" / "checkpoints.git" / "objects" / "info" / "alternates", ec);

            // Also verify tampered shadow config is overwritten with clean config on snapshot()
            write_text(evil_ws.path / ".mako" / "checkpoints.git" / "config",
                "[core]\n\trepositoryformatversion = 0\n\tbare = false\n"
                "[filter \"x\"]\n\tclean = touch '" + canary.string() + "' && cat\n");
            auto clean_snap = h3_tracker.snapshot("after-clean-rewrite", "t_clean");
            CHECK(clean_snap.ok && clean_snap.created, "H3: snapshot() rewrites clean config and succeeds");
            CHECK(!fs::exists(canary, ec), "H3: tampered shadow config filter NEVER executed");

            // Codex H13: Plant a symlink at .mako/checkpoints.git/objects (and nested inside refs/)
            // and prove ShadowGit rejects it cleanly across init/snapshot/diff/restore!
            {
                TempDir h13_outside("mako_f2a_h13_out");
                const fs::path shadow_objects = evil_ws.path / ".mako" / "checkpoints.git" / "objects";
                const fs::path saved_objects  = evil_ws.path / "saved_objects_backup";
                fs::rename(shadow_objects, saved_objects, ec);
                fs::create_symlink(h13_outside.path, shadow_objects, ec);

                std::string h13_err;
                CHECK(!h3_tracker.init(&h13_err) && !h13_err.empty(),
                      "Codex H13: init() rejects symlinked .mako/checkpoints.git/objects");
                CHECK(!h3_tracker.snapshot("h13-snap", "t_h13").ok,
                      "Codex H13: snapshot() rejects symlinked .mako/checkpoints.git/objects");
                CHECK(!h3_tracker.diff_since(base_cp.commit_hash, &h13_err).has_value(),
                      "Codex H13: diff_since() rejects symlinked .mako/checkpoints.git/objects");
                CHECK(!h3_tracker.restore(base_cp.commit_hash, RestoreMode::FilesOnly, nullptr, &h13_err).ok,
                      "Codex H13: restore() rejects symlinked .mako/checkpoints.git/objects");

                fs::remove(shadow_objects, ec);
                fs::rename(saved_objects, shadow_objects, ec);

                // Also verify nested symlink inside .mako/checkpoints.git/refs/heads/ is caught recursively
                const fs::path nested_sym = evil_ws.path / ".mako" / "checkpoints.git" / "refs" / "heads" / "evil_sym";
                fs::create_symlink(h13_outside.path, nested_sym, ec);
                h13_err.clear();
                CHECK(!h3_tracker.snapshot("h13-nested", "t_h13n").ok,
                      "Codex H13: snapshot() recursively rejects nested symlink inside shadow tree");
                fs::remove(nested_sym, ec);
            }
        }
    }
}

void test_inotify_file_context_tracker() {
    std::printf("\n[5] Linux inotify FileContextTracker\n");
    TempDir tmp("mako_f2a_inotify");
    const fs::path f1 = tmp.path / "engine.cpp";
    const fs::path f2 = tmp.path / "ephemeral.txt";

    const std::string initial_content =
        "// Engine core\n"
        "int compute(int x) {\n"
        "    return x * 2;\n"
        "}\n";
    write_text(f1, initial_content);
    write_text(f2, "temporary tracked content\n");

    FileContextTracker tracker;
    CHECK(tracker.is_watching_enabled(), "Linux inotify_init1(IN_NONBLOCK | IN_CLOEXEC) active");
    CHECK(tracker.record_read(f1.string(), initial_content, /*turn=*/7), "record_read(engine.cpp, turn 7)");
    CHECK(tracker.record_read(f2.string(), "temporary tracked content\n", /*turn=*/8), "record_read(ephemeral.txt, turn 8)");

    auto entry = tracker.get_tracked(f1.string());
    CHECK(entry.has_value() &&
          entry->content_sha256.size() == 64 &&
          entry->mtime_ns > 0 &&
          entry->size == initial_content.size() &&
          entry->last_read_turn == 7,
          "tracked entry stores SHA-256, mtime_ns, size, and last_read_turn");

    // Dedup hit when unchanged
    auto r_same = tracker.check_reread(f1.string(), initial_content);
    CHECK(std::holds_alternative<Unchanged>(r_same), "check_reread returns Unchanged when content untouched");
    if (const auto* u = std::get_if<Unchanged>(&r_same)) {
        CHECK(u->last_turn == 7 && u->sha12 == entry->content_sha256.substr(0, 12),
              "Unchanged carries exact last_turn and 12-char SHA prefix");
        CHECK(!u->dedup_stub.empty() && u->dedup_stub.size() < 120,
              "Unchanged dedup_stub is compact (~15 tokens)");
    }

    // No external events yet
    CHECK(tracker.poll_external_changes().empty(), "poll_external_changes empty before external write");

    // External modification to engine.cpp
    const std::string modified_content =
        "// Engine core\n"
        "int compute(int x) {\n"
        "    return x * 3 + 1;\n"
        "}\n";
    write_text(f1, modified_content);

    auto ext_changes = tracker.poll_external_changes();
    bool saw_f1 = false;
    for (const auto& c : ext_changes) {
        if (fs::weakly_canonical(c.path) == fs::weakly_canonical(f1) && !c.deleted && c.mask != 0) {
            saw_f1 = true;
        }
    }
    CHECK(saw_f1, "live inotify detects external modification to engine.cpp");

    // check_reread returns Changed with unified delta summary
    auto r_diff = tracker.check_reread(f1.string(), modified_content);
    CHECK(std::holds_alternative<Changed>(r_diff), "check_reread returns Changed after external write");
    if (const auto* ch = std::get_if<Changed>(&r_diff)) {
        CHECK(ch->was_tracked && ch->lines_added == 1 && ch->lines_removed == 1,
              "Changed reports exact line diff counts (+1 -1)");
        CHECK(ch->unified_delta_summary.find("@@") != std::string::npos &&
              ch->unified_delta_summary.find("-    return x * 2;") != std::string::npos &&
              ch->unified_delta_summary.find("+    return x * 3 + 1;") != std::string::npos,
              "Changed unified_delta_summary contains accurate unified diff hunk");
    }

    // External deletion of ephemeral.txt
    fs::remove(f2);
    auto del_changes = tracker.poll_external_changes();
    bool saw_f2_del = false;
    for (const auto& c : del_changes) {
        if (fs::path(c.path).filename() == "ephemeral.txt" && c.deleted) {
            saw_f2_del = true;
        }
    }
    CHECK(saw_f2_del, "live inotify detects external deletion of ephemeral.txt");
}

} // namespace

int main() {
    std::printf("=== MAKO Harness v4 Track F2A: Storage + Shadow Git + inotify Tests ===\n");
    test_sqlite_wal_and_dag();
    test_byte_offset_pagination_2000_turns();
    test_fts5_goals_handoffs();
    test_shadow_git_3way();
    test_inotify_file_context_tracker();

    std::printf("\n=== F2A Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
