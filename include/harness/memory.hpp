#pragma once
// v2.9 Sovereign 4-Layer Memory Engine for cg-har (warp-harness).
// Shared across all models (Claude, Codex, Gemini, DeepSeek, local SLMs),
// human-readable & auditable, Markdown-first + append-only JSONL WAL,
// bi-temporal (Zep/Graphiti-inspired), KV-cache-friendly (CacheGuardian-safe),
// and agent-editable (Letta/MemGPT + Mem0-inspired).
//
// Pure C++20, ZERO external dependencies (stdlib + existing harness headers).

#include "http_client.hpp"
#include "json.hpp"
#include "ledger.hpp"
#include "platform.hpp"
#include "sha256.hpp"
#include "types.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wh {

// ============================================================================
// 1. Data Model (MemoryScope, MemoryLayer, MemoryEntry, EmbeddingConfig)
// ============================================================================

enum class MemoryScope : uint8_t {
    Global  = 0, // ~/.mako/memory/ — user preferences, hardware facts, global rules
    Project = 1  // <workspace>/.mako/memory/ — ADRs, bug root causes, invariants, recipes
};

inline const char* memory_scope_name(MemoryScope s) {
    switch (s) {
        case MemoryScope::Global:  return "global";
        case MemoryScope::Project: return "project";
    }
    return "project";
}

MemoryScope parse_memory_scope(const std::string& s);

enum class MemoryLayer : uint8_t {
    Semantic   = 0, // Durable facts, architecture, preferences, decisions
    Episodic   = 1, // Time-bound events, bug root causes, notable changes
    Procedural = 2  // Build/test recipes, workflows, repeatable runbooks
};

inline const char* memory_layer_name(MemoryLayer l) {
    switch (l) {
        case MemoryLayer::Semantic:   return "semantic";
        case MemoryLayer::Episodic:   return "episodic";
        case MemoryLayer::Procedural: return "procedural";
    }
    return "semantic";
}

MemoryLayer parse_memory_layer(const std::string& s);

struct MemoryEntry {
    std::string              id;
    MemoryScope              scope = MemoryScope::Project;
    MemoryLayer              layer = MemoryLayer::Semantic;
    std::string              category;
    std::string              title;
    std::string              content;
    std::vector<std::string> tags;
    std::vector<std::string> entities;
    bool                     pinned     = false;
    double                   confidence = 0.9;

    // Bi-temporal fields (Zep/Graphiti-inspired)
    int64_t                  created_at_ms    = 0;
    int64_t                  valid_from_ms    = 0;
    int64_t                  valid_until_ms   = 0; // 0 = currently valid/active
    std::string              superseded_by;
    std::string              source_model;
    std::string              source_commit;
    uint32_t                 access_count     = 0;
    int64_t                  last_accessed_ms = 0;

    bool is_active() const {
        return valid_until_ms == 0 && superseded_by.empty();
    }
};

struct RecallQuery {
    std::string              text;
    std::vector<std::string> active_files;
    std::string              category_filter;
    bool                     include_global     = true;
    bool                     include_project    = true;
    bool                     include_historical = false;
    size_t                   limit              = 8;
};

struct RecallHit {
    MemoryEntry entry;
    double      score = 0.0;
    std::string match_reason;
};

struct EmbeddingConfig {
    bool        enabled    = false;
    std::string endpoint; // e.g. "http://127.0.0.1:11434/v1/embeddings"
    std::string model;    // e.g. "nomic-embed-text"
    std::string api_key;
    int         timeout_ms = 3000;
};

struct MemoryStats {
    size_t global_active    = 0;
    size_t project_active   = 0;
    size_t superseded_total = 0;
    size_t pinned_total     = 0;
};

double cosine_similarity(const std::vector<float>& a, const std::vector<float>& b);
double cosine_similarity(const std::vector<double>& a, const std::vector<double>& b);

namespace memory_detail {

struct IndexedDoc {
    std::unordered_map<std::string, double> weighted_tf;
    std::unordered_set<std::string>         dedup_tokens;
    std::unordered_set<std::string>         entity_keys;
    double                                  weighted_len = 0.0;
};

} // namespace memory_detail

