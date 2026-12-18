// Comprehensive unit & benchmark tests for v2.9 Sovereign 4-Layer Memory Engine
// (include/harness/memory.hpp).

#include "harness/memory.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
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

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const std::string& tag) {
        static std::atomic<uint64_t> seq{0};
        std::error_code ec;
        auto base = std::filesystem::temp_directory_path(ec);
        if (ec || base.empty()) base = "/tmp";
#if !defined(_WIN32)
        uint64_t pid = static_cast<uint64_t>(::getpid());
#else
        uint64_t pid = 0;
#endif
        path = base / ("wh_test_v29_mem_" + tag + "_" + std::to_string(pid) + "_" +
                       std::to_string(seq.fetch_add(1, std::memory_order_relaxed)));
        std::filesystem::create_directories(path, ec);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

std::string read_file_text(const std::filesystem::path& p) {
    std::ifstream in(p);
    if (!in.is_open()) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// ============================================================================
// 1. Dual-Scope Storage, Reload Persistence, MEMORY.md Generation & Ingestion
// ============================================================================

void test_dual_scope_persistence_and_markdown() {
    TempDir tmp("dual_scope");
    std::string ws_dir     = (tmp.path / "workspace").string();
    std::string global_dir = (tmp.path / "global_mem").string();

    std::string global_id;
    std::string project_id;

    {
        wh::SovereignMemoryStore store;
        CHECK(store.open(ws_dir, global_dir));
        CHECK(store.is_open());

        wh::MemoryEntry g;
        g.scope        = wh::MemoryScope::Global;
        g.layer        = wh::MemoryLayer::Semantic;
        g.category     = "hardware";
        g.title        = "DGX Spark workstation specs";
        g.content      = "DGX Spark runs at 192.168.1.50 with 128 GiB unified memory and Blackwell GPU.";
        g.tags         = {"dgx", "hardware", "local-llm"};
        g.entities     = {"dgx-spark", "192.168.1.50"};
        g.pinned       = true;
        g.source_model = "user";
        bool created = false;
        global_id = store.store(g, &created);
        CHECK(created);
        CHECK(global_id.rfind("mem_", 0) == 0);

        wh::MemoryEntry p;
        p.scope         = wh::MemoryScope::Project;
        p.layer         = wh::MemoryLayer::Semantic;
        p.category      = "architecture";
        p.title         = "Zero external C++20 dependencies";
        p.content       = "libharness headers must use only C++20 stdlib and internal harness headers.";
        p.tags          = {"cpp20", "architecture"};
        p.entities      = {"include/harness/memory.hpp", "include/harness/types.hpp"};
        p.pinned        = false;
        p.source_model  = "claude-opus-4-6";
        p.source_commit = "deadbeef";
        project_id = store.store(p, &created);
        CHECK(created);
        CHECK(project_id.rfind("mem_", 0) == 0);
        CHECK(project_id != global_id);

        auto st = store.stats();
        CHECK(st.global_active == 1);
        CHECK(st.project_active == 1);
        CHECK(st.pinned_total == 1);
        CHECK(st.superseded_total == 0);
    }

    // Verify WAL and MEMORY.md files exist in both Global and Project directories
    auto global_wal = std::filesystem::path(global_dir) / "memories.jsonl";
    auto global_md  = std::filesystem::path(global_dir) / "MEMORY.md";
    auto proj_wal   = std::filesystem::path(ws_dir) / ".mako" / "memory" / "memories.jsonl";
    auto proj_md    = std::filesystem::path(ws_dir) / ".mako" / "memory" / "MEMORY.md";

    CHECK(std::filesystem::exists(global_wal));
    CHECK(std::filesystem::exists(global_md));
    CHECK(std::filesystem::exists(proj_wal));
    CHECK(std::filesystem::exists(proj_md));

    std::string global_md_text = read_file_text(global_md);
    CHECK(global_md_text.find("# Sovereign Memory (Global)") != std::string::npos);
    CHECK(global_md_text.find("## hardware") != std::string::npos);
    CHECK(global_md_text.find("[pinned]") != std::string::npos);
    CHECK(global_md_text.find(global_id) != std::string::npos);

    std::string proj_md_text = read_file_text(proj_md);
    CHECK(proj_md_text.find("# Sovereign Memory (Project)") != std::string::npos);
    CHECK(proj_md_text.find("## architecture") != std::string::npos);
    CHECK(proj_md_text.find(project_id) != std::string::npos);
    CHECK(proj_md_text.find("deadbeef") != std::string::npos);

    // Append a hand-edited bullet to Project MEMORY.md (non-destructive ingestion test)
    {
        std::ofstream out(proj_md, std::ios::app);
        out << "\n## workflow\n";
        out << "- [pinned] **Compiler flags**: Always compile tests with -Wall -Wextra and zero warnings.\n";
    }

    // Reload into a brand-new instance
    {
        wh::SovereignMemoryStore reloaded;
        CHECK(reloaded.open(ws_dir, global_dir));

        wh::MemoryEntry g_out, p_out;
        CHECK(reloaded.get_entry(global_id, g_out));
        CHECK(g_out.scope == wh::MemoryScope::Global);
        CHECK(g_out.pinned == true);
        CHECK(g_out.title == "DGX Spark workstation specs");

        CHECK(reloaded.get_entry(project_id, p_out));
        CHECK(p_out.scope == wh::MemoryScope::Project);
        CHECK(p_out.source_commit == "deadbeef");
        CHECK(p_out.entities.size() == 2);

        // Hand-edited bullet must be ingested as an active pinned project memory
        auto st = reloaded.stats();
        CHECK(st.global_active == 1);
        CHECK(st.project_active == 2);
        CHECK(st.pinned_total == 2);

        wh::RecallQuery q;
        q.text = "compiler flags warnings";
        auto hits = reloaded.recall(q);
        CHECK(!hits.empty());
        CHECK(hits[0].entry.source_model == "human");
        CHECK(hits[0].entry.category == "workflow");
        CHECK(hits[0].entry.pinned == true);
    }

    // Reloading a THIRD time must NOT duplicate the ingested Markdown bullet
    {
        wh::SovereignMemoryStore third;
        CHECK(third.open(ws_dir, global_dir));
        auto st = third.stats();
        CHECK(st.global_active == 1);
        CHECK(st.project_active == 2);
        CHECK(st.pinned_total == 2);
    }
}

// ============================================================================
// 2. Bi-Temporal Supersede, Forget & Pin
// ============================================================================

void test_bitemporal_supersede_and_forget() {
    TempDir tmp("bitemporal");
    std::string ws_dir     = (tmp.path / "ws").string();
    std::string global_dir = (tmp.path / "global").string();

    wh::SovereignMemoryStore store;
    CHECK(store.open(ws_dir, global_dir));

    wh::MemoryEntry old_fact;
    old_fact.scope        = wh::MemoryScope::Project;
    old_fact.category     = "architecture";
    old_fact.title        = "KV cache block alignment 32 tokens";
    old_fact.content      = "Prefix cache blocks align on 32-token boundaries in legacy v1 engine.";
    old_fact.entities     = {"include/harness/cache_guardian.hpp"};
    old_fact.source_model = "codex";
    std::string old_id = store.store(old_fact);
    CHECK(!old_id.empty());

    wh::MemoryEntry new_fact;
    new_fact.title        = "KV cache block alignment 64 tokens";
    new_fact.content      = "Prefix cache blocks align on 64-token boundaries for WarpGrid RadixPrefixCache v2.";
    new_fact.source_model = "claude-opus-4-6";
    std::string new_id;
    CHECK(store.supersede(old_id, new_fact, &new_id));
    CHECK(!new_id.empty());
    CHECK(new_id != old_id);

    // Superseding an already-superseded entry must fail cleanly
    CHECK(!store.supersede(old_id, new_fact));

    // Verify bi-temporal fields on old entry
    wh::MemoryEntry old_loaded;
    CHECK(store.get_entry(old_id, old_loaded));
    CHECK(!old_loaded.is_active());
    CHECK(old_loaded.valid_until_ms > 0);
    CHECK(old_loaded.superseded_by == new_id);

    // Verify replacement inherited scope, category, and entities
    wh::MemoryEntry new_loaded;
    CHECK(store.get_entry(new_id, new_loaded));
    CHECK(new_loaded.is_active());
    CHECK(new_loaded.scope == wh::MemoryScope::Project);
    CHECK(new_loaded.category == "architecture");
    CHECK(new_loaded.entities.size() == 1);

    // Default recall (include_historical = false) returns ONLY the new active fact
    wh::RecallQuery q;
    q.text = "KV cache block alignment boundaries";
    auto active_hits = store.recall(q);
    CHECK(active_hits.size() == 1);
    CHECK(active_hits[0].entry.id == new_id);

    // Historical recall (include_historical = true) returns BOTH old and new facts
    q.include_historical = true;
    auto hist_hits = store.recall(q);
    CHECK(hist_hits.size() == 2);
    bool saw_old = false;
    bool saw_new = false;
    for (const auto& h : hist_hits) {
        if (h.entry.id == old_id) {
            saw_old = true;
            CHECK(!h.entry.is_active());
            CHECK(h.entry.superseded_by == new_id);
            CHECK(h.entry.valid_until_ms > 0);
        }
        if (h.entry.id == new_id) {
            saw_new = true;
            CHECK(h.entry.is_active());
        }
    }
    CHECK(saw_old);
    CHECK(saw_new);

    // Verify MEMORY.md includes the Superseded History section
    std::string md_text = read_file_text(std::filesystem::path(ws_dir) / ".mako" / "memory" / "MEMORY.md");
    CHECK(md_text.find("## Superseded History") != std::string::npos);
    CHECK(md_text.find("superseded by `" + new_id + "`") != std::string::npos);

    // Test set_pinned and forget + persistence across reload
    CHECK(store.set_pinned(new_id, true));
    CHECK(store.stats().pinned_total == 1);
    CHECK(store.stats().superseded_total == 1);

    wh::MemoryEntry temp_fact;
    temp_fact.category = "bugfix";
    temp_fact.title    = "Temporary debug flag";
    temp_fact.content  = "Verbose tracing was turned on for local profiling.";
    std::string temp_id = store.store(temp_fact);
    CHECK(store.forget(temp_id));
    CHECK(!store.forget(temp_id)); // already inactive

    // Reload and verify bi-temporal state persisted accurately
    wh::SovereignMemoryStore reloaded;
    CHECK(reloaded.open(ws_dir, global_dir));
    wh::MemoryEntry old_r, new_r, temp_r;
    CHECK(reloaded.get_entry(old_id, old_r));
    CHECK(!old_r.is_active());
    CHECK(old_r.superseded_by == new_id);
    CHECK(reloaded.get_entry(new_id, new_r));
    CHECK(new_r.is_active());
    CHECK(new_r.pinned == true);
    CHECK(reloaded.get_entry(temp_id, temp_r));
    CHECK(!temp_r.is_active());
    CHECK(temp_r.valid_until_ms > 0);
}

// ============================================================================
// 3. Automatic Deduplication (Exact & Jaccard >= 0.85 within Scope+Category)
// ============================================================================

void test_automatic_deduplication() {
    TempDir tmp("dedup");
    wh::SovereignMemoryStore store;
    CHECK(store.open((tmp.path / "ws").string(), (tmp.path / "global").string()));

    wh::MemoryEntry e1;
    e1.scope      = wh::MemoryScope::Project;
    e1.category   = "decision";
    e1.title      = "Use append-only JSONL WAL for crash safety";
    e1.content    = "All sovereign memory mutations append JSONL records with fsync before regenerating markdown snapshot.";
    e1.tags       = {"wal", "durability"};
    e1.entities   = {"include/harness/memory.hpp"};
    e1.confidence = 0.85;

    bool created1 = false;
    std::string id1 = store.store(e1, &created1);
    CHECK(created1);

    // Near-identical fact (1 minor wording tweak -> Jaccard >= 0.85) in same scope + category
    wh::MemoryEntry e2 = e1;
    e2.content    = "All sovereign memory mutations append JSONL records with fsync before regenerating markdown snapshots.";
    e2.tags       = {"wal", "crash-safe"};
    e2.entities   = {"include/harness/memory.hpp", "memories.jsonl"};
    e2.confidence = 0.95;
    e2.pinned     = true;

    bool created2 = true;
    std::string id2 = store.store(e2, &created2);
    CHECK(!created2);
    CHECK(id2 == id1);

    // Verify metadata merged cleanly without duplicating
    wh::MemoryEntry merged;
    CHECK(store.get_entry(id1, merged));
    CHECK(merged.pinned == true);
    CHECK(merged.confidence >= 0.94);
    CHECK(merged.tags.size() == 3);     // wal, durability, crash-safe
    CHECK(merged.entities.size() == 2); // memory.hpp, memories.jsonl
    CHECK(store.stats().project_active == 1);

    // Same text in DIFFERENT category creates a separate entry
    wh::MemoryEntry e3 = e1;
    e3.category = "workflow";
    bool created3 = false;
    std::string id3 = store.store(e3, &created3);
    CHECK(created3);
    CHECK(id3 != id1);

    // Same text in DIFFERENT scope (Global) creates a separate entry
    wh::MemoryEntry e4 = e1;
    e4.scope = wh::MemoryScope::Global;
    bool created4 = false;
    std::string id4 = store.store(e4, &created4);
    CHECK(created4);
    CHECK(id4 != id1);
    CHECK(store.stats().project_active == 2);
    CHECK(store.stats().global_active == 1);
}

// ============================================================================
// 4. BM25 + Entity/File Graph Boost + Vector Fusion + Latency Benchmark (< 5ms)
// ============================================================================

void test_bm25_entity_graph_and_latency() {
    TempDir tmp("bm25_graph");
    wh::SovereignMemoryStore store;
    CHECK(store.open((tmp.path / "ws").string(), (tmp.path / "global").string()));

    // Memory A: directly linked to cache_guardian.hpp AND RadixPrefixCache
    wh::MemoryEntry mem_a;
    mem_a.scope    = wh::MemoryScope::Project;
    mem_a.category = "architecture";
    mem_a.title    = "CacheGuardian prefix freeze invariant";
    mem_a.content  = "Frozen Zone 0/1 tokens must never mutate mid-session to preserve RadixPrefixCache hits.";
    mem_a.entities = {"include/harness/cache_guardian.hpp", "RadixPrefixCache"};
    mem_a.tags     = {"kv-cache", "prefix"};
    std::string id_a = store.store(mem_a);

    // Memory B: linked via 1-hop entity graph (shares RadixPrefixCache with A, does NOT mention cache_guardian.hpp!)
    wh::MemoryEntry mem_b;
    mem_b.scope    = wh::MemoryScope::Project;
    mem_b.category = "architecture";
    mem_b.title    = "WarpGrid 64-token block sizing";
    mem_b.content  = "Engine schedules KV blocks in multiples of sixty four tokens for optimal memory throughput.";
    mem_b.entities = {"RadixPrefixCache", "WarpGridEngine"};
    mem_b.tags     = {"kv-blocks", "performance"};
    std::string id_b = store.store(mem_b);

    // Memory C: unrelated topic
    wh::MemoryEntry mem_c;
    mem_c.scope    = wh::MemoryScope::Project;
    mem_c.category = "ui";
    mem_c.title    = "Solarized dark terminal palette";
    mem_c.content  = "TUI sidebar uses muted cyan borders and amber highlights for warning indicators.";
    mem_c.entities = {"src/tui/theme.cpp"};
    mem_c.tags     = {"theme", "colors"};
    std::string id_c = store.store(mem_c);

    // Query with active_files = {"include/harness/cache_guardian.hpp"}
    // Must rank A (direct entity match) #1, B (1-hop entity graph neighbor via RadixPrefixCache) #2, and exclude C!
    wh::RecallQuery q_graph;
    q_graph.text         = "prefix optimization";
    q_graph.active_files = {"include/harness/cache_guardian.hpp"};
    auto hits = store.recall(q_graph);
    CHECK(hits.size() >= 2);
    CHECK(hits[0].entry.id == id_a);
    CHECK(hits[0].match_reason.find("entity_direct") != std::string::npos);
    CHECK(hits[1].entry.id == id_b);
    CHECK(hits[1].match_reason.find("entity_graph_1hop") != std::string::npos);
    for (const auto& h : hits) {
        CHECK(h.entry.id != id_c);
    }

    // Cosine similarity unit checks + optional offline vector fusion
    CHECK(std::fabs(wh::cosine_similarity(std::vector<float>{1.0f, 0.0f}, std::vector<float>{1.0f, 0.0f}) - 1.0) < 1e-6);
    CHECK(std::fabs(wh::cosine_similarity(std::vector<float>{1.0f, 0.0f}, std::vector<float>{0.0f, 1.0f})) < 1e-6);
    CHECK(std::fabs(wh::cosine_similarity(std::vector<float>{}, std::vector<float>{1.0f})) < 1e-6);

    // Enable optional custom embedder to verify hybrid BM25 + vector fusion without network calls
    wh::EmbeddingConfig ecfg;
    ecfg.enabled = true;
    store.set_embedding_config(ecfg);
    store.set_embed_fn([](const std::string& text) -> std::vector<float> {
        if (text.find("color") != std::string::npos || text.find("palette") != std::string::npos ||
            text.find("appearance") != std::string::npos) {
            return {0.0f, 1.0f, 0.0f};
        }
        return {1.0f, 0.0f, 0.0f};
    });
    CHECK(store.set_entry_embedding(id_a, {1.0f, 0.0f, 0.0f}));
    CHECK(store.set_entry_embedding(id_c, {0.0f, 1.0f, 0.0f}));

    wh::RecallQuery q_vec;
    q_vec.text = "appearance"; // zero lexical overlap with mem_c, matched via cosine vector!
    auto vec_hits = store.recall(q_vec);
    CHECK(!vec_hits.empty());
    CHECK(vec_hits[0].entry.id == id_c);
    CHECK(vec_hits[0].match_reason.find("vector") != std::string::npos);

    // Disable embeddings -> pure BM25+graph benchmark with 200+ distinct entries (< 5 ms!)
    ecfg.enabled = false;
    store.set_embedding_config(ecfg);
    store.set_embed_fn(nullptr);

    static const char* kTopics[] = {
        "tokenizer", "allocator", "checkpoint", "socket", "scheduler",
        "compactor", "telemetry", "sandbox", "clipboard", "workspace",
        "renderer", "profiler", "watcher", "dispatcher", "serializer",
        "validator", "migrator", "router", "monitor", "orchestrator"
    };
    static const char* kSubsystems[] = {
        "posix_pipe", "ring_buffer", "unix_domain", "radix_tree", "wal_replay",
        "utf8_scanner", "diff_hunk", "mcp_stdio", "sse_parser", "git_index"
    };

    for (int i = 0; i < 200; ++i) {
        wh::MemoryEntry m;
        m.scope    = (i % 5 == 0) ? wh::MemoryScope::Global : wh::MemoryScope::Project;
        m.category = (i % 3 == 0) ? "architecture" : ((i % 3 == 1) ? "bugfix" : "workflow");
        const char* topic  = kTopics[i % 20];
        const char* subsys = kSubsystems[(i / 20) % 10];
        std::string uid    = "item" + std::to_string(1000 + i);
        m.title    = std::string(topic) + " " + subsys + " invariant " + uid;
        m.content  = "Engineering fact " + uid + " for " + topic + " using " + subsys +
                     " with shard" + std::to_string(i * 7 + 13) + " and bucket" + std::to_string(i * 11 + 5) +
                     " verifying lock ordering.";
        m.tags     = {"bench", topic, subsys};
        m.entities = {"src/" + std::string(topic) + "_" + std::to_string(i) + ".cpp"};
        store.store(m);
    }

    const size_t active_total = store.stats().global_active + store.stats().project_active;
    CHECK(active_total >= 200);

    wh::RecallQuery q_bench;
    q_bench.text         = "CacheGuardian prefix freeze RadixPrefixCache lock ordering";
    q_bench.active_files = {"include/harness/cache_guardian.hpp"};
    q_bench.limit        = 8;

    auto t0 = std::chrono::steady_clock::now();
    auto bench_hits = store.recall(q_bench);
    auto t1 = std::chrono::steady_clock::now();
    double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    std::printf("[BENCH] recall over %zu active entries took %.3f ms\n",
                active_total, elapsed_ms);

    CHECK(!bench_hits.empty());
    CHECK(bench_hits[0].entry.id == id_a);
    CHECK(elapsed_ms < 5.0);
}

// ============================================================================
// 5. Deterministic Cache-Friendly Stable Memory Block & Dynamic Recall Block
// ============================================================================

void test_deterministic_stable_memory_block() {
    TempDir tmp("stable_prefix");
    wh::SovereignMemoryStore store;
    CHECK(store.open((tmp.path / "ws").string(), (tmp.path / "global").string()));

    // Insert pinned & unpinned entries in unsorted order
    wh::MemoryEntry p1;
    p1.scope    = wh::MemoryScope::Project;
    p1.category = "workflow";
    p1.title    = "Zero warning build rule";
    p1.content  = "Compile with -Wall -Wextra and treat warnings seriously.";
    p1.pinned   = true;
    std::string id_p1 = store.store(p1);

    wh::MemoryEntry g1;
    g1.scope    = wh::MemoryScope::Global;
    g1.category = "hardware";
    g1.title    = "Local GPU VRAM cap";
    g1.content  = "Keep quantized model footprint under 24 GiB on desktop workstation.";
    g1.pinned   = true;
    std::string id_g1 = store.store(g1);

    wh::MemoryEntry p2;
    p2.scope    = wh::MemoryScope::Project;
    p2.category = "architecture";
    p2.title    = "Prefix block boundary";
    p2.content  = "Align frozen system prefix to 64 tokens.";
    p2.pinned   = true;
    std::string id_p2 = store.store(p2);

    wh::MemoryEntry unpinned;
    unpinned.scope    = wh::MemoryScope::Project;
    unpinned.category = "bugfix";
    unpinned.title    = "Transient parser quirk";
    unpinned.content  = "Do not include unpinned entries in stable prefix.";
    unpinned.pinned   = false;
    std::string id_unpinned = store.store(unpinned);

    std::string block1 = store.build_stable_memory_block(3500);
    // Perform dynamic recalls (which mutate access_count & last_accessed_ms)
    wh::RecallQuery q;
    q.text = "prefix block boundary";
    auto dyn_block = store.build_dynamic_recall_block(q, 2500);
    CHECK(!dyn_block.empty());
    CHECK(dyn_block.find("## Recalled Memory") != std::string::npos);

    std::string block2 = store.build_stable_memory_block(3500);
    // Byte-for-byte identical across calls (never breaks CacheGuardian!)
    CHECK(block1 == block2);
    CHECK(!block1.empty());

    // Contains ONLY pinned entries, never unpinned
    CHECK(block1.find(id_g1) != std::string::npos);
    CHECK(block1.find(id_p2) != std::string::npos);
    CHECK(block1.find(id_p1) != std::string::npos);
    CHECK(block1.find(id_unpinned) == std::string::npos);

    // Deterministic ordering: Global before Project, and Project/architecture before Project/workflow
    size_t pos_g1 = block1.find(id_g1);
    size_t pos_p2 = block1.find(id_p2);
    size_t pos_p1 = block1.find(id_p1);
    CHECK(pos_g1 < pos_p2);
    CHECK(pos_p2 < pos_p1);

    // Reloading into a fresh store instance must produce the EXACT same stable prefix bytes!
    wh::SovereignMemoryStore reloaded;
    CHECK(reloaded.open((tmp.path / "ws").string(), (tmp.path / "global").string()));
    std::string block3 = reloaded.build_stable_memory_block(3500);
    CHECK(block3 == block1);

    // Respect max_chars budget strictly
    std::string small_block = store.build_stable_memory_block(180);
    CHECK(small_block.size() <= 180);
}

// ============================================================================
// 6. Auto-Consolidation from GroundTruthLedger (Idempotent / Zero Duplicates)
// ============================================================================

void test_consolidate_from_ledger() {
    TempDir tmp("ledger_consolidation");
    std::string ws_dir     = (tmp.path / "ws").string();
    std::string global_dir = (tmp.path / "global").string();

    wh::GroundTruthLedger ledger;
    CHECK(ledger.open(ws_dir, ".harness"));
    ledger.record_decision("Adopt bi-temporal append-only JSONL WAL for Sovereign Memory.");
    ledger.record_decision("Keep pinned memories sorted deterministically for 100% KV prefix hits.");
    ledger.record_test_run("g++ -O3 -std=c++20 tests/test_v29_memory.cpp -o tests/test_v29_memory",
                           0, "All 42 checks passed with 0 warnings");
    ledger.record_edited_file("include/harness/memory.hpp", 1, 250,
                              "Implement SovereignMemoryStore hybrid BM25 + entity graph engine");

    wh::SovereignMemoryStore store;
    CHECK(store.open(ws_dir, global_dir));

    size_t first_count = store.consolidate_from_ledger(ledger, "consolidation-v29");
    CHECK(first_count == 4);
    CHECK(store.stats().project_active == 4);

    // Running consolidate_from_ledger again on the same ledger MUST produce 0 duplicates!
    size_t second_count = store.consolidate_from_ledger(ledger, "consolidation-v29");
    CHECK(second_count == 0);
    CHECK(store.stats().project_active == 4);

    // Adding one new decision to ledger -> consolidates ONLY that 1 new fact
    ledger.record_decision("Use pure C++20 cosine similarity hook for optional vector embeddings.");
    size_t third_count = store.consolidate_from_ledger(ledger, "consolidation-v29");
    CHECK(third_count == 1);
    CHECK(store.stats().project_active == 5);

    // Verify consolidated edited file linked its file entity for graph recall
    wh::RecallQuery q;
    q.active_files = {"include/harness/memory.hpp"};
    auto hits = store.recall(q);
    CHECK(!hits.empty());
    CHECK(hits[0].entry.category == "code_change");
}

// ============================================================================
// 7. Standard Agent Tool Schemas & Tool Dispatch (memory_*)
// ============================================================================

void test_agent_memory_tools() {
    // Validate all 4 schemas are well-formed OpenAI/MCP JSON
    auto schemas = wh::memory_tool_schemas_json();
    CHECK(schemas.size() == 4);
    std::vector<std::string> expected_names = {
        "memory_recall", "memory_store", "memory_supersede", "memory_forget"
    };
    for (size_t i = 0; i < expected_names.size(); ++i) {
        CHECK(schemas[i].first == expected_names[i]);
        wh::Json parsed;
        CHECK(wh::Json::try_parse(schemas[i].second, parsed));
        CHECK(parsed.get("type").as_str() == "function");
        CHECK(parsed.get("function").get("name").as_str() == expected_names[i]);
        CHECK(parsed.get("function").get("parameters").get("type").as_str() == "object");
    }

    TempDir tmp("agent_tools");
    wh::SovereignMemoryStore store;
    CHECK(store.open((tmp.path / "ws").string(), (tmp.path / "global").string()));

    // 7a. memory_store
    wh::Json store_args = wh::Json::object();
    store_args["title"]    = "Default inference port";
    store_args["content"]  = "WarpGrid server listens on http://127.0.0.1:8080 by default.";
    store_args["scope"]    = "project";
    store_args["category"] = "architecture";
    store_args["pinned"]   = true;
    wh::Json tags = wh::Json::array();
    tags.push("warpgrid");
    tags.push("network");
    store_args["tags"] = std::move(tags);
    wh::Json ents = wh::Json::array();
    ents.push("include/harness/http_client.hpp");
    store_args["entities"] = std::move(ents);

    std::string store_resp_raw = store.execute_memory_tool("memory_store", store_args, "deepseek-v3.2", "abc1234");
    wh::Json store_resp;
    CHECK(wh::Json::try_parse(store_resp_raw, store_resp));
    CHECK(store_resp.get("ok").as_bool(false));
    CHECK(store_resp.get("created").as_bool(false));
    std::string mem_id = store_resp.get("id").as_str();
    CHECK(mem_id.rfind("mem_", 0) == 0);

    // 7b. memory_recall
    wh::Json recall_args = wh::Json::object();
    recall_args["query"] = "WarpGrid default inference port";
    recall_args["limit"] = 5;
    std::string recall_resp_raw = store.execute_memory_tool("memory_recall", recall_args, "gemini-3");
    wh::Json recall_resp;
    CHECK(wh::Json::try_parse(recall_resp_raw, recall_resp));
    CHECK(recall_resp.get("ok").as_bool(false));
    CHECK(recall_resp.get("count").as_int(0) == 1);
    CHECK(recall_resp.get("hits").as_arr()[0].get("id").as_str() == mem_id);
    CHECK(recall_resp.get("hits").as_arr()[0].get("source_model").as_str() == "deepseek-v3.2");

    // 7c. memory_supersede
    wh::Json sup_args = wh::Json::object();
    sup_args["old_id"]  = mem_id;
    sup_args["title"]   = "Updated inference port 8090";
    sup_args["content"] = "WarpGrid server moved to http://127.0.0.1:8090 to avoid collision.";
    sup_args["reason"]  = "Port 8080 conflicted with local proxy";
    std::string sup_resp_raw = store.execute_memory_tool("memory_supersede", sup_args, "claude-opus-4-6", "def5678");
    wh::Json sup_resp;
    CHECK(wh::Json::try_parse(sup_resp_raw, sup_resp));
    CHECK(sup_resp.get("ok").as_bool(false));
    std::string new_id = sup_resp.get("new_id").as_str();
    CHECK(!new_id.empty());
    CHECK(new_id != mem_id);

    // Recall default returns only new_id; recall historical returns both
    std::string recall_after_raw = store.execute_memory_tool("memory_recall", recall_args);
    wh::Json recall_after;
    CHECK(wh::Json::try_parse(recall_after_raw, recall_after));
    CHECK(recall_after.get("count").as_int(0) == 1);
    CHECK(recall_after.get("hits").as_arr()[0].get("id").as_str() == new_id);

    recall_args["include_historical"] = true;
    std::string recall_hist_raw = store.execute_memory_tool("memory_recall", recall_args);
    wh::Json recall_hist;
    CHECK(wh::Json::try_parse(recall_hist_raw, recall_hist));
    CHECK(recall_hist.get("count").as_int(0) == 2);

    // 7d. memory_forget
    wh::Json forget_args = wh::Json::object();
    forget_args["id"] = new_id;
    std::string forget_resp_raw = store.execute_memory_tool("memory_forget", forget_args);
    wh::Json forget_resp;
    CHECK(wh::Json::try_parse(forget_resp_raw, forget_resp));
    CHECK(forget_resp.get("ok").as_bool(false));
    CHECK(store.stats().project_active == 0);
    CHECK(store.stats().superseded_total == 2);

    // 7e. Unknown tool returns structured error JSON
    std::string unk_raw = store.execute_memory_tool("memory_nonexistent", wh::Json::object());
    wh::Json unk_resp;
    CHECK(wh::Json::try_parse(unk_raw, unk_resp));
    CHECK(!unk_resp.get("ok").as_bool(true));
    CHECK(!unk_resp.get("error").as_str().empty());
}

// ============================================================================
// 8. Thread-Safety Smoke Test (Concurrent Writes + Recalls)
// ============================================================================

void test_concurrent_thread_safety() {
    TempDir tmp("concurrency");
    wh::SovereignMemoryStore store;
    CHECK(store.open((tmp.path / "ws").string(), (tmp.path / "global").string()));

    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&store, t]() {
            for (int i = 0; i < 15; ++i) {
                wh::MemoryEntry e;
                e.scope    = wh::MemoryScope::Project;
                e.category = "thread_" + std::to_string(t);
                e.title    = "Concurrent entry t" + std::to_string(t) + "_i" + std::to_string(i);
                e.content  = "Thread-safe memory entry number " + std::to_string(i) + " from worker " + std::to_string(t);
                store.store(e);

                wh::RecallQuery q;
                q.text = "Concurrent entry worker";
                auto hits = store.recall(q);
                (void)hits;
            }
        });
    }
    for (auto& th : threads) th.join();

    auto st = store.stats();
    CHECK(st.project_active == 60);
    CHECK(store.list_entries(false).size() == 60);
}

} // namespace

int main() {
    test_dual_scope_persistence_and_markdown();
    test_bitemporal_supersede_and_forget();
    test_automatic_deduplication();
    test_bm25_entity_graph_and_latency();
    test_deterministic_stable_memory_block();
    test_consolidate_from_ledger();
    test_agent_memory_tools();
    test_concurrent_thread_safety();

    std::printf("test_v29_memory: %d/%d checks passed (%d failed)\n",
                g_tests_passed, g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
