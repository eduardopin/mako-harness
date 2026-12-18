// Comprehensive unit tests for Workstream W2 (AgentCenter Intelligence):
//   - Linux /proc machine health & PSI parser + live host sampling (machine_monitor.hpp)
//   - AgentCenter cost-weighted burn (1.25 / 0.1 / 5.0), reread_share_pct, handoff payback_turns
//   - 30-minute rolling SpendWindow30m across 180 simulated minutes (<= 31 buckets, exact T+30 expiry)
//   - Deterministic Tool Loop Detector C23 (SHA-256 hash, consecutive & non-consecutive repeats, reset)
//   - Full Verdict Ladder (Ok -> Compactar -> Handoff -> Loop) + machine/collie snapshot wiring

#include "harness/cockpit.hpp"
#include "harness/machine_monitor.hpp"

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <string>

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

// ============================================================================
// 1. Linux /proc Machine Health & PSI Parser + Live Host Sampling
// ============================================================================

void test_machine_monitor_fixtures_and_live() {
    // 1a. Healthy OK fixture
    const std::string mem_ok =
        "MemTotal:       32000000 kB\n"
        "MemFree:         8000000 kB\n"
        "MemAvailable:   16000000 kB\n"
        "Buffers:          500000 kB\n"
        "SwapTotal:       8000000 kB\n"
        "SwapFree:        7200000 kB\n";
    const std::string load_ok = "1.25 2.50 1.80 2/1024 98765\n";
    const std::string psi_mem_ok =
        "some avg10=0.42 avg60=0.10 avg300=0.05 total=123456\n"
        "full avg10=0.00 avg60=0.00 avg300=0.00 total=0\n";
    const std::string psi_io_ok =
        "some avg10=1.75 avg60=0.80 avg300=0.20 total=654321\n"
        "full avg10=0.30 avg60=0.10 avg300=0.05 total=111111\n";

    wh::MachineHealth ok = wh::parse_proc_meminfo_and_psi(mem_ok, load_ok, psi_mem_ok, psi_io_ok);
    CHECK(ok.available);
    CHECK(ok.mem_total_bytes == 32000000ull * 1024ull);
    CHECK(ok.mem_avail_bytes == 16000000ull * 1024ull);
    CHECK(ok.swap_total_bytes == 8000000ull * 1024ull);
    CHECK(ok.swap_free_bytes == 7200000ull * 1024ull);
    CHECK_NEAR(ok.mem_used_pct, 50.0f, 1e-3);
    CHECK_NEAR(ok.swap_used_pct, 10.0f, 1e-3);
    CHECK_NEAR(ok.load_1m, 1.25f, 1e-3);
    CHECK_NEAR(ok.load_5m, 2.50f, 1e-3);
    CHECK_NEAR(ok.psi_mem_some10, 0.42f, 1e-3);
    CHECK_NEAR(ok.psi_mem_full10, 0.00f, 1e-3);
    CHECK_NEAR(ok.psi_io_some10, 1.75f, 1e-3);
    CHECK(ok.pressure_level == 0);

    // 1b. WARN via mem_used_pct >= 80%
    const std::string mem_warn_ram =
        "MemTotal:       10000000 kB\n"
        "MemAvailable:    1800000 kB\n"
        "SwapTotal:       4000000 kB\n"
        "SwapFree:        3600000 kB\n";
    auto w1 = wh::parse_proc_meminfo_and_psi(mem_warn_ram, load_ok, psi_mem_ok, psi_io_ok);
    CHECK_NEAR(w1.mem_used_pct, 82.0f, 1e-3);
    CHECK(w1.pressure_level == 1);

    // 1c. WARN via swap_used_pct >= 50%
    const std::string mem_warn_swap =
        "MemTotal:       10000000 kB\n"
        "MemAvailable:    5000000 kB\n"
        "SwapTotal:       4000000 kB\n"
        "SwapFree:        2000000 kB\n";
    auto w2 = wh::parse_proc_meminfo_and_psi(mem_warn_swap, load_ok, psi_mem_ok, psi_io_ok);
    CHECK_NEAR(w2.swap_used_pct, 50.0f, 1e-3);
    CHECK(w2.pressure_level == 1);

    // 1d. WARN via psi_mem_some10 >= 5.0%
    const std::string psi_warn =
        "some avg10=7.50 avg60=3.20 avg300=1.00 total=900000\n"
        "full avg10=1.20 avg60=0.50 avg300=0.10 total=100000\n";
    auto w3 = wh::parse_proc_meminfo_and_psi(mem_ok, load_ok, psi_warn, psi_io_ok);
    CHECK_NEAR(w3.psi_mem_some10, 7.50f, 1e-3);
    CHECK_NEAR(w3.psi_mem_full10, 1.20f, 1e-3);
    CHECK(w3.pressure_level == 1);

    // 1e. STALL via psi_mem_full10 >= 5.0%
    const std::string psi_stall_full =
        "some avg10=12.00 avg60=8.00 avg300=4.00 total=1000000\n"
        "full avg10=5.00 avg60=2.00 avg300=1.00 total=500000\n";
    auto st1 = wh::parse_proc_meminfo_and_psi(mem_ok, load_ok, psi_stall_full, psi_io_ok);
    CHECK(st1.pressure_level == 2);

    // 1f. STALL via psi_mem_some10 >= 25.0%
    const std::string psi_stall_some =
        "some avg10=25.00 avg60=10.00 avg300=5.00 total=2000000\n"
        "full avg10=2.00 avg60=1.00 avg300=0.50 total=200000\n";
    auto st2 = wh::parse_proc_meminfo_and_psi(mem_ok, load_ok, psi_stall_some, psi_io_ok);
    CHECK(st2.pressure_level == 2);

    // 1g. STALL via mem_used_pct >= 92.0%
    const std::string mem_stall_ram =
        "MemTotal:       10000000 kB\n"
        "MemAvailable:     700000 kB\n"
        "SwapTotal:             0 kB\n"
        "SwapFree:              0 kB\n";
    auto st3 = wh::parse_proc_meminfo_and_psi(mem_stall_ram, load_ok, psi_mem_ok, psi_io_ok);
    CHECK_NEAR(st3.mem_used_pct, 93.0f, 1e-3);
    CHECK_NEAR(st3.swap_used_pct, 0.0f, 1e-3);
    CHECK(st3.pressure_level == 2);

    // 1h. Empty / missing /proc files degrade gracefully without error
    auto empty = wh::parse_proc_meminfo_and_psi("", "", "", "");
    CHECK(!empty.available);
    CHECK(empty.mem_total_bytes == 0);
    CHECK(empty.mem_avail_bytes == 0);
    CHECK_NEAR(empty.mem_used_pct, 0.0f, 1e-6);
    CHECK_NEAR(empty.swap_used_pct, 0.0f, 1e-6);
    CHECK_NEAR(empty.load_1m, 0.0f, 1e-6);
    CHECK_NEAR(empty.psi_mem_some10, 0.0f, 1e-6);
    CHECK(empty.pressure_level == 0);

    // 1i. Live Linux host sampling
    wh::MachineHealth live = wh::sample_machine_health();
    CHECK(live.available);
    CHECK(live.mem_total_bytes > 0);
    CHECK(live.mem_avail_bytes <= live.mem_total_bytes);
    CHECK(live.mem_used_pct >= 0.0f && live.mem_used_pct <= 100.0f);
    CHECK(live.swap_used_pct >= 0.0f && live.swap_used_pct <= 100.0f);
    CHECK(live.load_1m >= 0.0f);
    CHECK(live.load_5m >= 0.0f);
    CHECK(live.psi_mem_some10 >= 0.0f);
    CHECK(live.psi_mem_full10 >= 0.0f);
    CHECK(live.psi_io_some10 >= 0.0f);
    CHECK(live.pressure_level <= 2);

    // Propagate machine health and collie status into CockpitEngine snapshot
    wh::CockpitEngine engine;
    engine.update_machine_health(live);
    engine.set_collie_status(true, true, "/tmp/collie-test.sock");
    auto snap = engine.snapshot(10000);
    CHECK(snap.machine.available);
    CHECK(snap.machine.mem_total_bytes == live.mem_total_bytes);
    CHECK(snap.collie_listening);
    CHECK(snap.collie_phone_active);
    CHECK(snap.collie_socket_path == "/tmp/collie-test.sock");
}

