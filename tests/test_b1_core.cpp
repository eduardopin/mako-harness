// Comprehensive unit tests for Workstream B1 (libharness core):
//   - FastTokenizer (fallback BPE/wordpiece, calibration, GGUF v3 vocab + merges)
//   - CockpitEngine (zones, auto-handoff, cache hit, 3-min burn window + sparkline, WarpGrid /status)
//   - PrefixCacheGuardian (64-tok alignment, tool sort invariance, 100% mutation detection, 3-zone builder)

#include "harness/cache_guardian.hpp"
#include "harness/cockpit.hpp"
#include "harness/tokenizer.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>
#include <utility>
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

// --- Helpers to synthesize valid GGUF v3 binary files in /tmp ---

template <typename T>
void write_le(std::ofstream& out, T val) {
    uint64_t u = static_cast<uint64_t>(val);
    uint8_t buf[sizeof(T)];
    for (size_t i = 0; i < sizeof(T); ++i) {
        buf[i] = static_cast<uint8_t>((u >> (i * 8)) & 0xFFu);
    }
    out.write(reinterpret_cast<const char*>(buf), sizeof(T));
}

void write_gguf_str(std::ofstream& out, const std::string& s) {
    write_le<uint64_t>(out, static_cast<uint64_t>(s.size()));
    if (!s.empty()) out.write(s.data(), static_cast<std::streamsize>(s.size()));
}

void write_gguf_kv_str(std::ofstream& out, const std::string& key, const std::string& val) {
    write_gguf_str(out, key);
    write_le<uint32_t>(out, 8u); // GGUF_TYPE_STRING
    write_gguf_str(out, val);
}

void write_gguf_kv_u32(std::ofstream& out, const std::string& key, uint32_t val) {
    write_gguf_str(out, key);
    write_le<uint32_t>(out, 4u); // GGUF_TYPE_UINT32
    write_le<uint32_t>(out, val);
}

void write_gguf_kv_str_array(std::ofstream& out,
                             const std::string& key,
                             const std::vector<std::string>& arr) {
    write_gguf_str(out, key);
    write_le<uint32_t>(out, 9u); // GGUF_TYPE_ARRAY
    write_le<uint32_t>(out, 8u); // elem = STRING
    write_le<uint64_t>(out, static_cast<uint64_t>(arr.size()));
    for (const auto& s : arr) write_gguf_str(out, s);
}

void write_gguf_kv_i32_array(std::ofstream& out,
                             const std::string& key,
                             const std::vector<int32_t>& arr) {
    write_gguf_str(out, key);
    write_le<uint32_t>(out, 9u); // GGUF_TYPE_ARRAY
    write_le<uint32_t>(out, 5u); // elem = INT32
    write_le<uint64_t>(out, static_cast<uint64_t>(arr.size()));
    for (int32_t v : arr) write_le<int32_t>(out, v);
}

// ============================================================================
// 1. FastTokenizer Tests
// ============================================================================

