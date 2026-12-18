// Comprehensive unit tests for Workstream P3:
//   - Deterministic Insights Rule Engine (6 rules + top-4 cap + score/id priority + rule briefing)
//   - Fast Metadata-Only Handoff Age Index (.harness/handoffs/* + .claude/handoffs/*.md, mtime cache,
//     RACY=2s guard, LRU cap=256, >240m old detection, broken symlink & chmod-000 safety)
//   - Strict Loopback LLM URL Validator (127.0.0.1, localhost, [::1] only; rejects https/external/userinfo)
//   - AgentCenter 5-Rule SLM Briefing Guard (<think>/<|...|> stripping, 5 rules in exact order, fallback)
//   - 6-Stage Monotonic Handoff-Pickup State Machine (strict transitions + failure recovery metadata)

#include "harness/insights.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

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

#define CHECK_NEAR(a, b, eps)                                                                 \
    do {                                                                                      \
        ++g_tests_run;                                                                        \
        double _va = static_cast<double>(a);                                                  \
        double _vb = static_cast<double>(b);                                                  \
        if (std::fabs(_va - _vb) <= static_cast<double>(eps)) {                               \
            ++g_tests_passed;                                                                 \
        } else {                                                                              \
            ++g_tests_failed;                                                                 \
            std::fprintf(stderr, "[FAIL] %s:%d: CHECK_NEAR(%s=%.6f, %s=%.6f, eps=%.6f)\n",    \
                         __FILE__, __LINE__, #a, _va, #b, _vb, static_cast<double>(eps));     \
        }                                                                                     \
    } while (0)

bool vec_contains(const std::vector<std::string>& v, const std::string& needle) {
    for (const auto& s : v) {
        if (s == needle) return true;
    }
    return false;
}

wh::Space make_space_with_pane(const std::string& space_id,
                               const std::string& pane_id,
                               const std::string& pane_name,
                               const std::string& repo_path = "") {
    wh::Space sp;
    sp.id        = space_id;
    sp.name      = "repo-" + space_id;
    sp.repo_path = repo_path;
    wh::PaneSession p;
    p.id       = pane_id;
    p.space_id = space_id;
    p.name     = pane_name;
    p.state    = wh::PaneState::Working;
    sp.panes.push_back(std::move(p));
    return sp;
}

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const std::string& tag) {
        const auto base = std::filesystem::temp_directory_path();
        const auto uniq = std::to_string(static_cast<long long>(::getpid())) + "_" +
                          std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        path = base / ("wh_p3_" + tag + "_" + uniq);
        std::filesystem::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        // Restore permissions on any chmod-000 test files before cleanup
        for (auto it = std::filesystem::recursive_directory_iterator(
                 path, std::filesystem::directory_options::skip_permission_denied, ec);
             !ec && it != std::filesystem::recursive_directory_iterator();
             it.increment(ec)) {
            std::error_code pec;
            ::chmod(it->path().c_str(), 0700);
            (void)pec;
        }
        std::filesystem::remove_all(path, ec);
    }
};

void touch_file(const std::filesystem::path& p, const std::string& content = "handoff") {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream ofs(p);
    ofs << content;
}

// ============================================================================
// 1. Deterministic Rule Engine (6 rules + top-4 cap + sorting + rule briefing)
// ============================================================================