// ============================================================================
// 2. AgentCenter Cost-Weighted Burn, Reread Share & Handoff Payback Economics
// ============================================================================

void test_weighted_burn_reread_and_payback() {
    // Exact constants
    CHECK_NEAR(wh::CockpitEngine::kWeightWrite, 1.25, 1e-9);
    CHECK_NEAR(wh::CockpitEngine::kWeightRead,  0.1,  1e-9);
    CHECK_NEAR(wh::CockpitEngine::kWeightOut,   5.0,  1e-9);
    CHECK(wh::CockpitEngine::kHandoffOutTokens == 2000u);
    CHECK(wh::CockpitEngine::kLoopRepeats == 3u);
    CHECK(wh::CockpitEngine::kLoopWindow == 16u);
    CHECK(wh::CockpitEngine::kSpendWindowMin == 30);

    // Exact weighted_tokens formula: (inp + cw*1.25 + out*5.0) + cr*0.1
    CHECK_NEAR(wh::CockpitEngine::weighted_tokens(0, 0, 0, 0), 0.0, 1e-9);
    CHECK_NEAR(wh::CockpitEngine::weighted_tokens(1000, 400, 10000, 200),
               1000.0 + 400.0 * 1.25 + 200.0 * 5.0 + 10000.0 * 0.1, 1e-9); // 3500.0
    CHECK_NEAR(wh::CockpitEngine::weighted_tokens(250, 80, 500, 100),
               250.0 + 100.0 + 500.0 + 50.0, 1e-9); // 900.0

    // Turn usage updates weighted_burn and reread_share_pct accurately
    wh::CockpitEngine engine(65536, 32768);
    // Turn 1: prompt=10000 (cached=9000, uncached/reread=1000), out=200, cache_write=400
    // weighted = 1000 + 400*1.25 + 200*5.0 + 9000*0.1 = 1000 + 500 + 1000 + 900 = 3400
    // reread_share = 100 * (0.1 * 9000) / 3400 = 90000 / 3400 = 26.470588%
    engine.record_turn_usage(wh::UsageStats{10000, 9000, 200, 50.0f, 400.0f}, 60000, 400);
    auto s1 = engine.snapshot(60000);
    CHECK(s1.weighted_burn == 3400u);
    CHECK(s1.spend_30m_weighted == 3400u);
    CHECK_NEAR(s1.reread_share_pct, 100.0 * 900.0 / 3400.0, 1e-3);

    // Turn 2 (heavy cached reread): prompt=20000 (cached=19800, uncached=200), out=50
    // weighted_t2 = 200 + 0 + 250 + 1980 = 2430
    // total weighted = 5830, total cached = 28800 -> 0.1*28800 = 2880
    // reread_share = 100 * 2880 / 5830 = 49.399657%
    engine.record_turn_usage(wh::UsageStats{20000, 19800, 50, 50.0f, 400.0f}, 120000);
    auto s2 = engine.snapshot(120000);
    CHECK(s2.weighted_burn == 5830u);
    CHECK(s2.spend_30m_weighted == 5830u);
    CHECK_NEAR(s2.reread_share_pct, 100.0 * 2880.0 / 5830.0, 1e-3);

    // Payback turns with default ctx_base = min(4000, 32768/4) = 4000
    CHECK(engine.ctx_base() == 4000u);
    engine.record_context_tokens(3500);
    CHECK_NEAR(engine.snapshot(120000).payback_turns, -1.0f, 1e-6);

    engine.record_context_tokens(4000);
    CHECK_NEAR(engine.snapshot(120000).payback_turns, -1.0f, 1e-6);

    // ctx_used = 24000 > 4000:
    //   saving  = (24000 - 4000) * 0.1 = 2000
    //   restart = 4000 * 1.25 + 2000 * 5.0 = 5000 + 10000 = 15000
    //   payback = 15000 / 2000 = 7.5 turns
    engine.record_context_tokens(24000);
    CHECK_NEAR(engine.snapshot(120000).payback_turns, 7.5f, 1e-4);

    // Small SLM effective limit (8192) -> ctx_base = min(4000, 8192/4) = 2048
    wh::CockpitEngine slm_engine(16384, 8192);
    CHECK(slm_engine.ctx_base() == 2048u);
    slm_engine.record_context_tokens(6048);
    // saving = 4000 * 0.1 = 400, restart = 2048 * 1.25 + 10000 = 12560 -> payback = 31.4
    CHECK_NEAR(slm_engine.snapshot(10000).payback_turns, 12560.0 / 400.0, 1e-3);

    // Custom set_ctx_base() overrides default
    slm_engine.set_ctx_base(1000);
    CHECK(slm_engine.ctx_base() == 1000u);
    // saving = (6048 - 1000) * 0.1 = 504.8, restart = 1000 * 1.25 + 10000 = 11250
    CHECK_NEAR(slm_engine.snapshot(10000).payback_turns, 11250.0 / 504.8, 1e-3);
}