void test_tokenizer_fallback_and_calibration() {
    wh::FastTokenizer tok;
    CHECK(!tok.has_gguf_vocab());
    CHECK(tok.vocab_size() == 0);
    CHECK(tok.encode("").empty());
    CHECK(tok.count_tokens("") == 0);

    // Deterministic encoding
    const std::string prose = "WarpHarness runs 100% deterministically on local SLMs with 64-token blocks.";
    auto ids1 = tok.encode(prose);
    auto ids2 = tok.encode(prose);
    CHECK(!ids1.empty());
    CHECK(ids1 == ids2);
    CHECK(tok.count_tokens(prose) == ids1.size());

    // Code tokens: identifiers, camelCase, snake_case, operators, digits
    const std::string code = "int computeValue(uint32_t max_len) { return a->b == c::d ? 123456 : 0; }";
    auto code_ids = tok.encode(code);
    CHECK(code_ids.size() >= 18 && code_ids.size() <= 45);
    CHECK(tok.encode(code) == code_ids);

    // Numbers split in <= 3-digit chunks ("123456" -> 2 tokens)
    CHECK(tok.encode("123").size() == 1);
    CHECK(tok.encode("123456").size() == 2);
    CHECK(tok.encode("1234567").size() == 3);

    // UTF-8 multi-byte characters handled cleanly
    const std::string utf8 = "Compactação determinística em português";
    auto utf8_ids = tok.encode(utf8);
    CHECK(!utf8_ids.empty());
    CHECK(tok.encode(utf8) == utf8_ids);

    // Message & messages counting
    wh::Message m;
    m.role = wh::Role::Assistant;
    m.content = "Checking test results now.";
    m.reasoning = "Need to inspect failure lines.";
    m.tool_calls.push_back(wh::ToolCall{"call_1", "read_file", "{\"path\":\"src/main.cpp\"}"});
    uint32_t m_toks = tok.count_message_tokens(m);
    CHECK(m_toks > tok.count_tokens(m.content) + tok.count_tokens(m.reasoning));

    std::vector<wh::Message> conv = {m};
    CHECK(tok.count_messages_tokens({}) == 0);
    CHECK(tok.count_messages_tokens(conv) == m_toks + 3u);

    // Usage reconciliation converges toward server-reported token counts
    const uint32_t raw_est = tok.count_tokens(prose);
    const uint32_t server_actual = static_cast<uint32_t>(std::round(raw_est * 1.35));
    for (int i = 0; i < 10; ++i) {
        uint32_t est = tok.count_tokens(prose);
        tok.reconcile_usage(est, server_actual);
    }
    const uint32_t converged = tok.count_tokens(prose);
    CHECK(std::abs(static_cast<int>(converged) - static_cast<int>(server_actual)) <= 1);

    // Guard invalid zero calls
    double scale_before = tok.calibration_scale();
    tok.reconcile_usage(0, 100);
    tok.reconcile_usage(100, 0);
    CHECK_NEAR(tok.calibration_scale(), scale_before, 1e-9);
}

void test_tokenizer_gguf_v3_vocab_only() {
    const std::string path = "/tmp/test_wh_b1_vocab_only.gguf";
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        CHECK(out.is_open());
        out.write("GGUF", 4);
        write_le<uint32_t>(out, 3u); // GGUF v3
        write_le<uint64_t>(out, 0u); // tensor_count
        write_le<uint64_t>(out, 4u); // kv_count

        // Extra metadata before tokens to verify KV skipping
        write_gguf_kv_str(out, "general.architecture", "qwen3");
        write_gguf_kv_u32(out, "qwen3.context_length", 65536u);
        write_gguf_kv_str_array(out, "tokenizer.ggml.tokens", {
            "<unk>", "Hello", " ", "WarpGrid", "!", "code", "_test", "64"
        });
        write_gguf_kv_u32(out, "tokenizer.ggml.unknown_token_id", 0u);
    }

    wh::FastTokenizer tok;
    CHECK(tok.load_gguf_vocab(path));
    CHECK(tok.has_gguf_vocab());
    CHECK(tok.vocab_size() == 8);
    CHECK(tok.decode_token(3) == "WarpGrid");

    const std::string sample = "Hello WarpGrid! code_test 64";
    const std::vector<int32_t> expected = {1, 2, 3, 4, 2, 5, 6, 2, 7};
    const auto got = tok.encode(sample);
    CHECK(got == expected);
    CHECK(tok.count_tokens(sample) == expected.size()); // 0 error!

    // Invalid file fails cleanly
    wh::FastTokenizer bad;
    CHECK(!bad.load_gguf_vocab("/tmp/definitely_nonexistent_gguf_file_xyz.gguf"));
    CHECK(!bad.has_gguf_vocab());

    std::remove(path.c_str());
}