void test_rule_engine_all_6_rules_and_priority() {
    // 1a. Healthy baseline -> 0 findings, clean rule briefing
    {
        auto sp = make_space_with_pane("sp1", "sp1:p1", "worker-ok");
        sp.panes[0].cockpit.effective_ctx_pct = 35.0f;
        sp.panes[0].cockpit.reread_share_pct  = 25.0f;
        sp.panes[0].cockpit.loop_repeated_max = 2; // below 3
        wh::MachineHealth mh;
        mh.available      = true;
        mh.mem_used_pct   = 60.0f;
        mh.pressure_level = 0;

        auto findings = wh::evaluate_insights({sp}, mh);
        CHECK(findings.empty());
        const std::string brief = wh::format_rule_briefing(findings);
        CHECK(brief.size() >= 20 && brief.size() <= 420);
    }

    // 1b. Rule 1: tool_loop (high, score 100, loop_repeated_max >= 3, picks worst pane)
    {
        auto sp = make_space_with_pane("sp1", "sp1:p1", "alpha-pane");
        sp.panes[0].cockpit.loop_repeated_max = 3;
        wh::PaneSession p2;
        p2.id                        = "sp1:p2";
        p2.space_id                  = "sp1";
        p2.name                      = "beta-pane";
        p2.cockpit.loop_repeated_max = 5;
        sp.panes.push_back(p2);

        auto findings = wh::evaluate_insights({sp});
        CHECK(findings.size() == 1);
        CHECK(findings[0].id == "tool_loop");
        CHECK(findings[0].severity == "high");
        CHECK(findings[0].score == 100u);
        CHECK(vec_contains(findings[0].must, "beta-pane"));
        CHECK(vec_contains(findings[0].must, "5"));
    }

    // 1c. Rule 2: memory_95 (RAM >= 95%, PSI stall pressure_level == 2, unavailable guard)
    {
        // Unavailable machine never triggers even if mem_used_pct == 99
        wh::MachineHealth unavail;
        unavail.available      = false;
        unavail.mem_used_pct   = 99.0f;
        unavail.pressure_level = 2;
        CHECK(wh::evaluate_insights({}, unavail).empty());

        // RAM >= 95%
        wh::MachineHealth high_ram;
        high_ram.available      = true;
        high_ram.mem_used_pct   = 96.2f;
        high_ram.pressure_level = 2;
        auto f_ram = wh::evaluate_insights({}, high_ram);
        CHECK(f_ram.size() == 1);
        CHECK(f_ram[0].id == "memory_95");
        CHECK(f_ram[0].severity == "high");
        CHECK(f_ram[0].score == 95u);
        CHECK(vec_contains(f_ram[0].must, "96%"));

        // pressure_level == 2 via PSI full stall (RAM < 95%)
        wh::MachineHealth psi_stall;
        psi_stall.available      = true;
        psi_stall.mem_used_pct   = 78.0f;
        psi_stall.psi_mem_full10 = 12.5f;
        psi_stall.pressure_level = 2;
        auto f_psi = wh::evaluate_insights({}, psi_stall);
        CHECK(f_psi.size() == 1);
        CHECK(f_psi[0].id == "memory_95");
        CHECK(f_psi[0].score == 95u);
        CHECK(vec_contains(f_psi[0].must, "PSI"));
        CHECK(vec_contains(f_psi[0].must, "12.5%"));
    }

    // 1d. Rule 3: prefix_break (high, score 90, prefix_mutations > 0)
    {
        auto sp = make_space_with_pane("sp1", "sp1:p1", "cache-pane");
        sp.panes[0].cockpit.prefix_mutations = 3;
        auto findings = wh::evaluate_insights({sp});
        CHECK(findings.size() == 1);
        CHECK(findings[0].id == "prefix_break");
        CHECK(findings[0].severity == "high");
        CHECK(findings[0].score == 90u);
        CHECK(vec_contains(findings[0].must, "3"));
    }

    // 1e. Rule 4: handoff_due (high 85 if >= 75%, medium 70 if 50..74% with old/no handoff)
    {
        // High (85): effective_ctx_pct >= 75%
        auto sp = make_space_with_pane("sp1", "sp1:p1", "ctx-heavy");
        sp.panes[0].cockpit.effective_ctx_pct = 82.0f;
        sp.panes[0].cockpit.verdict           = wh::CockpitVerdict::Handoff;
        auto f_hi = wh::evaluate_insights({sp});
        CHECK(f_hi.size() == 1);
        CHECK(f_hi[0].id == "handoff_due");
        CHECK(f_hi[0].severity == "high");
        CHECK(f_hi[0].score == 85u);
        CHECK(vec_contains(f_hi[0].must, "ctx-heavy"));
        CHECK(vec_contains(f_hi[0].must, "82%"));

        // Medium (70): effective_ctx_pct == 60%, verdict == Compactar, handoff_age_min > 240
        sp.panes[0].cockpit.effective_ctx_pct = 60.0f;
        sp.panes[0].cockpit.verdict           = wh::CockpitVerdict::Compactar;
        sp.panes[0].cockpit.handoff_age_min   = 260.0;
        auto f_med = wh::evaluate_insights({sp});
        CHECK(f_med.size() == 1);
        CHECK(f_med[0].id == "handoff_due");
        CHECK(f_med[0].severity == "medium");
        CHECK(f_med[0].score == 70u);
        CHECK(vec_contains(f_med[0].must, "ctx-heavy"));
        CHECK(vec_contains(f_med[0].must, "60%"));

        // Fresh handoff (30 min <= 240 min) with Compactar at 60% -> does NOT fire
        sp.panes[0].cockpit.handoff_age_min = 30.0;
        CHECK(wh::evaluate_insights({sp}).empty());

        // No handoff (-1.0) at 50% -> fires medium (70)
        sp.panes[0].cockpit.effective_ctx_pct = 50.0f;
        sp.panes[0].cockpit.handoff_age_min   = -1.0;
        auto f_no_h = wh::evaluate_insights({sp});
        CHECK(f_no_h.size() == 1);
        CHECK(f_no_h[0].id == "handoff_due");
        CHECK(f_no_h[0].score == 70u);
    }

    // 1f. Rule 5: reread_high (medium, score 60, reread_share_pct >= 60%)
    {
        auto sp = make_space_with_pane("sp1", "sp1:p1", "reread-pane");
        sp.panes[0].cockpit.reread_share_pct = 59.9f;
        CHECK(wh::evaluate_insights({sp}).empty());

        sp.panes[0].cockpit.reread_share_pct = 72.0f;
        auto findings = wh::evaluate_insights({sp});
        CHECK(findings.size() == 1);
        CHECK(findings[0].id == "reread_high");
        CHECK(findings[0].severity == "medium");
        CHECK(findings[0].score == 60u);
        CHECK(vec_contains(findings[0].must, "72%"));
    }

    // 1g. Rule 6: age_8h (low, score 40, session_age_ms >= 8h)
    {
        auto sp = make_space_with_pane("sp1", "sp1:p1", "long-runner");
        wh::InsightOptions opts;
        opts.pane_session_age_ms["sp1:p1"] = wh::kSessionAgeAlertMs - 1;
        CHECK(wh::evaluate_insights({sp}, wh::MachineHealth{}, opts).empty());

        opts.pane_session_age_ms["sp1:p1"] = 9LL * 3600LL * 1000LL;
        auto findings = wh::evaluate_insights({sp}, wh::MachineHealth{}, opts);
        CHECK(findings.size() == 1);
        CHECK(findings[0].id == "age_8h");
        CHECK(findings[0].severity == "low");
        CHECK(findings[0].score == 40u);
        CHECK(vec_contains(findings[0].must, "9h"));

        // Derive session age from earliest pane event when explicit map not set
        wh::PaneEvent ev;
        ev.seq          = 1;
        ev.kind         = "user";
        ev.text         = "start";
        ev.timestamp_ms = 1000;
        sp.panes[0].events.push_back(ev);
        wh::InsightOptions opts_ev;
        opts_ev.now_ms = 1000 + 10LL * 3600LL * 1000LL;
        auto f_ev = wh::evaluate_insights({sp}, wh::MachineHealth{}, opts_ev);
        CHECK(f_ev.size() == 1);
        CHECK(f_ev[0].id == "age_8h");
        CHECK(vec_contains(f_ev[0].must, "10h"));
    }

    // 1h. All 6 rules firing -> capped to top 4, sorted by score desc
    {
        auto sp = make_space_with_pane("sp1", "sp1:p1", "storm-pane");
        sp.panes[0].cockpit.loop_repeated_max = 4;     // 100
        sp.panes[0].cockpit.prefix_mutations  = 2;     // 90
        sp.panes[0].cockpit.effective_ctx_pct = 80.0f; // 85
        sp.panes[0].cockpit.verdict           = wh::CockpitVerdict::Handoff;
        sp.panes[0].cockpit.reread_share_pct  = 75.0f; // 60

        wh::MachineHealth mh;
        mh.available      = true;
        mh.mem_used_pct   = 97.0f; // 95
        mh.pressure_level = 2;

        wh::InsightOptions opts;
        opts.pane_session_age_ms["sp1:p1"] = 11LL * 3600LL * 1000LL; // 40

        auto top4 = wh::evaluate_insights({sp}, mh, opts);
        CHECK(top4.size() == 4);
        CHECK(top4[0].id == "tool_loop"    && top4[0].score == 100u);
        CHECK(top4[1].id == "memory_95"    && top4[1].score == 95u);
        CHECK(top4[2].id == "prefix_break" && top4[2].score == 90u);
        CHECK(top4[3].id == "handoff_due"  && top4[3].score == 85u);

        // Deterministic rule briefing is 1-2 sentences and passes the guard itself!
        const std::string rule_brief = wh::format_rule_briefing(top4);
        const auto guard = wh::guard_briefing_answer(rule_brief, top4);
        CHECK(guard.accepted);
        CHECK(guard.rejected_reason.empty());
    }

    // 1i. Tie-break by id ascending when scores match
    {
        std::vector<wh::InsightFinding> tied = {
            {"z_rule", "medium", 70, "Z finding text.", {}},
            {"a_rule", "medium", 70, "A finding text.", {}},
            {"m_rule", "medium", 70, "M finding text.", {}},
            {"top_rule", "high", 95, "Top finding text.", {}},
            {"low_rule", "low",  40, "Low finding text.", {}}
        };
        wh::sort_and_cap_insights(tied, 4);
        CHECK(tied.size() == 4);
        CHECK(tied[0].id == "top_rule");
        CHECK(tied[1].id == "a_rule");
        CHECK(tied[2].id == "m_rule");
        CHECK(tied[3].id == "z_rule");
    }
}