// ============================================================================
// 3. 30-Minute Rolling Spend Window Across 180 Simulated Minutes
// ============================================================================

void test_spend_window_30m_over_180_minutes() {
    // 3a. Direct SpendWindow30m expiry & bucket bound test over 180 minutes
    wh::SpendWindow30m win;

    // Single event at minute T = 10 -> exact expiry at T + 30 = 40
    win.add_minute(10, 500.0);
    CHECK_NEAR(win.total_at_minute(10), 500.0, 1e-6);
    CHECK_NEAR(win.total_at_minute(39), 500.0, 1e-6); // T + 29: still in 30m window
    CHECK_NEAR(win.total_at_minute(40), 0.0,   1e-6); // T + 30: exact expiry!
    CHECK(win.bucket_count() == 1);

    // 180 simulated minutes: add (m + 1) * 10.0 at every minute m = 0..179
    win.clear();
    bool always_bounded = true;
    bool sums_exact = true;
    for (int64_t m = 0; m < 180; ++m) {
        // Two additions in the same minute to verify same-minute aggregation
        const double val = static_cast<double>((m + 1) * 10);
        win.add_minute(m, val * 0.4);
        win.add_minute(m, val * 0.6);

        if (win.bucket_count() > 31) always_bounded = false;

        // Expected sum: all minutes k in [max(0, m - 29) .. m]
        const int64_t start_m = std::max<int64_t>(0, m - 29);
        double expected = 0.0;
        for (int64_t k = start_m; k <= m; ++k) {
            expected += static_cast<double>((k + 1) * 10);
        }
        const double got = win.total_at_minute(m);
        if (std::fabs(got - expected) > 1e-6) sums_exact = false;
    }
    CHECK(always_bounded);
    CHECK(sums_exact);
    CHECK(win.bucket_count() <= 31);
    CHECK(win.bucket_count() == 30);

    // Check exact expiry of minute 150 at minute 180, and full drain at minute 209
    // After minute 179, buckets are 150..179.
    // At minute 180: minute 150 expires, remaining = 151..179 (29 buckets).
    double expected_180 = 0.0;
    for (int64_t k = 151; k <= 179; ++k) expected_180 += static_cast<double>((k + 1) * 10);
    CHECK_NEAR(win.total_at_minute(180), expected_180, 1e-6);

    // At minute 208 (179 + 29): only minute 179 remains (180 * 10 = 1800)
    CHECK_NEAR(win.total_at_minute(208), 1800.0, 1e-6);
    // At minute 209 (179 + 30): minute 179 expires -> 0
    CHECK_NEAR(win.total_at_minute(209), 0.0, 1e-6);

    // 3b. Integrated through CockpitEngine across 180 simulated minutes
    wh::CockpitEngine engine(65536, 32768);
    int64_t sim_now_ms = 60000; // start at minute 1
    engine.set_clock([&]() { return sim_now_ms; });

    bool engine_bounded = true;
    for (int64_t m = 1; m <= 180; ++m) {
        sim_now_ms = m * 60000LL;
        // Each turn: prompt=1000, cached=500 -> uncached=500, out=100
        // weighted = 500 + 0 + 100*5.0 + 500*0.1 = 1050.0
        engine.record_turn_usage(wh::UsageStats{1000, 500, 100, 50.0f, 400.0f}, sim_now_ms);
        if (engine.spend_30m_bucket_count() > 31) engine_bounded = false;
    }
    CHECK(engine_bounded);
    CHECK(engine.spend_30m_bucket_count() <= 31);

    // At minute 180: cumulative weighted_burn = 180 * 1050 = 189,000;
    // rolling 30m spend = 30 * 1050 = 31,500!
    auto snap180 = engine.snapshot();
    CHECK(snap180.weighted_burn == 180ull * 1050ull);
    CHECK(snap180.spend_30m_weighted == 30ull * 1050ull);

    // Advance 10 minutes without turns (minute 190): minutes 151..160 expired -> 20 turns left
    CHECK(engine.snapshot(190 * 60000LL).spend_30m_weighted == 20ull * 1050ull);
    // Advance 29 minutes (minute 209): only minute 180 remains -> 1 turn left
    CHECK(engine.snapshot(209 * 60000LL).spend_30m_weighted == 1050ull);
    // Advance 30 minutes (minute 210): minute 180 expired -> 0
    CHECK(engine.snapshot(210 * 60000LL).spend_30m_weighted == 0ull);
}

