#pragma once
// MAKO Harness v4 (Track F2A): Unified SQLite3 WAL Store
// Single database (.mako/mako.db) uniting:
//   - DAG Conversation Tree (Pi): turns with parent_id, fork_from, recursive CTE branch path & LCA
//   - Byte-Offset Pagination (Codex): O(page) streaming reads for 100K+ turn sessions
//   - FTS5 Cross-Session Full-Text Search (AGY): trigger-synced BM25 ranked snippets
//   - Goals Hard Budgets (Codex): atomic token / USD / wall-clock enforcement
//   - Handoffs Index: cross-session context handoff tracking

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct sqlite3;

namespace wh { struct UsageStats; }

namespace wh::storage {

struct CostTotals {
    double measured_usd = 0.0;
    double estimated_usd = 0.0;
    int64_t unknown_cost_tokens = 0; // prompt (includes cached) + completion
};

struct ModelCost : CostTotals {
    std::string provider_id;
    std::string model;
};

struct CostSummary : CostTotals {
    std::vector<ModelCost> per_model;
};


struct TurnRecord {
    std::string id;
    std::string session_id;
    std::string parent_id;    // empty for root turn (stored as SQL NULL)
    std::string role;
    std::string content;
    std::string tool_name;
    std::string artifact_id;
    int64_t     token_count = 0;
    int64_t     byte_offset = 0;
    int64_t     byte_len    = 0;
    int64_t     created_ms  = 0;
};

struct SessionPage {
    std::vector<TurnRecord> turns;
    int64_t                 next_byte_offset = 0;
    int64_t                 bytes_returned   = 0;
    bool                    has_more         = false;
};

struct SessionSummary {
    std::string session_id;
    std::string first_user_prompt;
    int64_t     started_ms = 0;
    int64_t     last_ms    = 0;
    int64_t     turn_count = 0;
};

struct FtsSearchHit {
    std::string turn_id;
    std::string session_id;
    std::string role;
    std::string snippet;
    double      rank       = 0.0; // BM25 score (more negative = better match)
    int64_t     created_ms = 0;
};

struct GoalRecord {
    std::string id;
    std::string session_id;
    std::string title;
    std::string status       = "active";
    int64_t     max_tokens   = 0;
    int64_t     used_tokens  = 0;
    double      max_usd      = 0.0;
    double      used_usd     = 0.0;
    int64_t     max_wall_sec = 0;
    int64_t     started_ms   = 0;
};

enum class GoalSpendOutcome { Ok, BudgetExceeded, DbError };

struct GoalSpendResult {
    bool    found           = false;
    bool    budget_exceeded = false;
    bool    tokens_exceeded = false;
    bool    usd_exceeded    = false;
    bool    wall_exceeded   = false;
    int64_t used_tokens     = 0;
    double  used_usd        = 0.0;
    int64_t elapsed_sec     = 0;
};

struct HandoffRecord {
    int64_t     id            = 0;
    std::string session_id;
    std::string file_path;
    std::string git_branch;
    std::string git_head;
    int64_t     tokens_before = 0;
    int64_t     tokens_after  = 0;
    int64_t     created_ms    = 0;
};

class MakoStore {
public:
    MakoStore() = default;
    ~MakoStore();

    MakoStore(const MakoStore&)            = delete;
    MakoStore& operator=(const MakoStore&) = delete;
    MakoStore(MakoStore&&)                 = delete;
    MakoStore& operator=(MakoStore&&)      = delete;

    // Open (or create) the SQLite WAL database and initialize schema + FTS5 triggers.
    bool open(const std::string& db_path, std::string* out_err = nullptr);
    void close();

    bool               is_open() const;
    const std::string& db_path() const { return db_path_; }
    std::string        journal_mode() const;

    // -------------------------------------------------------------------------
    // 1. DAG Conversation Tree (Pi)
    // -------------------------------------------------------------------------
    bool append_turn(const TurnRecord& turn,
                     TurnRecord*       out_saved = nullptr,
                     std::string*      out_err   = nullptr);

    std::optional<TurnRecord> get_turn(const std::string& turn_id) const;