std::vector<std::pair<std::string, std::string>> memory_tool_schemas_json();

class SovereignMemoryStore {
public:
    using EmbedFn = std::function<std::vector<float>(const std::string&)>;

    SovereignMemoryStore() = default;

    bool open(const std::string& workspace_dir, const std::string& global_dir_override = "");

    bool is_open() const;
    std::string global_dir() const;
    std::string project_dir() const;
    uint32_t corrupt_lines_ignored() const;

    void set_embedding_config(const EmbeddingConfig& cfg);
    EmbeddingConfig embedding_config() const;
    void set_embed_fn(EmbedFn fn);
    bool set_entry_embedding(const std::string& id, std::vector<float> vec);

    std::string store(MemoryEntry entry, bool* created_new_out = nullptr);
    bool supersede(const std::string& old_id, MemoryEntry replacement, std::string* new_id_out = nullptr);
    bool forget(const std::string& id);
    bool set_pinned(const std::string& id, bool pinned);
    bool get_entry(const std::string& id, MemoryEntry& out) const;

    std::vector<RecallHit> recall(const RecallQuery& q) const;

    std::string build_stable_memory_block(size_t max_chars = 3500) const;
    std::string build_dynamic_recall_block(const RecallQuery& q, size_t max_chars = 2500) const;

    size_t consolidate_from_ledger(const GroundTruthLedger& ledger,
                                   const std::string& source_model = "consolidation");

    MemoryStats stats() const;
    std::vector<MemoryEntry> list_entries(bool include_historical = false) const;

    static std::vector<std::pair<std::string, std::string>> tool_schemas_json() {
        return memory_tool_schemas_json();
    }

    std::string execute_memory_tool(const std::string& tool_name,
                                    const Json& args,
                                    const std::string& source_model = "agent",
                                    const std::string& source_commit = "");

private:
    static constexpr double kBm25K1           = 1.5;
    static constexpr double kBm25B            = 0.75;
    static constexpr double kDedupJaccardMin  = 0.85;

    mutable std::mutex mu_;
    bool                  is_open_ = false;
    std::string           workspace_dir_;
    std::filesystem::path global_dir_;
    std::filesystem::path project_dir_;

    mutable std::unordered_map<std::string, MemoryEntry> entries_;
    std::unordered_map<std::string, memory_detail::IndexedDoc> index_;
    std::unordered_map<std::string, std::vector<float>> embeddings_;
    EmbeddingConfig       embedding_cfg_;
    EmbedFn               embed_fn_;
    uint32_t              corrupt_lines_ignored_ = 0;
    std::atomic<uint64_t> id_seq_{0};

    std::filesystem::path dir_for(MemoryScope s) const {
        return (s == MemoryScope::Global) ? global_dir_ : project_dir_;
    }

    std::filesystem::path wal_path_for(MemoryScope s) const {
        return dir_for(s) / "memories.jsonl";
    }

    std::filesystem::path markdown_path_for(MemoryScope s) const {
        return dir_for(s) / "MEMORY.md";
    }

    static std::vector<float> compute_embedding_unlocked(const EmbeddingConfig& cfg,
                                                         const EmbedFn& fn,
                                                         const std::string& text);
    static void normalize_entry_fields(MemoryEntry& e, int64_t now);
    std::string generate_unique_id_locked(const MemoryEntry& e, int64_t now);
    std::string find_duplicate_locked(const MemoryEntry& cand,
                                      const memory_detail::IndexedDoc& cand_doc) const;
    std::string store_locked(MemoryEntry entry, bool* created_new_out, bool regen_markdown);
    void replay_wal_locked(const std::filesystem::path& wal_file, MemoryScope scope_hint);
    bool ingest_markdown_locked(const std::filesystem::path& md_file, MemoryScope scope);
    void regenerate_markdown_locked(MemoryScope scope) const;
    std::vector<RecallHit> recall_locked(const RecallQuery& q,
                                         const std::vector<float>& query_vec) const;
};

} // namespace wh