void test_tokenizer_gguf_v3_bpe_merges() {
    const std::string path = "/tmp/test_wh_b1_bpe_merges.gguf";
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        CHECK(out.is_open());
        out.write("GGUF", 4);
        write_le<uint32_t>(out, 3u); // GGUF v3
        write_le<uint64_t>(out, 0u); // tensor_count
        write_le<uint64_t>(out, 5u); // kv_count

        write_gguf_kv_str(out, "tokenizer.ggml.model", "gpt2");
        write_gguf_kv_str_array(out, "tokenizer.ggml.tokens", {
            "<unk>",            // 0
            "h", "e", "l", "o", // 1..4
            "\xC4\xA0",         // 5: 'Ġ' (GPT-2 space)
            "w", "r", "d",      // 6..8
            "he", "ll", "hell", "hello", // 9..12
            "\xC4\xA0w", "\xC4\xA0wo", "\xC4\xA0wor", "\xC4\xA0worl", "\xC4\xA0world", // 13..17
            "<|im_start|>",     // 18
            "<|im_end|>"        // 19
        });
        write_gguf_kv_str_array(out, "tokenizer.ggml.merges", {
            "h e",
            "l l",
            "he ll",
            "hell o",
            "\xC4\xA0 w",
            "\xC4\xA0w o",
            "\xC4\xA0wo r",
            "\xC4\xA0wor l",
            "\xC4\xA0worl d"
        });
        std::vector<int32_t> ttypes(20, 1);
        ttypes[18] = 3; // control/special
        ttypes[19] = 3;
        write_gguf_kv_i32_array(out, "tokenizer.ggml.token_type", ttypes);
        write_gguf_kv_u32(out, "tokenizer.ggml.unknown_token_id", 0u);
    }

    wh::FastTokenizer tok;
    CHECK(tok.load_gguf_vocab(path));
    CHECK(tok.has_gguf_vocab());
    CHECK(tok.vocab_size() == 20);

    const std::string prompt = "<|im_start|>hello world<|im_end|>";
    const std::vector<int32_t> expected = {18, 12, 17, 19};
    const auto got = tok.encode(prompt);
    CHECK(got == expected);
    CHECK(tok.count_tokens(prompt) == 4u); // Exact 0 error!

    std::remove(path.c_str());
}

// ============================================================================
// 2. CockpitEngine Tests
// ============================================================================

void test_cockpit_zones_and_handoff() {
    wh::CockpitEngine engine(65536, 32768);

    // 0% -> GREEN
    engine.record_context_tokens(0);
    auto s = engine.snapshot(100000);
    CHECK(s.zone == wh::Zone::Green);
    CHECK_NEAR(s.ctx_pct, 0.0f, 1e-4);
    CHECK_NEAR(s.effective_ctx_pct, 0.0f, 1e-4);
    CHECK(!engine.should_auto_handoff(75.0f));

    // 59.9% of effective (19628 / 32768 = 59.8999%) -> GREEN
    engine.record_context_tokens(19628);
    s = engine.snapshot(100000);
    CHECK(s.zone == wh::Zone::Green);
    CHECK(!engine.should_auto_handoff(75.0f));

    // 60.0% of effective (19661 / 32768 = 60.0006%) -> YELLOW
    engine.record_context_tokens(19661);
    s = engine.snapshot(100000);
    CHECK(s.zone == wh::Zone::Yellow);
    CHECK(!engine.should_auto_handoff(75.0f));

    // 74.99% of effective (24575 / 32768) -> YELLOW
    engine.record_context_tokens(24575);
    s = engine.snapshot(100000);
    CHECK(s.zone == wh::Zone::Yellow);
    CHECK(!engine.should_auto_handoff(75.0f));

    // 75.0% of effective (24576 / 32768 = 75.0%, hard ctx_pct = 37.5%) -> ORANGE + auto-handoff!
    engine.record_context_tokens(24576);
    s = engine.snapshot(100000);
    CHECK(s.zone == wh::Zone::Orange);
    CHECK_NEAR(s.effective_ctx_pct, 75.0f, 1e-3);
    CHECK_NEAR(s.ctx_pct, 37.5f, 1e-3);
    CHECK(engine.should_auto_handoff(75.0f));
    CHECK(!engine.should_auto_handoff(80.0f));

    // 90.0% of effective (29492 / 32768 = 90.002%) -> RED
    engine.record_context_tokens(29492);
    s = engine.snapshot(100000);
    CHECK(s.zone == wh::Zone::Red);
    CHECK(engine.should_auto_handoff(75.0f));
}