// ============================================================================
// 4. Deterministic Tool Loop Detector (AgentCenter C23)
// ============================================================================

void test_tool_loop_detector_c23() {
    wh::CockpitEngine engine(65536, 32768);
    engine.record_context_tokens(4000); // ~12% -> Ok

    // 4a. Distinct calls + NUL boundary separation ("ab"+"c" != "a"+"bc")
    engine.record_tool_call("ab", "c");
    engine.record_tool_call("a", "bc");
    auto s = engine.snapshot(10000);
    CHECK(s.loop_max_streak == 1);
    CHECK(s.loop_repeated_max == 1);
    CHECK(s.verdict == wh::CockpitVerdict::Ok);

    // 4b. 3x consecutive identical calls -> Loop verdict!
    engine.record_tool_call("read_file", "{\"path\":\"src/main.cpp\"}");
    engine.record_tool_call("read_file", "{\"path\":\"src/main.cpp\"}");
    s = engine.snapshot(10000);
    CHECK(s.loop_max_streak == 2);
    CHECK(s.loop_repeated_max == 2);
    CHECK(s.verdict == wh::CockpitVerdict::Ok);

    engine.record_tool_call("read_file", "{\"path\":\"src/main.cpp\"}");
    s = engine.snapshot(10000);
    CHECK(s.loop_max_streak == 3);
    CHECK(s.loop_repeated_max == 3);
    CHECK(s.verdict == wh::CockpitVerdict::Loop);

    // Reset clears loop window and drops verdict back to Ok
    engine.reset_loop_window();
    s = engine.snapshot(10000);
    CHECK(s.loop_max_streak == 0);
    CHECK(s.loop_repeated_max == 0);
    CHECK(s.verdict == wh::CockpitVerdict::Ok);

    // 4c. 3x NON-consecutive repeats inside 16-call window -> Loop verdict!
    engine.record_tool_call("bash", "make test");
    engine.record_tool_call("read_file", "a.hpp");
    engine.record_tool_call("edit_file", "a.hpp:1");
    engine.record_tool_call("bash", "make test");
    engine.record_tool_call("read_file", "b.hpp");
    engine.record_tool_call("edit_file", "b.hpp:2");
    s = engine.snapshot(10000);
    CHECK(s.loop_max_streak == 1);
    CHECK(s.loop_repeated_max == 2);
    CHECK(s.verdict == wh::CockpitVerdict::Ok);

    engine.record_tool_call("bash", "make test");
    s = engine.snapshot(10000);
    CHECK(s.loop_max_streak == 1);
    CHECK(s.loop_repeated_max == 3);
    CHECK(s.verdict == wh::CockpitVerdict::Loop);

    // 4d. Window eviction: push 16 distinct unique calls -> old repeats fall out of 16-call window
    for (int i = 0; i < 16; ++i) {
        engine.record_tool_call("unique_tool", "arg_" + std::to_string(i));
    }
    s = engine.snapshot(10000);
    CHECK(s.loop_max_streak == 1);
    CHECK(s.loop_repeated_max == 1);
    CHECK(s.verdict == wh::CockpitVerdict::Ok);

    // 4e. record_handoff() automatically resets loop window
    engine.record_tool_call("grep", "foo");
    engine.record_tool_call("grep", "foo");
    engine.record_tool_call("grep", "foo");
    CHECK(engine.snapshot(10000).verdict == wh::CockpitVerdict::Loop);
    engine.record_handoff();
    s = engine.snapshot(10000);
    CHECK(s.handoff_count == 1);
    CHECK(s.loop_max_streak == 0);
    CHECK(s.loop_repeated_max == 0);
    CHECK(s.verdict == wh::CockpitVerdict::Ok);
}