// ============================================================================
// 2. Fast Metadata-Only Handoff Age Index + is_handoff_due
// ============================================================================

void test_handoff_age_index_and_due() {
    using FileClock = std::filesystem::file_time_type::clock;

    TempDir tmp("handoff_idx");
    wh::HandoffAgeIndex idx;

    // 2a. Missing handoff directories -> not found
    {
        const auto r = idx.lookup(tmp.path.string());
        CHECK(!r.found);
        CHECK(r.path.empty());
        CHECK_NEAR(r.age_min, -1.0, 1e-6);
        CHECK(!r.is_old);
    }

    // 2b. Scans .harness/handoffs/* AND .claude/handoffs/*.md (ignoring non-.md in .claude/handoffs)
    const auto repo1 = tmp.path / "repo1";
    const auto h_dir = repo1 / ".harness" / "handoffs";
    const auto c_dir = repo1 / ".claude" / "handoffs";
    std::filesystem::create_directories(h_dir);
    std::filesystem::create_directories(c_dir);

    const auto now = FileClock::now();

    // Put an old handoff (260 min ago) in .harness/handoffs/h-1.json
    const auto h1 = h_dir / "h-1.json";
    touch_file(h1, "{\"seq\":1}");
    std::filesystem::last_write_time(h1, now - std::chrono::minutes(260));
    // Put a non-.md file in .claude/handoffs/notes.txt with recent mtime (must be IGNORED!)
    const auto c_txt = c_dir / "notes.txt";
    touch_file(c_txt, "ignore me");
    std::filesystem::last_write_time(c_txt, now - std::chrono::minutes(1));
    // Set directory mtimes to 10 seconds ago so cache is NOT racy
    std::filesystem::last_write_time(h_dir, now - std::chrono::seconds(10));
    std::filesystem::last_write_time(c_dir, now - std::chrono::seconds(10));

    {
        const auto r = idx.lookup_at(repo1.string(), now);
        CHECK(r.found);
        CHECK(r.path == h1.string());
        CHECK(r.age_min > 259.0 && r.age_min < 261.0);
        CHECK(r.is_old);
        CHECK(idx.cache_misses() == 2); // h_dir + c_dir
        CHECK(idx.cache_hits() == 0);
    }

    // Second lookup with unchanged dir mtime (>= 2s old) -> BOTH cache hits!
    {
        const auto r = idx.lookup_at(repo1.string(), now);
        CHECK(r.found);
        CHECK(r.path == h1.string());
        CHECK(r.is_old);
        CHECK(idx.cache_hits() == 2);
        CHECK(idx.cache_misses() == 2);
    }

    // 2c. Add a fresher .claude/handoffs/latest.md (15 min ago) & bump c_dir mtime -> picks .md, not old
    const auto c_md = c_dir / "latest.md";
    touch_file(c_md, "# Handoff");
    std::filesystem::last_write_time(c_md, now - std::chrono::minutes(15));
    std::filesystem::last_write_time(c_dir, now - std::chrono::seconds(5)); // changed mtime, >= 2s old

    {
        const auto r = idx.lookup_at(repo1.string(), now);
        CHECK(r.found);
        CHECK(r.path == c_md.string());
        CHECK(r.age_min > 14.0 && r.age_min < 16.0);
        CHECK(!r.is_old);
        // h_dir was a cache hit (+1 -> 3), c_dir invalidated (+1 miss -> 3)
        CHECK(idx.cache_hits() == 3);
        CHECK(idx.cache_misses() == 3);
    }

    // 2d. RACY = 2s guard: dir mtime within 1 second of `now` forces rescan (no cache hit)
    std::filesystem::last_write_time(c_dir, now - std::chrono::seconds(1));
    {
        const uint64_t misses_before = idx.cache_misses();
        const uint64_t hits_before   = idx.cache_hits();
        (void)idx.lookup_at(repo1.string(), now); // populates with racy mtime
        const uint64_t misses_mid = idx.cache_misses();
        const uint64_t hits_mid   = idx.cache_hits();
        CHECK(misses_mid == misses_before + 1); // c_dir rescanned
        CHECK(hits_mid == hits_before + 1);     // h_dir still hit

        // Calling again while still within 2s racy window MUST rescan c_dir again!
        (void)idx.lookup_at(repo1.string(), now);
        CHECK(idx.cache_misses() == misses_mid + 1);
        CHECK(idx.cache_hits() == hits_mid + 1);

        // Once 3 seconds pass (outside RACY=2s), c_dir becomes a cache HIT!
        (void)idx.lookup_at(repo1.string(), now + std::chrono::seconds(3));
        CHECK(idx.cache_misses() == misses_mid + 1);
        CHECK(idx.cache_hits() == hits_mid + 3); // both h_dir and c_dir hit!
    }

    // 2e. Broken symlinks & chmod-000 unreadable file (proves metadata-only: never opens file!)
    const auto repo2  = tmp.path / "repo2";
    const auto h2_dir = repo2 / ".harness" / "handoffs";
    std::filesystem::create_directories(h2_dir);
    std::error_code sym_ec;
    std::filesystem::create_symlink(tmp.path / "does_not_exist_target.json",
                                    h2_dir / "broken.json", sym_ec);
    CHECK(!sym_ec);
    const auto unreadable = h2_dir / "secret.json";
    touch_file(unreadable, "never read this");
    ::chmod(unreadable.c_str(), 0000);
    std::filesystem::last_write_time(unreadable, now - std::chrono::minutes(30));
    std::filesystem::last_write_time(h2_dir, now - std::chrono::seconds(10));

    {
        const auto r = idx.lookup_at(repo2.string(), now);
        CHECK(r.found);
        CHECK(r.path == unreadable.string());
        CHECK(!r.is_old);
        CHECK(r.age_min > 29.0 && r.age_min < 31.0);
    }

    // Directory with ONLY broken symlink -> found == false, no exception
    const auto repo3  = tmp.path / "repo3";
    const auto h3_dir = repo3 / ".harness" / "handoffs";
    std::filesystem::create_directories(h3_dir);
    std::filesystem::create_symlink(tmp.path / "vanished.json", h3_dir / "dangling.json", sym_ec);
    {
        const auto r = idx.lookup_at(repo3.string(), now);
        CHECK(!r.found);
        CHECK(!r.is_old);
    }

    // 2f. LRU cap of 256 directories
    {
        wh::HandoffAgeIndex lru_idx; // default cap = 256
        for (int i = 0; i < 270; ++i) {
            const auto rdir = tmp.path / ("lru_repo_" + std::to_string(i));
            const auto d    = rdir / ".harness" / "handoffs";
            std::filesystem::create_directories(d);
            std::filesystem::last_write_time(d, now - std::chrono::seconds(10));
            (void)lru_idx.lookup_at(rdir.string(), now);
        }
        CHECK(lru_idx.cache_size() == wh::kHandoffCacheCap);
    }

    // 2g. is_handoff_due helper truth table
    {
        wh::CockpitSnapshot snap;
        wh::HandoffAgeResult no_handoff;
        wh::HandoffAgeResult fresh_handoff{true, "/tmp/h.json", 30.0, false};
        wh::HandoffAgeResult old_handoff{true, "/tmp/h.json", 245.0, true};

        // Low ctx (<50%), Ok verdict -> false even with no/old handoff
        snap.effective_ctx_pct = 49.9f;
        snap.verdict           = wh::CockpitVerdict::Ok;
        CHECK(!wh::is_handoff_due(snap, no_handoff));
        CHECK(!wh::is_handoff_due(snap, old_handoff));
        CHECK(!wh::is_handoff_due(snap, fresh_handoff));

        // >= 50% ctx, Compactar verdict -> true if no handoff or old, false if fresh
        snap.effective_ctx_pct = 50.0f;
        snap.verdict           = wh::CockpitVerdict::Compactar;
        CHECK(wh::is_handoff_due(snap, no_handoff));
        CHECK(wh::is_handoff_due(snap, old_handoff));
        CHECK(!wh::is_handoff_due(snap, fresh_handoff));

        // Verdict == Handoff -> ALWAYS true even with fresh handoff
        snap.effective_ctx_pct = 30.0f;
        snap.verdict           = wh::CockpitVerdict::Handoff;
        CHECK(wh::is_handoff_due(snap, fresh_handoff));
    }

    // 2h. Integration with evaluate_insights via InsightOptions::handoff_index
    {
        // repo1 has a fresh 15-min handoff -> 60% Compactar should NOT trigger handoff_due
        auto sp = make_space_with_pane("sp1", "sp1:p1", "indexed-pane", repo1.string());
        sp.panes[0].cockpit.effective_ctx_pct = 60.0f;
        sp.panes[0].cockpit.verdict           = wh::CockpitVerdict::Compactar;
        wh::InsightOptions opts;
        opts.handoff_index = &idx;
        CHECK(wh::evaluate_insights({sp}, wh::MachineHealth{}, opts).empty());
    }
}