void test_cockpit_usage_cache_and_burn_window() {
    int64_t fake_now = 1000000;
    wh::CockpitEngine engine(65536, 32768);
    engine.set_clock([&]() { return fake_now; });

    // Turn 1 at t = 1,000,000 ms: 1000 prompt (800 cached, 200 reread) + 100 output -> burn = 300
    wh::UsageStats u1{1000, 800, 100, 52.5f, 480.0f};
    engine.record_turn_usage(u1, fake_now);

    // Turn 2 at t = 1,060,000 ms (+60s): 2000 prompt (1900 cached, 100 reread) + 200 output -> burn = 300
    fake_now += 60000;
    wh::UsageStats u2{2000, 1900, 200, 55.0f, 510.0f};
    engine.record_turn_usage(u2, fake_now);

    // Turn 3 at t = 1,120,000 ms (+120s): 3000 prompt (2700 cached, 300 reread) + 300 output -> burn = 600
    fake_now += 60000;
    wh::UsageStats u3{3000, 2700, 300, 54.0f, 500.0f};
    engine.record_turn_usage(u3, fake_now);

    auto s = engine.snapshot(); // uses injectable clock = 1,120,000 ms
    CHECK(s.total_input_tokens == 6000);
    CHECK(s.total_cached_tokens == 5400);
    CHECK(s.total_reread_tokens == 600);
    CHECK(s.total_output_tokens == 600);
    CHECK_NEAR(s.cache_hit_pct, 90.0f, 1e-3); // 5400 / 6000 = 90.0%
    CHECK_NEAR(s.decode_tok_s, 54.0f, 1e-3);
    CHECK_NEAR(s.prefill_tok_s, 500.0f, 1e-3);

    // All 3 turns fall inside the 3-min window: total burn = 300 + 300 + 600 = 1200 tok / 3 min = 400 tok/min
    CHECK_NEAR(s.burn_tok_per_min, 400.0f, 1e-3);
    CHECK(s.burn_sparkline.size() == 12);
    // Bucket checks at ref = 1,120,000:
    //   u3 age = 0 ms       -> bucket 11 = 600
    //   u2 age = 60,000 ms  -> 60000/15000 = 4 -> bucket 11 - 4 = 7 = 300
    //   u1 age = 120,000 ms -> 120000/15000 = 8 -> bucket 11 - 8 = 3 = 300
    CHECK_NEAR(s.burn_sparkline[11], 600.0f, 1e-3);
    CHECK_NEAR(s.burn_sparkline[7],  300.0f, 1e-3);
    CHECK_NEAR(s.burn_sparkline[3],  300.0f, 1e-3);

    // Advance time by 70s (t = 1,190,000 ms): u1 is now 190s old -> expired!
    // Remaining in 3-min window: u2 (300) + u3 (600) = 900 tok / 3 min = 300 tok/min
    auto s2 = engine.snapshot(1190000);
    CHECK_NEAR(s2.burn_tok_per_min, 300.0f, 1e-3);

    // Advance well past 3 minutes: burn drops to 0
    auto s3 = engine.snapshot(1500000);
    CHECK_NEAR(s3.burn_tok_per_min, 0.0f, 1e-4);
    float spark_sum = 0.0f;
    for (float v : s3.burn_sparkline) spark_sum += v;
    CHECK_NEAR(spark_sum, 0.0f, 1e-4);

    // State recorders
    engine.record_prefix_state(256, 4, 2, 1, "block 1 mutated");
    engine.record_pruned(3);
    engine.record_pruned(2);
    engine.record_handoff();
    engine.set_mcp_ok(4);
    auto s4 = engine.snapshot(1120000);
    CHECK(s4.frozen_prefix_tokens == 256);
    CHECK(s4.frozen_prefix_blocks == 4);
    CHECK(s4.prefix_mutations == 2);
    CHECK(s4.last_mutation_block == 1);
    CHECK(s4.last_mutation_reason == "block 1 mutated");
    CHECK(s4.artifacts_pruned == 5);
    CHECK(s4.handoff_count == 1);
    CHECK(s4.mcp_servers_ok == 4);
}