// ============================================================================
// 5. Full Verdict Ladder (Ok -> Compactar -> Handoff -> Loop)
// ============================================================================

void test_verdict_ladder() {
    wh::CockpitEngine engine(65536, 10000); // effective_limit = 10000 for crisp percentages

    // 0% -> Ok
    engine.record_context_tokens(0);
    CHECK(engine.snapshot(10000).verdict == wh::CockpitVerdict::Ok);

    // 49.99% -> Ok
    engine.record_context_tokens(4999);
    CHECK(engine.snapshot(10000).verdict == wh::CockpitVerdict::Ok);

    // 50.0% -> Compactar
    engine.record_context_tokens(5000);
    CHECK(engine.snapshot(10000).verdict == wh::CockpitVerdict::Compactar);

    // 74.99% with low reread share -> still Compactar
    engine.record_context_tokens(7499);
    CHECK(engine.snapshot(10000).verdict == wh::CockpitVerdict::Compactar);

    // 75.0% -> Handoff
    engine.record_context_tokens(7500);
    CHECK(engine.snapshot(10000).verdict == wh::CockpitVerdict::Handoff);

    // Test reread_share_pct >= 60% && effective_ctx_pct >= 55% -> Handoff!
    // Record heavy cached reread usage: prompt=50000, cached=49800, out=50
    // weighted = 200 + 250 + 4980 = 5430; 0.1*49800 = 4980 -> reread_share = 91.71% (>= 60%)
    engine.record_turn_usage(wh::UsageStats{50000, 49800, 50, 50.0f, 400.0f}, 60000);
    CHECK(engine.snapshot(60000).reread_share_pct >= 60.0f);

    // At 54.0% effective ctx (below 55% guard) -> stays Compactar
    engine.record_context_tokens(5400);
    CHECK(engine.snapshot(60000).verdict == wh::CockpitVerdict::Compactar);

    // At 55.0% effective ctx + reread_share >= 60% -> escalates to Handoff!
    engine.record_context_tokens(5500);
    CHECK(engine.snapshot(60000).verdict == wh::CockpitVerdict::Handoff);

    // Tool loop overrides Handoff -> Loop!
    engine.record_tool_call("run_tests", "--all");
    engine.record_tool_call("run_tests", "--all");
    engine.record_tool_call("run_tests", "--all");
    CHECK(engine.snapshot(60000).verdict == wh::CockpitVerdict::Loop);

    // Clearing loop drops back to Handoff (since ctx is still 55% and reread_share >= 60%)
    engine.reset_loop_window();
    CHECK(engine.snapshot(60000).verdict == wh::CockpitVerdict::Handoff);

    // Dropping ctx below 50% drops back to Ok
    engine.record_context_tokens(3000);
    CHECK(engine.snapshot(60000).verdict == wh::CockpitVerdict::Ok);
}

} // namespace

int main() {
    test_machine_monitor_fixtures_and_live();
    test_weighted_burn_reread_and_payback();
    test_spend_window_30m_over_180_minutes();
    test_tool_loop_detector_c23();
    test_verdict_ladder();

    std::printf("[W2] %d/%d assertions passed (%d failed)\n",
                g_tests_passed, g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