// ============================================================================
// 3. Strict Loopback LLM URL Validator
// ============================================================================

void test_loopback_llm_url_validator() {
    // Accepted loopback URLs
    CHECK(wh::is_loopback_llm_url("http://127.0.0.1"));
    CHECK(wh::is_loopback_llm_url("http://127.0.0.1:8080"));
    CHECK(wh::is_loopback_llm_url("http://127.0.0.1:8080/v1/chat/completions"));
    CHECK(wh::is_loopback_llm_url("http://127.0.0.1:1/health?ok=1"));
    CHECK(wh::is_loopback_llm_url("http://127.0.0.1:65535/v1"));
    CHECK(wh::is_loopback_llm_url("http://localhost"));
    CHECK(wh::is_loopback_llm_url("http://localhost:11434/api/chat"));
    CHECK(wh::is_loopback_llm_url("http://LOCALHOST:8080/v1/completions"));
    CHECK(wh::is_loopback_llm_url("http://[::1]"));
    CHECK(wh::is_loopback_llm_url("http://[::1]:8080"));
    CHECK(wh::is_loopback_llm_url("http://[::1]:8080/v1/chat/completions"));

    // Rejected: non-http schemes
    CHECK(!wh::is_loopback_llm_url("https://127.0.0.1:8080/v1"));
    CHECK(!wh::is_loopback_llm_url("https://localhost:8080/v1"));
    CHECK(!wh::is_loopback_llm_url("https://[::1]:8080/v1"));
    CHECK(!wh::is_loopback_llm_url("file:///etc/passwd"));
    CHECK(!wh::is_loopback_llm_url("ws://127.0.0.1:8080"));

    // Rejected: non-loopback hosts / DNS rebinding / external IPs
    CHECK(!wh::is_loopback_llm_url("http://192.168.1.10:8080/v1"));
    CHECK(!wh::is_loopback_llm_url("http://10.0.0.1:8080/v1"));
    CHECK(!wh::is_loopback_llm_url("http://0.0.0.0:8080/v1"));
    CHECK(!wh::is_loopback_llm_url("http://127.0.0.2:8080/v1"));
    CHECK(!wh::is_loopback_llm_url("http://api.openai.com/v1/chat/completions"));
    CHECK(!wh::is_loopback_llm_url("http://127.0.0.1.evil.com/v1"));
    CHECK(!wh::is_loopback_llm_url("http://localhost.evil.com/v1"));
    CHECK(!wh::is_loopback_llm_url("http://[::ffff:127.0.0.1]:8080/v1"));
    CHECK(!wh::is_loopback_llm_url("http://[2001:db8::1]:8080/v1"));

    // Rejected: userinfo smuggling
    CHECK(!wh::is_loopback_llm_url("http://user@127.0.0.1:8080/v1"));
    CHECK(!wh::is_loopback_llm_url("http://user:pass@localhost:8080/v1"));
    CHECK(!wh::is_loopback_llm_url("http://127.0.0.1@evil.com/v1"));
    CHECK(!wh::is_loopback_llm_url("http://[::1]@evil.com/v1"));

    // Rejected: malformed ports / syntax / whitespace / backslashes
    CHECK(!wh::is_loopback_llm_url(""));
    CHECK(!wh::is_loopback_llm_url("http://"));
    CHECK(!wh::is_loopback_llm_url("http://::1:8080/v1"));
    CHECK(!wh::is_loopback_llm_url("http://[::1/v1"));
    CHECK(!wh::is_loopback_llm_url("http://127.0.0.1:0/v1"));
    CHECK(!wh::is_loopback_llm_url("http://127.0.0.1:65536/v1"));
    CHECK(!wh::is_loopback_llm_url("http://127.0.0.1:/v1"));
    CHECK(!wh::is_loopback_llm_url("http://127.0.0.1:abc/v1"));
    CHECK(!wh::is_loopback_llm_url("http://127.0.0.1:8080:9090/v1"));
    CHECK(!wh::is_loopback_llm_url("http://127.0.0.1?@evil.com"));
    CHECK(!wh::is_loopback_llm_url("http://127.0.0.1#evil.com"));
    CHECK(!wh::is_loopback_llm_url("http://127.0.0.1:8080/v1\\evil"));
    CHECK(!wh::is_loopback_llm_url("http://127.0.0.1:8080/v1 bad"));
    CHECK(!wh::is_loopback_llm_url("http://127.0.0.1:8080/v1\nX-Hdr: 1"));
}