void test_cockpit_warpgrid_status_and_threads() {
    wh::CockpitEngine engine;
    const std::string status_json = R"({
        "model": "qwen3-8b-q4_k_m",
        "backend": "vulkan",
        "ssd_cache_enabled": true,
        "kv_cache": {
            "blocks_used": 412,
            "blocks_total": 2048,
            "utilization_pct": 20.117
        },
        "latency": {
            "decode_tok_per_sec": 52.4,
            "prefill_tok_per_sec": 488.0,
            "live_tok_per_sec": 51.0
        },
        "slots": [
            {"slot_id": 0, "active": false, "pos": 0},
            {"slot_id": 2, "active": true,  "pos": 1024}
        ]
    })";

    engine.update_from_warpgrid_status(status_json);
    auto s = engine.snapshot(10000);
    CHECK(s.warpgrid_connected);
    CHECK(s.model_name == "qwen3-8b-q4_k_m");
    CHECK(s.backend_name == "vulkan");
    CHECK(s.kv_blocks_used == 412);
    CHECK(s.kv_blocks_total == 2048);
    CHECK(s.ssd_cache_enabled);
    CHECK_NEAR(s.decode_tok_s, 52.4f, 1e-3);
    CHECK_NEAR(s.prefill_tok_s, 488.0f, 1e-3);
    CHECK(s.active_slot_id == 2);

    // Malformed status disconnects cleanly
    engine.update_from_warpgrid_status("{broken json");
    CHECK(!engine.snapshot(10000).warpgrid_connected);

    // Thread-safety smoke test
    std::atomic<bool> stop{false};
    std::thread writer([&]() {
        for (int i = 0; i < 200; ++i) {
            engine.record_context_tokens(static_cast<uint32_t>(i * 100));
            engine.record_turn_usage(wh::UsageStats{100, 90, 20, 50.0f, 400.0f}, 200000 + i * 100);
        }
        stop.store(true);
    });
    uint32_t reads = 0;
    bool all_spark_ok = true;
    do {
        auto snap = engine.snapshot(220000);
        if (snap.burn_sparkline.size() != 12) all_spark_ok = false;
        ++reads;
    } while (!stop.load());
    writer.join();
    CHECK(all_spark_ok);
    CHECK(reads > 0);
}

// ============================================================================
// 3. PrefixCacheGuardian Tests
// ============================================================================