    // Create a new branch starting from any ancestor turn_id.
    // Inherits session_id from the ancestor when new_session_id is empty.
    std::optional<TurnRecord> fork_from(const std::string& turn_id,
                                        const std::string& role           = "system",
                                        const std::string& content        = "[branch fork]",
                                        const std::string& new_session_id = "",
                                        const std::string& new_turn_id    = "",
                                        std::string*       out_err        = nullptr);

    // Recursive CTE walking parent_id from leaf_id back to root; returned in root -> leaf order.
    std::vector<TurnRecord> get_branch_path(const std::string& leaf_id) const;

    // Lowest Common Ancestor of two turn IDs in the conversation DAG.
    std::optional<std::string> find_lca(const std::string& id_a,
                                        const std::string& id_b) const;

    // -------------------------------------------------------------------------
    // 2. Byte-Offset Pagination (Codex)
    // -------------------------------------------------------------------------
    // Streams turns starting at byte_offset >= after_byte_offset up to max_bytes.
    // Always returns at least 1 turn if any remain so pagination never stalls.
    SessionPage read_session_page(const std::string& session_id,
                                  int64_t            after_byte_offset,
                                  int64_t            max_bytes) const;

    // Read-only session listing ordered by last_ms DESC (excludes internal __mako_meta__ sessions).
    std::vector<SessionSummary> list_sessions(int limit = 100, int offset = 0) const;

    // Read-only session turn list ordered by byte_offset ASC, rowid ASC.
    std::vector<TurnRecord> read_session_turns(const std::string& session_id,
                                               int                limit  = 1000,
                                               int                offset = 0) const;

    // Read-only newest N turns of a session, returned in chronological order (byte_offset ASC, rowid ASC).
    std::vector<TurnRecord> read_recent_session_turns(const std::string& session_id,
                                                      int                limit = 500) const;

    // -------------------------------------------------------------------------
    // 3. FTS5 Cross-Session Full-Text Search (AGY)
    // -------------------------------------------------------------------------
    std::vector<FtsSearchHit> search_fts(const std::string& query, int limit = 20) const;

    // -------------------------------------------------------------------------
    // 4. Goals Hard Budgets (Codex)
    // -------------------------------------------------------------------------
    bool create_goal(const GoalRecord& goal, std::string* out_err = nullptr);
    std::optional<GoalRecord> get_goal(const std::string& goal_id) const;
    bool update_goal_status(const std::string& goal_id, const std::string& status);

    // Atomically check and commit. On rejection the result reports attempted totals,
    // while stored spend remains unchanged and status becomes budget_exceeded.
    [[nodiscard]] GoalSpendOutcome record_goal_spend(const std::string& goal_id,
                           int64_t            delta_tokens,
                           double             delta_usd,
                           GoalSpendResult*   out_result      = nullptr,
                           int64_t            now_ms_override = 0);

    // -------------------------------------------------------------------------
    // 5. Handoffs Index
    // -------------------------------------------------------------------------
    bool record_handoff(const HandoffRecord& handoff,
                        int64_t*             out_id  = nullptr,
                        std::string*         out_err = nullptr);

    std::vector<HandoffRecord>   list_handoffs(const std::string& session_id, int limit = 20) const;
    std::optional<HandoffRecord> latest_handoff(const std::string& session_id = "") const;

    // One record per request so mixed provenance in a multi-round turn is preserved.
    bool record_turn_cost(const std::string& session_id, const std::string& provider_id,
                          const std::string& model, const UsageStats& usage, bool local = false,
                          std::optional<double>* priced_usd = nullptr);
    CostSummary summarize_costs(const std::string& session_id = "", std::string* out_err = nullptr) const;

    static int64_t now_ms();

private:
    bool exec_sql_locked(const char* sql, std::string* out_err = nullptr);
    bool init_schema_locked(std::string* out_err);
    std::string generate_turn_id_locked();

    mutable std::mutex mu_;
    sqlite3*           db_      = nullptr;
    std::string        db_path_;
    uint64_t           id_seq_  = 0;
};

} // namespace wh::storage