// ============================================================================
// 4. AgentCenter 5-Rule SLM Briefing Guard + build_guarded_briefing
// ============================================================================

void test_five_rule_briefing_guard() {
    wh::InsightFinding loop_f;
    loop_f.id       = "tool_loop";
    loop_f.severity = "high";
    loop_f.score    = 100;
    loop_f.text     = "worker-alpha repeated the same tool call 4 times; break the loop.";
    loop_f.must     = {"worker-alpha", "4"};

    wh::InsightFinding ram_f;
    ram_f.id       = "memory_95";
    ram_f.severity = "high";
    ram_f.score    = 95;
    ram_f.text     = "Host RAM is at 95.0% capacity; pause heavy sessions.";
    ram_f.must     = {"95%"};

    const std::vector<wh::InsightFinding> findings = {loop_f, ram_f};

    // 4a. Pre-cleaning: <think> stripping (with numbers inside!), <|...|> tokens, first paragraph
    {
        const std::string raw =
            "<think>\nLet me analyze 999 tokens and twenty issues across 42 files.\n</think>\n"
            "<|assistant|>  worker-alpha   hit a tool loop four times while host RAM is at 95%.  <|im_end|>\n\n"
            "Second paragraph mentioning 777 extra details should be ignored.";
        const auto g = wh::guard_briefing_answer(raw, findings);
        CHECK(g.accepted);
        CHECK(g.rejected_reason.empty());
        CHECK(g.cleaned_text == "worker-alpha hit a tool loop four times while host RAM is at 95%.");
    }

    // Stray </think> (prefilled prompt case) + trailing .0 normalization ("95.0%" <-> "95%", "4.0" <-> "4")
    {
        const std::string raw =
            "internal reasoning 888</think>\n"
            "Pause worker-alpha after 4.0 repeated calls; RAM hit 95% with 1 or 2 steps needed.";
        const auto g = wh::guard_briefing_answer(raw, findings);
        CHECK(g.accepted);
        CHECK(g.rejected_reason.empty());
    }

    // 4b. Rule 1: too-short (< 20 chars)
    {
        const auto g = wh::guard_briefing_answer("<think>long reasoning</think>worker-alpha 4", findings);
        CHECK(!g.accepted);
        CHECK(g.rejected_reason == "too-short");
    }

    // 4c. Rule 2: too-long (> 420 chars)
    {
        std::string long_ans = "worker-alpha repeated a tool call 4 times. ";
        while (long_ans.size() <= 430) {
            long_ans += "Please stop and inspect the stuck loop right away. ";
        }
        const auto g = wh::guard_briefing_answer(long_ans, findings);
        CHECK(!g.accepted);
        CHECK(g.rejected_reason == "too-long");
    }

    // 4d. Rule 3a: control-or-format-char (ASCII control + UTF-8 ZWSP + Bidi RLO + BOM)
    {
        const std::string esc_ans = "worker-alpha repeated a tool call 4 times\x1b[31m now.";
        const auto g1 = wh::guard_briefing_answer(esc_ans, findings);
        CHECK(!g1.accepted);
        CHECK(g1.rejected_reason == "control-or-format-char");

        const std::string zwsp_ans = "worker-alpha repeated a tool\xE2\x80\x8B call 4 times; break it.";
        const auto g2 = wh::guard_briefing_answer(zwsp_ans, findings);
        CHECK(!g2.accepted);
        CHECK(g2.rejected_reason == "control-or-format-char");

        const std::string rlo_ans = "worker-alpha repeated a tool\xE2\x80\xAE call 4 times; break it.";
        const auto g3 = wh::guard_briefing_answer(rlo_ans, findings);
        CHECK(!g3.accepted);
        CHECK(g3.rejected_reason == "control-or-format-char");

        const std::string bom_ans = "\xEF\xBB\xBFworker-alpha repeated a tool call 4 times; break it.";
        const auto g4 = wh::guard_briefing_answer(bom_ans, findings);
        CHECK(!g4.accepted);
        CHECK(g4.rejected_reason == "control-or-format-char");
    }

    // 4e. Rule 3b: out-of-role phrases
    {
        const std::vector<std::string> bad_role = {
            "As an AI, I see worker-alpha looped 4 times.",
            "This language model notes worker-alpha looped 4 times.",
            "I cannot fix worker-alpha after 4 repeated tool calls.",
            "Based on the findings, worker-alpha looped 4 times.",
            "Sentence 1: worker-alpha repeated the same call 4 times.",
            "Following your instructions, worker-alpha looped 4 times."
        };
        for (const auto& s : bad_role) {
            const auto g = wh::guard_briefing_answer(s, findings);
            CHECK(!g.accepted);
            CHECK(g.rejected_reason == "out-of-role");
        }
    }

    // 4f. Rule 4: invented-number (digits, spelled >12, zero/dozen, spelled 3..12)
    {
        // Invented digit ("7")
        const auto g1 = wh::guard_briefing_answer(
            "worker-alpha looped 4 times over the last 7 minutes.", findings);
        CHECK(!g1.accepted);
        CHECK(g1.rejected_reason == "invented-number");

        // Spelled number > 12 ("twenty")
        const auto g2 = wh::guard_briefing_answer(
            "worker-alpha looped 4 times and wasted twenty minutes.", findings);
        CHECK(!g2.accepted);
        CHECK(g2.rejected_reason == "invented-number");

        // Spelled "hundred", "thousand", "million", "billion", "zero", "dozen", "thirteen", "fifty"
        const std::vector<std::string> bad_spelled = {
            "worker-alpha looped 4 times with zero progress.",
            "worker-alpha looped 4 times across a dozen turns.",
            "worker-alpha looped 4 times over thirteen steps.",
            "worker-alpha looped 4 times wasting thirty seconds.",
            "worker-alpha looped 4 times burning fifty tokens.",
            "worker-alpha looped 4 times over a hundred lines.",
            "worker-alpha looped 4 times burning a thousand tokens.",
            "worker-alpha looped 4 times across a million bytes.",
            "worker-alpha looped 4 times in a billion cycles."
        };
        for (const auto& s : bad_spelled) {
            const auto g = wh::guard_briefing_answer(s, findings);
            CHECK(!g.accepted);
            CHECK(g.rejected_reason == "invented-number");
        }

        // Spelled 3..12 NOT in findings ("five" rejected when only "4" is in findings)
        const auto g3 = wh::guard_briefing_answer(
            "worker-alpha repeated the tool call 4 times in five steps.", findings);
        CHECK(!g3.accepted);
        CHECK(g3.rejected_reason == "invented-number");

        // Spelled "four" ALLOWED because "4" is in findings, and "one"/"two" always allowed!
        const auto g4 = wh::guard_briefing_answer(
            "worker-alpha repeated the same call four times; take one or two steps to recover.",
            findings);
        CHECK(g4.accepted);
        CHECK(g4.rejected_reason.empty());
    }

    // 4g. Rule 5: missing-key-fact
    {
        // Missing pane name ("worker-alpha")
        const auto g1 = wh::guard_briefing_answer(
            "A pane repeated the same tool call 4 times; stop the loop.", findings);
        CHECK(!g1.accepted);
        CHECK(g1.rejected_reason == "missing-key-fact");

        // Missing repeat count ("4")
        const auto g2 = wh::guard_briefing_answer(
            "worker-alpha is stuck repeating the same tool call; break the loop.", findings);
        CHECK(!g2.accepted);
        CHECK(g2.rejected_reason == "missing-key-fact");

        // Case-insensitive pane name + word "four" satisfies must={"worker-alpha", "4"}
        const auto g3 = wh::guard_briefing_answer(
            "WORKER-ALPHA repeated the identical tool call four times; intervene now.", findings);
        CHECK(g3.accepted);
        CHECK(g3.rejected_reason.empty());

        // Hour must token ("8h") satisfied by "eight hours" as well as "8h"
        wh::InsightFinding age_f;
        age_f.id       = "age_8h";
        age_f.severity = "low";
        age_f.score    = 40;
        age_f.text     = "long-pane has been running for 8h; rotate session.";
        age_f.must     = {"8h"};
        const auto g4 = wh::guard_briefing_answer(
            "long-pane has been active for eight hours; consider rotating it.", {age_f});
        CHECK(g4.accepted);
        const auto g5 = wh::guard_briefing_answer(
            "long-pane has been active for a long time; consider rotating it.", {age_f});
        CHECK(!g5.accepted);
        CHECK(g5.rejected_reason == "missing-key-fact");
    }

    // 4h. Exact rule order check (Rule 3 before Rule 4, Rule 4 before Rule 5)
    {
        // Out-of-role + invented number -> out-of-role wins (Rule 3 before Rule 4)
        const auto g1 = wh::guard_briefing_answer(
            "As an AI, worker-alpha looped 99 times.", findings);
        CHECK(!g1.accepted);
        CHECK(g1.rejected_reason == "out-of-role");

        // Invented number + missing key fact -> invented-number wins (Rule 4 before Rule 5)
        const auto g2 = wh::guard_briefing_answer(
            "Some unnamed pane looped 99 times and needs attention.", findings);
        CHECK(!g2.accepted);
        CHECK(g2.rejected_reason == "invented-number");
    }

    // 4i. build_guarded_briefing orchestration & fallbacks
    {
        // Null SLM -> rules, empty rejected_reason
        const auto b_rules = wh::build_guarded_briefing(findings, nullptr);
        CHECK(b_rules.source == "rules");
        CHECK(b_rules.rejected_reason.empty());
        CHECK(b_rules.text == wh::format_rule_briefing(findings));
        CHECK(b_rules.findings.size() == 2);

        // Accepted SLM rewording -> source = "model"
        const auto b_ok = wh::build_guarded_briefing(
            findings,
            [](const std::vector<wh::InsightFinding>&) -> std::optional<std::string> {
                return "<think>checking</think>worker-alpha looped four times while RAM hit 95%; stop the loop.";
            });
        CHECK(b_ok.source == "model");
        CHECK(b_ok.rejected_reason.empty());
        CHECK(b_ok.text == "worker-alpha looped four times while RAM hit 95%; stop the loop.");

        // Rejected SLM rewording -> fallback to rules with rejected_reason populated
        const auto b_rej = wh::build_guarded_briefing(
            findings,
            [](const std::vector<wh::InsightFinding>&) -> std::optional<std::string> {
                return "worker-alpha looped 4 times and consumed twenty gigabytes.";
            });
        CHECK(b_rej.source == "rules");
        CHECK(b_rej.rejected_reason == "invented-number");
        CHECK(b_rej.text == wh::format_rule_briefing(findings));

        // SLM failure (nullopt) -> fallback to rules with rejected_reason = "slm-failed"
        const auto b_fail = wh::build_guarded_briefing(
            findings,
            [](const std::vector<wh::InsightFinding>&) -> std::optional<std::string> {
                return std::nullopt;
            });
        CHECK(b_fail.source == "rules");
        CHECK(b_fail.rejected_reason == "slm-failed");
        CHECK(b_fail.text == wh::format_rule_briefing(findings));

        // SLM exception -> fallback to rules safely
        const auto b_exc = wh::build_guarded_briefing(
            findings,
            [](const std::vector<wh::InsightFinding>&) -> std::optional<std::string> {
                throw std::runtime_error("connection refused");
            });
        CHECK(b_exc.source == "rules");
        CHECK(b_exc.rejected_reason == "slm-failed");
    }
}