void test_guardian_alignment_and_tool_sort_invariance() {
    wh::FastTokenizer tok;
    wh::PrefixCacheGuardian g1(64, true);
    wh::PrefixCacheGuardian g2(64, true);
    wh::PrefixCacheGuardian g3(64, true);

    const std::string sys =
        "You are WarpHarness, a deterministic C++20 coding agent running on local SLMs. "
        "Always keep diffs surgical, run unit tests before claiming success, and never mutate frozen prefix blocks.";

    std::vector<std::pair<std::string, std::string>> tools_a = {
        {"write_file", "{\"path\":\"string\",\"content\":\"string\"}"},
        {"bash",       "{\"command\":\"string\",\"timeout_ms\":\"integer\"}"},
        {"read_file",  "{\"path\":\"string\",\"start_line\":\"integer\"}"},
        {"git_diff",   "{\"staged\":\"boolean\"}"}
    };
    std::vector<std::pair<std::string, std::string>> tools_b = {
        {"read_file",  "{\"path\":\"string\",\"start_line\":\"integer\"}"},
        {"git_diff",   "{\"staged\":\"boolean\"}"},
        {"write_file", "{\"path\":\"string\",\"content\":\"string\"}"},
        {"bash",       "{\"command\":\"string\",\"timeout_ms\":\"integer\"}"}
    };
    std::vector<std::pair<std::string, std::string>> tools_c = {
        {"bash",       "{\"command\":\"string\",\"timeout_ms\":\"integer\"}"},
        {"git_diff",   "{\"staged\":\"boolean\"}"},
        {"read_file",  "{\"path\":\"string\",\"start_line\":\"integer\"}"},
        {"write_file", "{\"path\":\"string\",\"content\":\"string\"}"}
    };

    auto r1 = g1.freeze_static_prefix(sys, tools_a, tok);
    auto r2 = g2.freeze_static_prefix(sys, tools_b, tok);
    auto r3 = g3.freeze_static_prefix(sys, tools_c, tok);

    // Exact 64-token alignment
    CHECK(r1.token_count > 0);
    CHECK((r1.token_count % 64u) == 0u);
    CHECK(r1.num_blocks == r1.token_count / 64u);
    CHECK(r1.block_hashes.size() == r1.num_blocks);
    CHECK(tok.encode(r1.aligned_prefix).size() == r1.token_count);

    // Lexicographical tool sorting invariance across all permutations
    CHECK(r1.aligned_prefix == r2.aligned_prefix);
    CHECK(r1.aligned_prefix == r3.aligned_prefix);
    CHECK(r1.token_count == r2.token_count);
    CHECK(r1.block_hashes == r2.block_hashes);
    CHECK(r1.block_hashes == r3.block_hashes);

    // Verify exact alignment across many varying prompt sizes (1..150 extra words)
    for (int extra = 0; extra < 40; ++extra) {
        std::string p = "Rule set:";
        for (int w = 0; w < extra; ++w) p += " tok" + std::to_string(w);
        wh::PrefixCacheGuardian gx(64, true);
        auto rx = gx.freeze_static_prefix(p, {}, tok);
        CHECK((rx.token_count % 64u) == 0u);
        CHECK(tok.encode(rx.aligned_prefix).size() == rx.token_count);
    }
}

void test_guardian_mutation_detection_every_block() {
    wh::FastTokenizer tok;
    wh::PrefixCacheGuardian guardian(64, true);

    // Build a multi-block prefix with distinct identifiable markers spaced cleanly across >= 4 blocks
    std::string sys;
    for (int i = 0; i < 180; ++i) {
        sys += "MARKER_" + std::to_string(i) + " ";
    }

    auto frozen = guardian.freeze_static_prefix(sys, {}, tok);
    CHECK(frozen.num_blocks >= 4u);
    CHECK((frozen.token_count % 64u) == 0u);

    // Intact prefix verifies cleanly
    auto ok_res = guardian.verify_prefix(frozen.aligned_prefix, tok, true);
    CHECK(ok_res.ok);
    CHECK(ok_res.first_broken_block == -1);
    CHECK(guardian.mutation_count() == 0);

    // Verify 100% mutation detection across EVERY frozen block (block 0, all middle blocks, last block)
    auto find_first_diff_token_block = [&](const std::string& a, const std::string& b) -> int32_t {
        auto ta = tok.encode(a);
        auto tb = tok.encode(b);
        size_t n = std::min(ta.size(), tb.size());
        for (size_t i = 0; i < n; ++i) {
            if (ta[i] != tb[i]) return static_cast<int32_t>(i / 64u);
        }
        return static_cast<int32_t>(n / 64u);
    };

    auto mutate_marker = [&](const std::string& needle) {
        std::string s = frozen.aligned_prefix;
        size_t pos = s.find(needle);
        s.replace(pos, 6, "MUTATE"); // same byte length, changes token ID in that exact block
        return s;
    };

    // Map each frozen block [0 .. num_blocks - 1] to a concrete marker inside that block
    std::vector<std::string> marker_for_block(frozen.num_blocks);
    for (int i = 0; i < 180; ++i) {
        std::string mk = "MARKER_" + std::to_string(i);
        if (frozen.aligned_prefix.find(mk) == std::string::npos) continue;
        int32_t blk = find_first_diff_token_block(frozen.aligned_prefix, mutate_marker(mk));
        if (blk >= 0 && static_cast<uint32_t>(blk) < frozen.num_blocks &&
            marker_for_block[static_cast<size_t>(blk)].empty()) {
            marker_for_block[static_cast<size_t>(blk)] = mk;
        }
    }

    uint32_t expected_mutations = 0;
    for (uint32_t b = 0; b < frozen.num_blocks; ++b) {
        CHECK(!marker_for_block[b].empty());
        std::string mut = mutate_marker(marker_for_block[b]);
        auto vr = guardian.verify_prefix(mut, tok, true);
        ++expected_mutations;
        CHECK(!vr.ok);
        CHECK(vr.first_broken_block == static_cast<int32_t>(b));
        CHECK(guardian.mutation_count() == expected_mutations);
        CHECK(guardian.last_mutation_block() == static_cast<int32_t>(b));
        CHECK(!guardian.last_mutation_reason().empty());
    }

    const int32_t mid_blk = static_cast<int32_t>(frozen.num_blocks / 2);
    const std::string& needle_mid = marker_for_block[static_cast<size_t>(mid_blk)];

    // Truncation mutation detected at exact truncated block
    {
        size_t cut_pos = frozen.aligned_prefix.find(needle_mid);
        std::string truncated = frozen.aligned_prefix.substr(0, cut_pos);
        auto vr = guardian.verify_prefix(truncated, tok, true);
        ++expected_mutations;
        CHECK(!vr.ok);
        CHECK(vr.first_broken_block >= 0 && vr.first_broken_block <= mid_blk);
        CHECK(guardian.mutation_count() == expected_mutations);
    }

    // Strict vs non-strict check when extra tokens are appended after frozen boundary
    {
        std::string extended = frozen.aligned_prefix + "\nDynamic appendix after freeze.";
        auto vr_non_strict = guardian.verify_prefix(extended, tok, false);
        CHECK(vr_non_strict.ok);
        CHECK(vr_non_strict.first_broken_block == -1);

        auto vr_strict = guardian.verify_prefix(extended, tok, true);
        ++expected_mutations;
        CHECK(!vr_strict.ok);
        CHECK(vr_strict.first_broken_block == static_cast<int32_t>(frozen.num_blocks));
        CHECK(guardian.mutation_count() == expected_mutations);
    }

    // build_guarded_messages enforces 3-zone layout and blocks mutated prefix when strict_freeze=true
    {
        auto make_msg = [](wh::Role role, std::string content) {
            wh::Message m;
            m.role    = role;
            m.content = std::move(content);
            return m;
        };

        std::vector<wh::Message> hist;
        hist.push_back(make_msg(wh::Role::System, "rogue injected system"));
        hist.push_back(make_msg(wh::Role::User, "Implement kernel"));
        hist.push_back(make_msg(wh::Role::Assistant, "Working on it."));

        std::string mut = mutate_marker(needle_mid);
        wh::PrefixCacheGuardian::VerifyResult vr;
        auto msgs = guardian.build_guarded_messages(mut, hist, "Run unit tests now.", tok, &vr);

        CHECK(!vr.ok);
        CHECK(vr.first_broken_block == mid_blk);
        // Zone 1 (restored frozen prefix) + Zone 2 (u1, a1; stray_sys stripped) + Zone 3 (dynamic tail) = 4
        CHECK(msgs.size() == 4);
        CHECK(msgs[0].role == wh::Role::System);
        CHECK(msgs[0].content == frozen.aligned_prefix); // mutation blocked!
        CHECK(msgs[1].role == wh::Role::User && msgs[1].content == "Implement kernel");
        CHECK(msgs[2].role == wh::Role::Assistant && msgs[2].content == "Working on it.");
        CHECK(msgs[3].role == wh::Role::User && msgs[3].content == "Run unit tests now.");
    }
}

} // namespace

int main() {
    test_tokenizer_fallback_and_calibration();
    test_tokenizer_gguf_v3_vocab_only();
    test_tokenizer_gguf_v3_bpe_merges();
    test_cockpit_zones_and_handoff();
    test_cockpit_usage_cache_and_burn_window();
    test_cockpit_warpgrid_status_and_threads();
    test_guardian_alignment_and_tool_sort_invariance();
    test_guardian_mutation_detection_every_block();

    std::printf("[B1] %d/%d assertions passed (%d failed)\n",
                g_tests_passed, g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