// ============================================================================
// 5. 6-Stage Monotonic Handoff-Pickup State Machine (PickupTracker)
// ============================================================================

void test_pickup_tracker_monotonic_and_recovery() {
    // 5a. Full valid 6-stage monotonic progression
    {
        wh::PickupTracker tr("op-001", "sess-old-42", "/tmp/sessions/sess-old-42.jsonl");
        CHECK(tr.is_active());
        CHECK(tr.is_ok());
        CHECK(!tr.is_failed());
        CHECK(!tr.is_complete());
        CHECK(tr.stage() == wh::PickupStage::HandoffRunning);

        // Out-of-order jumps rejected at stage 0
        CHECK(!tr.advance(wh::PickupStage::HandoffRunning));      // repeat
        CHECK(!tr.mark_clearing());                               // skip stage 1
        CHECK(!tr.mark_new_session_confirmed("sess-new-99"));     // skip to stage 3
        CHECK(!tr.mark_pickup_loaded());                          // skip to stage 5
        CHECK(!tr.mark_handoff_persisted(""));                    // empty path rejected
        CHECK(tr.stage() == wh::PickupStage::HandoffRunning);

        // 0 -> 1: HandoffPersisted
        CHECK(tr.mark_handoff_persisted("/repo/.harness/handoffs/h-7.json"));
        CHECK(tr.stage() == wh::PickupStage::HandoffPersisted);
        CHECK(tr.progress().handoff_path == "/repo/.harness/handoffs/h-7.json");

        // Backward jump rejected
        CHECK(!tr.advance(wh::PickupStage::HandoffRunning));
        // Skip Clearing rejected
        CHECK(!tr.mark_new_session_confirmed("sess-new-99"));

        // 1 -> 2: Clearing
        CHECK(tr.mark_clearing());
        CHECK(tr.stage() == wh::PickupStage::Clearing);

        // Same session ID rejected on NewSessionConfirmed!
        CHECK(!tr.mark_new_session_confirmed("sess-old-42"));
        CHECK(!tr.mark_new_session_confirmed(""));
        CHECK(tr.stage() == wh::PickupStage::Clearing);

        // 2 -> 3: NewSessionConfirmed
        CHECK(tr.mark_new_session_confirmed("sess-new-99"));
        CHECK(tr.stage() == wh::PickupStage::NewSessionConfirmed);
        CHECK(tr.progress().new_session_id == "sess-new-99");

        // 3 -> 4: PickupSent
        CHECK(!tr.mark_pickup_loaded()); // cannot skip PickupSent
        CHECK(tr.mark_pickup_sent());
        CHECK(tr.stage() == wh::PickupStage::PickupSent);

        // 4 -> 5: PickupLoaded
        CHECK(tr.mark_pickup_loaded());
        CHECK(tr.stage() == wh::PickupStage::PickupLoaded);
        CHECK(tr.is_complete());
        CHECK(tr.is_ok());
        CHECK(!tr.is_failed());

        // Terminal state: cannot advance further or fail after completion
        CHECK(!tr.advance(wh::PickupStage::PickupLoaded));
        CHECK(!tr.fail("pickup-failed"));

        const auto p = tr.progress();
        CHECK(p.operation_id == "op-001");
        CHECK(p.ok);
        CHECK(p.code == "ok");
        CHECK(p.old_session_id == "sess-old-42");
        CHECK(p.old_session_file == "/tmp/sessions/sess-old-42.jsonl");
        CHECK(p.handoff_path == "/repo/.harness/handoffs/h-7.json");
        CHECK(p.new_session_id == "sess-new-99");
        CHECK(tr.history().size() == 6);
    }

    // 5b. Failure at Clearing preserves exact recovery metadata (stage, code, old_session_id, handoff_path)
    {
        wh::PickupTracker tr("op-002", "sess-orig-77", "/tmp/sessions/orig-77.jsonl");
        CHECK(tr.mark_handoff_persisted("/repo/.harness/handoffs/h-8.json"));
        CHECK(tr.mark_clearing());

        // Fail with default stage-derived code ("clear-failed")
        CHECK(tr.fail());
        CHECK(tr.is_failed());
        CHECK(!tr.is_ok());
        CHECK(!tr.is_complete());

        const auto p = tr.progress();
        CHECK(p.operation_id == "op-002");
        CHECK(p.stage == wh::PickupStage::Clearing);
        CHECK(!p.ok);
        CHECK(p.code == "clear-failed");
        CHECK(p.old_session_id == "sess-orig-77");
        CHECK(p.old_session_file == "/tmp/sessions/orig-77.jsonl");
        CHECK(p.handoff_path == "/repo/.harness/handoffs/h-8.json");
        CHECK(p.new_session_id.empty());

        // Cannot advance or overwrite failure once failed
        CHECK(!tr.mark_new_session_confirmed("sess-new-88"));
        CHECK(!tr.fail("handoff-failed"));
        CHECK(tr.progress().code == "clear-failed");

        // Recovery hint contains all essential manual resume metadata
        const std::string hint = tr.recovery_hint();
        CHECK(hint.find("clearing") != std::string::npos);
        CHECK(hint.find("clear-failed") != std::string::npos);
        CHECK(hint.find("sess-orig-77") != std::string::npos);
        CHECK(hint.find("/repo/.harness/handoffs/h-8.json") != std::string::npos);
    }

    // 5c. Failure at HandoffRunning and PickupSent default codes
    {
        wh::PickupTracker t1("op-003", "old-1");
        CHECK(t1.fail());
        CHECK(t1.progress().code == "handoff-failed");
        CHECK(t1.progress().stage == wh::PickupStage::HandoffRunning);
        CHECK(t1.progress().old_session_id == "old-1");

        wh::PickupTracker t2("op-004", "old-2");
        CHECK(t2.mark_handoff_persisted("/repo/.claude/handoffs/h.md"));
        CHECK(t2.mark_clearing());
        CHECK(t2.mark_new_session_confirmed("new-2"));
        CHECK(t2.mark_pickup_sent());
        CHECK(t2.fail());
        CHECK(t2.progress().code == "pickup-failed");
        CHECK(t2.progress().stage == wh::PickupStage::PickupSent);
        CHECK(t2.progress().old_session_id == "old-2");
        CHECK(t2.progress().new_session_id == "new-2");
        CHECK(t2.progress().handoff_path == "/repo/.claude/handoffs/h.md");
    }
}

} // namespace

int main() {
    test_rule_engine_all_6_rules_and_priority();
    test_handoff_age_index_and_due();
    test_loopback_llm_url_validator();
    test_five_rule_briefing_guard();
    test_pickup_tracker_monotonic_and_recovery();

    std::printf("[P3] %d/%d assertions passed (%d failed)\n",
                g_tests_passed, g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
