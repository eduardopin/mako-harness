#include "storage/mako_store.hpp"
#include "harness/cockpit.hpp"

#include <cmath>
#include <string_view>

#include "../../third_party/sqlite/sqlite3.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace wh::storage {

namespace {

struct StmtGuard {
    sqlite3_stmt* stmt = nullptr;
    ~StmtGuard() {
        if (stmt) {
            sqlite3_finalize(stmt);
        }
    }
    StmtGuard(const StmtGuard&)            = delete;
    StmtGuard& operator=(const StmtGuard&) = delete;
    StmtGuard()                            = default;
};

std::string col_text(sqlite3_stmt* stmt, int col) {
    const unsigned char* p = sqlite3_column_text(stmt, col);
    if (!p) return {};
    const int n = sqlite3_column_bytes(stmt, col);
    return std::string(reinterpret_cast<const char*>(p), static_cast<size_t>(n));
}

TurnRecord read_turn_row(sqlite3_stmt* stmt) {
    TurnRecord t;
    t.id          = col_text(stmt, 0);
    t.session_id  = col_text(stmt, 1);
    t.parent_id   = col_text(stmt, 2);
    t.role        = col_text(stmt, 3);
    t.content     = col_text(stmt, 4);
    t.tool_name   = col_text(stmt, 5);
    t.artifact_id = col_text(stmt, 6);
    t.token_count = sqlite3_column_int64(stmt, 7);
    t.byte_offset = sqlite3_column_int64(stmt, 8);
    t.byte_len    = sqlite3_column_int64(stmt, 9);
    t.created_ms  = sqlite3_column_int64(stmt, 10);
    return t;
}

std::string quote_fts_literal(const std::string& raw) {
    std::string out = "\"";
    out.reserve(raw.size() + 2);
    for (char c : raw) {
        if (c == '"') {
            out += "\"\"";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

constexpr const char* kSchemaSql = R"SQL(
CREATE TABLE IF NOT EXISTS turns (
    id          TEXT PRIMARY KEY,
    session_id  TEXT NOT NULL,
    parent_id   TEXT,
    role        TEXT NOT NULL,
    content     TEXT NOT NULL,
    tool_name   TEXT NOT NULL DEFAULT '',
    artifact_id TEXT NOT NULL DEFAULT '',
    token_count INTEGER NOT NULL DEFAULT 0,
    byte_offset INTEGER NOT NULL,
    byte_len    INTEGER NOT NULL,
    created_ms  INTEGER NOT NULL,
    FOREIGN KEY (parent_id) REFERENCES turns(id) ON DELETE SET NULL
);

CREATE INDEX IF NOT EXISTS idx_turns_session_offset
    ON turns(session_id, byte_offset);

CREATE INDEX IF NOT EXISTS idx_turns_parent
    ON turns(parent_id);

CREATE VIRTUAL TABLE IF NOT EXISTS turns_fts USING fts5(
    content,
    session_id UNINDEXED,
    turn_id UNINDEXED
);

CREATE TRIGGER IF NOT EXISTS turns_fts_ai AFTER INSERT ON turns BEGIN
    INSERT INTO turns_fts(rowid, content, session_id, turn_id)
    VALUES (new.rowid, new.content, new.session_id, new.id);
END;

CREATE TRIGGER IF NOT EXISTS turns_fts_ad AFTER DELETE ON turns BEGIN
    DELETE FROM turns_fts WHERE rowid = old.rowid;
END;

CREATE TRIGGER IF NOT EXISTS turns_fts_au AFTER UPDATE OF content, session_id, id ON turns BEGIN
    DELETE FROM turns_fts WHERE rowid = old.rowid;
    INSERT INTO turns_fts(rowid, content, session_id, turn_id)
    VALUES (new.rowid, new.content, new.session_id, new.id);
END;

CREATE TABLE IF NOT EXISTS turn_costs (
    id INTEGER PRIMARY KEY,
    session_id TEXT NOT NULL,
    provider_id TEXT NOT NULL,
    model TEXT NOT NULL,
    prompt_tokens INTEGER NOT NULL CHECK(prompt_tokens >= 0),
    cached_tokens INTEGER NOT NULL CHECK(cached_tokens BETWEEN 0 AND prompt_tokens),
    completion_tokens INTEGER NOT NULL CHECK(completion_tokens >= 0),
    cost_usd REAL NOT NULL CHECK(cost_usd >= 0),
    cost_kind TEXT NOT NULL CHECK(cost_kind IN ('measured','estimated','unknown')),
    created_ms INTEGER NOT NULL,
    CHECK(cost_kind <> 'unknown' OR cost_usd = 0),
    CHECK(cost_kind <> 'estimated' OR cost_usd > 0)
);
CREATE INDEX IF NOT EXISTS idx_turn_costs_session ON turn_costs(session_id);

CREATE TABLE IF NOT EXISTS goals (
    id           TEXT PRIMARY KEY,
    session_id   TEXT NOT NULL,
    title        TEXT NOT NULL,
    status       TEXT NOT NULL DEFAULT 'active',
    max_tokens   INTEGER NOT NULL DEFAULT 0,
    used_tokens  INTEGER NOT NULL DEFAULT 0,
    max_usd      REAL NOT NULL DEFAULT 0.0,
    used_usd     REAL NOT NULL DEFAULT 0.0,
    max_wall_sec INTEGER NOT NULL DEFAULT 0,
    started_ms   INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_goals_session
    ON goals(session_id, status);

CREATE TABLE IF NOT EXISTS handoffs (
    id            INTEGER PRIMARY KEY AUTOINCREMENT,
    session_id    TEXT NOT NULL,
    file_path     TEXT NOT NULL,
    git_branch    TEXT NOT NULL DEFAULT '',
    git_head      TEXT NOT NULL DEFAULT '',
    tokens_before INTEGER NOT NULL DEFAULT 0,
    tokens_after  INTEGER NOT NULL DEFAULT 0,
    created_ms    INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_handoffs_session
    ON handoffs(session_id, created_ms DESC);
)SQL";

} // namespace

bool MakoStore::record_turn_cost(const std::string& session_id, const std::string& provider_id,
                                 const std::string& model, const UsageStats& u, bool local,
                                 std::optional<double>* priced_usd) {
    if (priced_usd) priced_usd->reset();
    if (session_id.empty()) return false;
    const uint32_t cached = std::min(u.cached_tokens, u.prompt_tokens);
    double usd = 0.0;
    const char* kind = "unknown";
    if (u.billed_usd) {
        if (!std::isfinite(*u.billed_usd) || *u.billed_usd < 0) return false;
        usd = *u.billed_usd;
        kind = "measured";
    } else if (u.measured && !local && provider_id != "local" && provider_id != "mock" &&
               provider_id != "warpgrid" && provider_id != "ollama") {
        // Never use the cockpit's generic fallback for an unpriced model.
        usd = CockpitEngine::estimate_turn_cost_usd(model, u.prompt_tokens, cached,
                                                   u.completion_tokens, 0, 0, true);
        if (usd > 0) kind = "estimated";
    }

    std::lock_guard<std::mutex> lock(mu_);
    StmtGuard s;
    const char* sql = "INSERT INTO turn_costs(session_id,provider_id,model,prompt_tokens,cached_tokens,"
                      "completion_tokens,cost_usd,cost_kind,created_ms) VALUES(?,?,?,?,?,?,?,?,?)";
    if (!db_ || sqlite3_prepare_v2(db_, sql, -1, &s.stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(s.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s.stmt, 2, provider_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s.stmt, 3, model.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(s.stmt, 4, u.prompt_tokens);
    sqlite3_bind_int64(s.stmt, 5, cached);
    sqlite3_bind_int64(s.stmt, 6, u.completion_tokens);
    sqlite3_bind_double(s.stmt, 7, usd);
    sqlite3_bind_text(s.stmt, 8, kind, -1, SQLITE_STATIC);
    sqlite3_bind_int64(s.stmt, 9, now_ms());
    if (sqlite3_step(s.stmt) != SQLITE_DONE) return false;
    if (priced_usd && std::string_view(kind) != "unknown") *priced_usd = usd;
    return true;
}

CostSummary MakoStore::summarize_costs(const std::string& session_id, std::string* out_err) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (out_err) out_err->clear();
    CostSummary summary;
    StmtGuard s;
    std::string sql = R"SQL(
        SELECT provider_id, model,
               SUM(CASE WHEN cost_kind='measured' THEN cost_usd ELSE 0 END),
               SUM(CASE WHEN cost_kind='estimated' THEN cost_usd ELSE 0 END),
               SUM(CASE WHEN cost_kind='unknown' THEN prompt_tokens + completion_tokens ELSE 0 END)
        FROM turn_costs
    )SQL";
    if (!session_id.empty()) sql += " WHERE session_id=?";
    sql += " GROUP BY provider_id, model ORDER BY provider_id, model";
    if (!db_ || sqlite3_prepare_v2(db_, sql.c_str(), -1, &s.stmt, nullptr) != SQLITE_OK) {
        if (out_err) *out_err = db_ ? sqlite3_errmsg(db_) : "Store is closed";
        return {};
    }
    if (!session_id.empty()) sqlite3_bind_text(s.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc;
    while ((rc = sqlite3_step(s.stmt)) == SQLITE_ROW) {
        auto& row = summary.per_model.emplace_back();
        row.provider_id = col_text(s.stmt, 0);
        row.model = col_text(s.stmt, 1);
        row.measured_usd = sqlite3_column_double(s.stmt, 2);
        row.estimated_usd = sqlite3_column_double(s.stmt, 3);
        row.unknown_cost_tokens = sqlite3_column_int64(s.stmt, 4);
        summary.measured_usd += row.measured_usd;
        summary.estimated_usd += row.estimated_usd;
        summary.unknown_cost_tokens += row.unknown_cost_tokens;
    }
    if (rc != SQLITE_DONE) {
        if (out_err) *out_err = sqlite3_errmsg(db_);
        return {};
    }
    return summary;
}

MakoStore::~MakoStore() {
    close();
}

int64_t MakoStore::now_ms() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

bool MakoStore::open(const std::string& db_path, std::string* out_err) {
    std::lock_guard<std::mutex> lock(mu_);
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }

    if (db_path != ":memory:" && !db_path.empty()) {
        std::error_code ec;
        const std::filesystem::path p(db_path);
        const std::filesystem::path parent = p.parent_path();
        if (!parent.empty()) {
#if !defined(_WIN32)
            struct stat pst{};
            if (::lstat(parent.c_str(), &pst) == 0) {
                if (S_ISLNK(pst.st_mode) || !S_ISDIR(pst.st_mode)) {
                    if (out_err) {
                        *out_err = "refusing symlink or non-directory db parent: " + parent.string();
                    }
                    return false;
                }
            } else if (errno == ENOENT) {
                std::filesystem::create_directories(parent, ec);
                if (ec) {
                    if (out_err) *out_err = "failed to create db parent dir: " + ec.message();
                    return false;
                }
            } else {
                if (out_err) {
                    *out_err = "lstat failed on db parent '" + parent.string() + "': " + std::strerror(errno);
                }
                return false;
            }
            const int dfd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (dfd < 0) {
                if (out_err) {
                    *out_err = "failed to open db parent dir without following symlinks '" +
                               parent.string() + "': " + std::strerror(errno);
                }
                return false;
            }
            struct stat dfst{};
            const bool dir_ok = (::fstat(dfd, &dfst) == 0 && S_ISDIR(dfst.st_mode) && dfst.st_uid == ::geteuid());
            ::close(dfd);
            if (!dir_ok) {
                if (out_err) {
                    *out_err = "db parent dir failed ownership/directory verification: " + parent.string();
                }
                return false;
            }
#else
            std::filesystem::create_directories(parent, ec);
            if (ec) {
                if (out_err) *out_err = "failed to create db parent dir: " + ec.message();
                return false;
            }
#endif
        }
#if !defined(_WIN32)
        // Codex H10 addendum: Reject symlink (including dangling symlink) or non-regular DB/-wal/-shm
        // BEFORE calling sqlite3_open_v2!
        const std::string sidecars[] = {db_path, db_path + "-wal", db_path + "-shm"};
        for (const auto& sp : sidecars) {
            struct stat st{};
            if (::lstat(sp.c_str(), &st) == 0) {
                if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
                    if (out_err) *out_err = "refusing symlink or non-regular SQLite file: " + sp;
                    return false;
                }
            } else if (errno != ENOENT) {
                if (out_err) {
                    *out_err = "lstat failed on SQLite file '" + sp + "': " + std::strerror(errno);
                }
                return false;
            }
        }
        // H4: Pre-create DB file with strict 0600 permissions before sqlite3_open_v2 so it is never world-readable.
        struct stat main_st{};
        if (::lstat(db_path.c_str(), &main_st) != 0 && errno == ENOENT) {
            int pfd = ::open(db_path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (pfd < 0) {
                if (out_err) {
                    *out_err = "failed to create SQLite DB file '" + db_path + "': " + std::strerror(errno);
                }
                return false;
            }
            ::close(pfd);
        }
#endif
    }

    const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
    const int rc    = sqlite3_open_v2(db_path.c_str(), &db_, flags, nullptr);
    if (rc != SQLITE_OK || !db_) {
        if (out_err) {
            *out_err = db_ ? sqlite3_errmsg(db_) : "sqlite3_open_v2 failed";
        }
        if (db_) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
        return false;
    }

    db_path_ = db_path;

    // Required WAL + durability + FK + busy timeout pragmas
    static constexpr const char* kPragmas =
        "PRAGMA journal_mode=WAL;"
        "PRAGMA synchronous=NORMAL;"
        "PRAGMA foreign_keys=ON;"
        "PRAGMA busy_timeout=5000;";

    if (!exec_sql_locked(kPragmas, out_err)) {
        sqlite3_close(db_);
        db_ = nullptr;
        return false;
    }

    if (!init_schema_locked(out_err)) {
        sqlite3_close(db_);
        db_ = nullptr;
        return false;
    }

#if !defined(_WIN32)
    // H4: Enforce 0600 on SQLite DB and -wal/-shm companion files.
    if (db_path != ":memory:" && !db_path.empty()) {
        auto enforce_0600 = [](const std::string& path) {
            struct stat st{};
            if (::lstat(path.c_str(), &st) == 0 && !S_ISLNK(st.st_mode)) {
                (void)::chmod(path.c_str(), 0600);
            }
        };
        enforce_0600(db_path);
        enforce_0600(db_path + "-wal");
        enforce_0600(db_path + "-shm");
    }
#endif

    return true;
}

void MakoStore::close() {
    std::lock_guard<std::mutex> lock(mu_);
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
    db_path_.clear();
}

bool MakoStore::is_open() const {
    std::lock_guard<std::mutex> lock(mu_);
    return db_ != nullptr;
}

std::string MakoStore::journal_mode() const {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) return {};
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, "PRAGMA journal_mode;", -1, &g.stmt, nullptr) != SQLITE_OK) {
        return {};
    }
    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        return col_text(g.stmt, 0);
    }
    return {};
}

bool MakoStore::exec_sql_locked(const char* sql, std::string* out_err) {
    char* errmsg = nullptr;
    const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &errmsg);
    if (rc != SQLITE_OK) {
        if (out_err) {
            *out_err = errmsg ? std::string(errmsg) : std::string(sqlite3_errmsg(db_));
        }
        if (errmsg) sqlite3_free(errmsg);
        return false;
    }
    return true;
}

bool MakoStore::init_schema_locked(std::string* out_err) {
    return exec_sql_locked(kSchemaSql, out_err);
}

std::string MakoStore::generate_turn_id_locked() {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "turn_%lld_%llu",
                  static_cast<long long>(now_ms()),
                  static_cast<unsigned long long>(++id_seq_));
    return std::string(buf);
}

bool MakoStore::append_turn(const TurnRecord& turn,
                            TurnRecord*       out_saved,
                            std::string*      out_err) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) {
        if (out_err) *out_err = "store not open";
        return false;
    }

    TurnRecord saved = turn;
    if (saved.id.empty()) {
        saved.id = generate_turn_id_locked();
    }
    if (saved.created_ms <= 0) {
        saved.created_ms = now_ms();
    }
    if (saved.byte_len <= 0) {
        saved.byte_len = static_cast<int64_t>(saved.content.size());
    }

    if (!exec_sql_locked("BEGIN IMMEDIATE;", out_err)) {
        return false;
    }

    // Compute exact monotonic byte_offset within session_id
    {
        StmtGuard q;
        static constexpr const char* kMaxOffsetSql =
            "SELECT COALESCE(MAX(byte_offset + CASE WHEN byte_len > 0 THEN byte_len ELSE 1 END), 0) "
            "FROM turns WHERE session_id = ?1;";
        if (sqlite3_prepare_v2(db_, kMaxOffsetSql, -1, &q.stmt, nullptr) != SQLITE_OK) {
            if (out_err) *out_err = sqlite3_errmsg(db_);
            exec_sql_locked("ROLLBACK;");
            return false;
        }
        sqlite3_bind_text(q.stmt, 1, saved.session_id.data(),
                          static_cast<int>(saved.session_id.size()), SQLITE_TRANSIENT);
        if (sqlite3_step(q.stmt) == SQLITE_ROW) {
            saved.byte_offset = sqlite3_column_int64(q.stmt, 0);
        }
    }

    {
        StmtGuard ins;
        static constexpr const char* kInsertSql =
            "INSERT INTO turns("
            "  id, session_id, parent_id, role, content, tool_name, artifact_id,"
            "  token_count, byte_offset, byte_len, created_ms"
            ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11);";
        if (sqlite3_prepare_v2(db_, kInsertSql, -1, &ins.stmt, nullptr) != SQLITE_OK) {
            if (out_err) *out_err = sqlite3_errmsg(db_);
            exec_sql_locked("ROLLBACK;");
            return false;
        }

        sqlite3_bind_text(ins.stmt, 1, saved.id.data(),
                          static_cast<int>(saved.id.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(ins.stmt, 2, saved.session_id.data(),
                          static_cast<int>(saved.session_id.size()), SQLITE_TRANSIENT);
        if (saved.parent_id.empty()) {
            sqlite3_bind_null(ins.stmt, 3);
        } else {
            sqlite3_bind_text(ins.stmt, 3, saved.parent_id.data(),
                              static_cast<int>(saved.parent_id.size()), SQLITE_TRANSIENT);
        }
        sqlite3_bind_text(ins.stmt, 4, saved.role.data(),
                          static_cast<int>(saved.role.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(ins.stmt, 5, saved.content.data(),
                          static_cast<int>(saved.content.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(ins.stmt, 6, saved.tool_name.data(),
                          static_cast<int>(saved.tool_name.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(ins.stmt, 7, saved.artifact_id.data(),
                          static_cast<int>(saved.artifact_id.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(ins.stmt, 8, saved.token_count);
        sqlite3_bind_int64(ins.stmt, 9, saved.byte_offset);
        sqlite3_bind_int64(ins.stmt, 10, saved.byte_len);
        sqlite3_bind_int64(ins.stmt, 11, saved.created_ms);

        if (sqlite3_step(ins.stmt) != SQLITE_DONE) {
            if (out_err) *out_err = sqlite3_errmsg(db_);
            exec_sql_locked("ROLLBACK;");
            return false;
        }
    }

    if (!exec_sql_locked("COMMIT;", out_err)) {
        exec_sql_locked("ROLLBACK;");
        return false;
    }

    if (out_saved) *out_saved = std::move(saved);
    return true;
}

std::optional<TurnRecord> MakoStore::get_turn(const std::string& turn_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_ || turn_id.empty()) return std::nullopt;

    StmtGuard g;
    static constexpr const char* kSql =
        "SELECT id, session_id, parent_id, role, content, tool_name, artifact_id,"
        "       token_count, byte_offset, byte_len, created_ms "
        "FROM turns WHERE id = ?1;";
    if (sqlite3_prepare_v2(db_, kSql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(g.stmt, 1, turn_id.data(),
                      static_cast<int>(turn_id.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        return read_turn_row(g.stmt);
    }
    return std::nullopt;
}

std::optional<TurnRecord> MakoStore::fork_from(const std::string& turn_id,
                                               const std::string& role,
                                               const std::string& content,
                                               const std::string& new_session_id,
                                               const std::string& new_turn_id,
                                               std::string*       out_err) {
    auto ancestor = get_turn(turn_id);
    if (!ancestor.has_value()) {
        if (out_err) *out_err = "fork_from: ancestor turn not found: " + turn_id;
        return std::nullopt;
    }

    TurnRecord branch_turn;
    branch_turn.id         = new_turn_id;
    branch_turn.session_id = new_session_id.empty() ? ancestor->session_id : new_session_id;
    branch_turn.parent_id  = ancestor->id;
    branch_turn.role       = role.empty() ? "system" : role;
    branch_turn.content    = content;
    branch_turn.created_ms = now_ms();

    TurnRecord saved;
    if (!append_turn(branch_turn, &saved, out_err)) {
        return std::nullopt;
    }
    return saved;
}

std::vector<TurnRecord> MakoStore::get_branch_path(const std::string& leaf_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<TurnRecord> path;
    if (!db_ || leaf_id.empty()) return path;

    StmtGuard g;
    static constexpr const char* kSql = R"SQL(
WITH RECURSIVE lineage(id, session_id, parent_id, role, content, tool_name, artifact_id,
                       token_count, byte_offset, byte_len, created_ms, depth) AS (
    SELECT id, session_id, parent_id, role, content, tool_name, artifact_id,
           token_count, byte_offset, byte_len, created_ms, 0
    FROM turns
    WHERE id = ?1
    UNION ALL
    SELECT t.id, t.session_id, t.parent_id, t.role, t.content, t.tool_name, t.artifact_id,
           t.token_count, t.byte_offset, t.byte_len, t.created_ms, l.depth + 1
    FROM turns t
    JOIN lineage l ON t.id = l.parent_id
    WHERE l.depth < 100000
)
SELECT id, session_id, parent_id, role, content, tool_name, artifact_id,
       token_count, byte_offset, byte_len, created_ms
FROM lineage
ORDER BY depth DESC;
)SQL";

    if (sqlite3_prepare_v2(db_, kSql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return path;
    }
    sqlite3_bind_text(g.stmt, 1, leaf_id.data(),
                      static_cast<int>(leaf_id.size()), SQLITE_TRANSIENT);
    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        path.push_back(read_turn_row(g.stmt));
    }
    return path;
}

std::optional<std::string> MakoStore::find_lca(const std::string& id_a,
                                               const std::string& id_b) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_ || id_a.empty() || id_b.empty()) return std::nullopt;

    StmtGuard g;
    static constexpr const char* kSql = R"SQL(
WITH RECURSIVE
  anc_a(id, parent_id, depth) AS (
    SELECT id, parent_id, 0 FROM turns WHERE id = ?1
    UNION ALL
    SELECT t.id, t.parent_id, a.depth + 1
    FROM turns t
    JOIN anc_a a ON t.id = a.parent_id
    WHERE a.depth < 100000
  ),
  anc_b(id, parent_id, depth) AS (
    SELECT id, parent_id, 0 FROM turns WHERE id = ?2
    UNION ALL
    SELECT t.id, t.parent_id, b.depth + 1
    FROM turns t
    JOIN anc_b b ON t.id = b.parent_id
    WHERE b.depth < 100000
  )
SELECT anc_a.id
FROM anc_a
JOIN anc_b ON anc_a.id = anc_b.id
ORDER BY anc_a.depth ASC, anc_b.depth ASC
LIMIT 1;
)SQL";

    if (sqlite3_prepare_v2(db_, kSql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(g.stmt, 1, id_a.data(), static_cast<int>(id_a.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 2, id_b.data(), static_cast<int>(id_b.size()), SQLITE_TRANSIENT);

    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        return col_text(g.stmt, 0);
    }
    return std::nullopt;
}

SessionPage MakoStore::read_session_page(const std::string& session_id,
                                         int64_t            after_byte_offset,
                                         int64_t            max_bytes) const {
    std::lock_guard<std::mutex> lock(mu_);
    SessionPage page;
    page.next_byte_offset = std::max<int64_t>(0, after_byte_offset);
    if (!db_ || session_id.empty()) return page;
    if (max_bytes <= 0) max_bytes = 65536;

    StmtGuard g;
    static constexpr const char* kSql =
        "SELECT id, session_id, parent_id, role, content, tool_name, artifact_id,"
        "       token_count, byte_offset, byte_len, created_ms "
        "FROM turns "
        "WHERE session_id = ?1 AND byte_offset >= ?2 "
        "ORDER BY byte_offset ASC, rowid ASC;";

    if (sqlite3_prepare_v2(db_, kSql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return page;
    }
    sqlite3_bind_text(g.stmt, 1, session_id.data(),
                      static_cast<int>(session_id.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(g.stmt, 2, std::max<int64_t>(0, after_byte_offset));

    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        const int64_t row_len = sqlite3_column_int64(g.stmt, 9);
        const int64_t cost    = row_len > 0 ? row_len : 1;

        if (!page.turns.empty() && page.bytes_returned + cost > max_bytes) {
            page.has_more = true;
            break;
        }

        TurnRecord row = read_turn_row(g.stmt);
        page.bytes_returned += cost;
        page.next_byte_offset = row.byte_offset + cost;
        page.turns.push_back(std::move(row));
    }

    return page;
}

std::vector<SessionSummary> MakoStore::list_sessions(int limit, int offset) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<SessionSummary> out;
    if (!db_) return out;
    if (limit <= 0) limit = 100;
    if (offset < 0) offset = 0;

    StmtGuard g;
    static constexpr const char* kSql = R"SQL(
SELECT
    t.session_id,
    COALESCE(
        (SELECT u.content FROM turns u
         WHERE u.session_id = t.session_id AND u.role = 'user'
         ORDER BY u.byte_offset ASC, u.rowid ASC LIMIT 1),
        (SELECT a.content FROM turns a
         WHERE a.session_id = t.session_id
         ORDER BY a.byte_offset ASC, a.rowid ASC LIMIT 1),
        ''
    ) AS first_user_prompt,
    MIN(t.created_ms) AS started_ms,
    MAX(t.created_ms) AS last_ms,
    COUNT(*) AS turn_count
FROM turns t
WHERE t.session_id NOT LIKE '__mako_meta__:%'
GROUP BY t.session_id
ORDER BY last_ms DESC, t.session_id ASC
LIMIT ?1 OFFSET ?2;
)SQL";

    if (sqlite3_prepare_v2(db_, kSql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return out;
    }
    sqlite3_bind_int(g.stmt, 1, limit);
    sqlite3_bind_int(g.stmt, 2, offset);

    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        SessionSummary s;
        s.session_id        = col_text(g.stmt, 0);
        s.first_user_prompt = col_text(g.stmt, 1);
        s.started_ms        = sqlite3_column_int64(g.stmt, 2);
        s.last_ms           = sqlite3_column_int64(g.stmt, 3);
        s.turn_count        = sqlite3_column_int64(g.stmt, 4);
        out.push_back(std::move(s));
    }
    return out;
}

std::vector<TurnRecord> MakoStore::read_session_turns(const std::string& session_id,
                                                      int                limit,
                                                      int                offset) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<TurnRecord> out;
    if (!db_ || session_id.empty()) return out;
    if (limit <= 0) limit = 1000;
    if (offset < 0) offset = 0;

    StmtGuard g;
    static constexpr const char* kSql =
        "SELECT id, session_id, parent_id, role, content, tool_name, artifact_id,"
        "       token_count, byte_offset, byte_len, created_ms "
        "FROM turns "
        "WHERE session_id = ?1 "
        "ORDER BY byte_offset ASC, rowid ASC "
        "LIMIT ?2 OFFSET ?3;";

    if (sqlite3_prepare_v2(db_, kSql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return out;
    }
    sqlite3_bind_text(g.stmt, 1, session_id.data(),
                      static_cast<int>(session_id.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(g.stmt, 2, limit);
    sqlite3_bind_int(g.stmt, 3, offset);

    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        out.push_back(read_turn_row(g.stmt));
    }
    return out;
}

std::vector<TurnRecord> MakoStore::read_recent_session_turns(const std::string& session_id,
                                                             int                limit) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<TurnRecord> out;
    if (!db_ || session_id.empty()) return out;
    if (limit <= 0) limit = 500;

    StmtGuard g;
    static constexpr const char* kSql =
        "SELECT id, session_id, parent_id, role, content, tool_name, artifact_id,"
        "       token_count, byte_offset, byte_len, created_ms "
        "FROM ("
        "    SELECT id, session_id, parent_id, role, content, tool_name, artifact_id,"
        "           token_count, byte_offset, byte_len, created_ms, rowid AS _rid "
        "    FROM turns "
        "    WHERE session_id = ?1 "
        "    ORDER BY byte_offset DESC, rowid DESC "
        "    LIMIT ?2"
        ") "
        "ORDER BY byte_offset ASC, _rid ASC;";

    if (sqlite3_prepare_v2(db_, kSql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return out;
    }
    sqlite3_bind_text(g.stmt, 1, session_id.data(),
                      static_cast<int>(session_id.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(g.stmt, 2, limit);

    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        out.push_back(read_turn_row(g.stmt));
    }
    return out;
}

std::vector<FtsSearchHit> MakoStore::search_fts(const std::string& query, int limit) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<FtsSearchHit> hits;
    if (!db_ || query.empty()) return hits;
    if (limit <= 0) limit = 20;

    static constexpr const char* kSql = R"SQL(
SELECT f.turn_id,
       f.session_id,
       t.role,
       snippet(turns_fts, 0, '[', ']', '...', 16) AS snip,
       bm25(turns_fts) AS rank,
       t.created_ms
FROM turns_fts f
JOIN turns t ON t.id = f.turn_id
WHERE turns_fts MATCH ?1
ORDER BY rank ASC
LIMIT ?2;
)SQL";

    auto run_query = [&](const std::string& fts_expr, bool& syntax_err) {
        hits.clear();
        syntax_err = false;
        StmtGuard g;
        if (sqlite3_prepare_v2(db_, kSql, -1, &g.stmt, nullptr) != SQLITE_OK) {
            return;
        }
        sqlite3_bind_text(g.stmt, 1, fts_expr.data(),
                          static_cast<int>(fts_expr.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int(g.stmt, 2, limit);

        while (true) {
            const int rc = sqlite3_step(g.stmt);
            if (rc == SQLITE_ROW) {
                FtsSearchHit h;
                h.turn_id    = col_text(g.stmt, 0);
                h.session_id = col_text(g.stmt, 1);
                h.role       = col_text(g.stmt, 2);
                h.snippet    = col_text(g.stmt, 3);
                h.rank       = sqlite3_column_double(g.stmt, 4);
                h.created_ms = sqlite3_column_int64(g.stmt, 5);
                hits.push_back(std::move(h));
            } else if (rc == SQLITE_DONE) {
                break;
            } else {
                syntax_err = true;
                break;
            }
        }
    };

    bool syntax_err = false;
    run_query(query, syntax_err);
    if (syntax_err) {
        run_query(quote_fts_literal(query), syntax_err);
    }
    return hits;
}

bool MakoStore::create_goal(const GoalRecord& goal, std::string* out_err) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) {
        if (out_err) *out_err = "store not open";
        return false;
    }

    const int64_t started = goal.started_ms > 0 ? goal.started_ms : now_ms();
    const std::string status = goal.status.empty() ? "active" : goal.status;

    StmtGuard g;
    static constexpr const char* kSql =
        "INSERT INTO goals("
        "  id, session_id, title, status, max_tokens, used_tokens,"
        "  max_usd, used_usd, max_wall_sec, started_ms"
        ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10);";

    if (sqlite3_prepare_v2(db_, kSql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        if (out_err) *out_err = sqlite3_errmsg(db_);
        return false;
    }

    sqlite3_bind_text(g.stmt, 1, goal.id.data(), static_cast<int>(goal.id.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 2, goal.session_id.data(), static_cast<int>(goal.session_id.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 3, goal.title.data(), static_cast<int>(goal.title.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 4, status.data(), static_cast<int>(status.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(g.stmt, 5, goal.max_tokens);
    sqlite3_bind_int64(g.stmt, 6, goal.used_tokens);
    sqlite3_bind_double(g.stmt, 7, goal.max_usd);
    sqlite3_bind_double(g.stmt, 8, goal.used_usd);
    sqlite3_bind_int64(g.stmt, 9, goal.max_wall_sec);
    sqlite3_bind_int64(g.stmt, 10, started);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        if (out_err) *out_err = sqlite3_errmsg(db_);
        return false;
    }
    return true;
}

std::optional<GoalRecord> MakoStore::get_goal(const std::string& goal_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_ || goal_id.empty()) return std::nullopt;

    StmtGuard g;
    static constexpr const char* kSql =
        "SELECT id, session_id, title, status, max_tokens, used_tokens,"
        "       max_usd, used_usd, max_wall_sec, started_ms "
        "FROM goals WHERE id = ?1;";

    if (sqlite3_prepare_v2(db_, kSql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(g.stmt, 1, goal_id.data(), static_cast<int>(goal_id.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        GoalRecord r;
        r.id           = col_text(g.stmt, 0);
        r.session_id   = col_text(g.stmt, 1);
        r.title        = col_text(g.stmt, 2);
        r.status       = col_text(g.stmt, 3);
        r.max_tokens   = sqlite3_column_int64(g.stmt, 4);
        r.used_tokens  = sqlite3_column_int64(g.stmt, 5);
        r.max_usd      = sqlite3_column_double(g.stmt, 6);
        r.used_usd     = sqlite3_column_double(g.stmt, 7);
        r.max_wall_sec = sqlite3_column_int64(g.stmt, 8);
        r.started_ms   = sqlite3_column_int64(g.stmt, 9);
        return r;
    }
    return std::nullopt;
}

bool MakoStore::update_goal_status(const std::string& goal_id, const std::string& status) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_ || goal_id.empty()) return false;

    StmtGuard g;
    static constexpr const char* kSql = "UPDATE goals SET status = ?1 WHERE id = ?2;";
    if (sqlite3_prepare_v2(db_, kSql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_text(g.stmt, 1, status.data(), static_cast<int>(status.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 2, goal_id.data(), static_cast<int>(goal_id.size()), SQLITE_TRANSIENT);
    return sqlite3_step(g.stmt) == SQLITE_DONE && sqlite3_changes(db_) > 0;
}

GoalSpendOutcome MakoStore::record_goal_spend(const std::string& goal_id,
                                              int64_t delta_tokens, double delta_usd,
                                              GoalSpendResult* out_result, int64_t now_ms_override) {
    std::lock_guard<std::mutex> lock(mu_);
    if (out_result) *out_result = {};
    if (!db_ || goal_id.empty() || delta_tokens < 0 || delta_usd < 0 || !std::isfinite(delta_usd) ||
        !exec_sql_locked("BEGIN IMMEDIATE;")) return GoalSpendOutcome::DbError;

    // Acquire the write lock before reading either the limits or the running totals.
    // Every early exit (including COMMIT failure) rolls back before releasing mu_.
    struct Transaction {
        sqlite3* db;
        ~Transaction() { if (db) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr); }
    } txn{db_};
    GoalSpendResult res;
    {
        StmtGuard sel;
        constexpr auto sql = "SELECT max_tokens,used_tokens,max_usd,used_usd,max_wall_sec,started_ms,status "
                             "FROM goals WHERE id=?1";
        if (sqlite3_prepare_v2(db_, sql, -1, &sel.stmt, nullptr) != SQLITE_OK ||
            sqlite3_bind_text(sel.stmt, 1, goal_id.data(), static_cast<int>(goal_id.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
            sqlite3_step(sel.stmt) != SQLITE_ROW) return GoalSpendOutcome::DbError;

        const auto max_tokens = sqlite3_column_int64(sel.stmt, 0);
        const auto tokens = sqlite3_column_int64(sel.stmt, 1);
        const auto max_usd = sqlite3_column_double(sel.stmt, 2);
        const auto usd = sqlite3_column_double(sel.stmt, 3);
        const auto wall = sqlite3_column_int64(sel.stmt, 4);
        const auto started = sqlite3_column_int64(sel.stmt, 5);
        const auto status = col_text(sel.stmt, 6);
        if ((status != "active" && status != "budget_exceeded") || started < 0 || tokens < 0 ||
            usd < 0 || !std::isfinite(usd)) return GoalSpendOutcome::DbError;

        res.found = true;
        const int64_t current = now_ms_override > 0 ? now_ms_override : now_ms();
        res.elapsed_sec = std::max<int64_t>(0, current - started) / 1000;
        const bool overflow = delta_tokens > INT64_MAX - tokens;
        res.used_tokens = overflow ? INT64_MAX : tokens + delta_tokens;
        res.used_usd = usd + delta_usd;
        res.tokens_exceeded = overflow || (max_tokens > 0 && res.used_tokens > max_tokens);
        res.usd_exceeded = !std::isfinite(res.used_usd) || (max_usd > 0 && res.used_usd > max_usd);
        res.wall_exceeded = wall > 0 && res.elapsed_sec >= wall;
        res.budget_exceeded = status == "budget_exceeded" || res.tokens_exceeded ||
                              res.usd_exceeded || res.wall_exceeded;
    }

    StmtGuard upd;
    const auto sql = res.budget_exceeded
        ? "UPDATE goals SET status='budget_exceeded' WHERE id=?1"
        : "UPDATE goals SET used_tokens=?2, used_usd=?3 WHERE id=?1";
    if (sqlite3_prepare_v2(db_, sql, -1, &upd.stmt, nullptr) != SQLITE_OK ||
        sqlite3_bind_text(upd.stmt, 1, goal_id.data(), static_cast<int>(goal_id.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
        (!res.budget_exceeded && (sqlite3_bind_int64(upd.stmt, 2, res.used_tokens) != SQLITE_OK ||
                                  sqlite3_bind_double(upd.stmt, 3, res.used_usd) != SQLITE_OK)) ||
        sqlite3_step(upd.stmt) != SQLITE_DONE || sqlite3_changes(db_) != 1 ||
        !exec_sql_locked("COMMIT;")) return GoalSpendOutcome::DbError;
    txn.db = nullptr;
    if (out_result) *out_result = res;
    return res.budget_exceeded ? GoalSpendOutcome::BudgetExceeded : GoalSpendOutcome::Ok;
}

bool MakoStore::record_handoff(const HandoffRecord& handoff,
                               int64_t*             out_id,
                               std::string*         out_err) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) {
        if (out_err) *out_err = "store not open";
        return false;
    }

    const int64_t ts = handoff.created_ms > 0 ? handoff.created_ms : now_ms();

    StmtGuard g;
    static constexpr const char* kSql =
        "INSERT INTO handoffs("
        "  session_id, file_path, git_branch, git_head, tokens_before, tokens_after, created_ms"
        ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7);";

    if (sqlite3_prepare_v2(db_, kSql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        if (out_err) *out_err = sqlite3_errmsg(db_);
        return false;
    }

    sqlite3_bind_text(g.stmt, 1, handoff.session_id.data(),
                      static_cast<int>(handoff.session_id.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 2, handoff.file_path.data(),
                      static_cast<int>(handoff.file_path.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 3, handoff.git_branch.data(),
                      static_cast<int>(handoff.git_branch.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 4, handoff.git_head.data(),
                      static_cast<int>(handoff.git_head.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(g.stmt, 5, handoff.tokens_before);
    sqlite3_bind_int64(g.stmt, 6, handoff.tokens_after);
    sqlite3_bind_int64(g.stmt, 7, ts);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        if (out_err) *out_err = sqlite3_errmsg(db_);
        return false;
    }
    if (out_id) *out_id = sqlite3_last_insert_rowid(db_);
    return true;
}

std::vector<HandoffRecord> MakoStore::list_handoffs(const std::string& session_id, int limit) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<HandoffRecord> out;
    if (!db_) return out;
    if (limit <= 0) limit = 20;

    StmtGuard g;
    static constexpr const char* kSql =
        "SELECT id, session_id, file_path, git_branch, git_head,"
        "       tokens_before, tokens_after, created_ms "
        "FROM handoffs "
        "WHERE session_id = ?1 "
        "ORDER BY created_ms DESC, id DESC "
        "LIMIT ?2;";

    if (sqlite3_prepare_v2(db_, kSql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return out;
    }
    sqlite3_bind_text(g.stmt, 1, session_id.data(),
                      static_cast<int>(session_id.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(g.stmt, 2, limit);

    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        HandoffRecord h;
        h.id            = sqlite3_column_int64(g.stmt, 0);
        h.session_id    = col_text(g.stmt, 1);
        h.file_path     = col_text(g.stmt, 2);
        h.git_branch    = col_text(g.stmt, 3);
        h.git_head      = col_text(g.stmt, 4);
        h.tokens_before = sqlite3_column_int64(g.stmt, 5);
        h.tokens_after  = sqlite3_column_int64(g.stmt, 6);
        h.created_ms    = sqlite3_column_int64(g.stmt, 7);
        out.push_back(std::move(h));
    }
    return out;
}

std::optional<HandoffRecord> MakoStore::latest_handoff(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) return std::nullopt;

    StmtGuard g;
    const char* sql = session_id.empty()
        ? "SELECT id, session_id, file_path, git_branch, git_head,"
          "       tokens_before, tokens_after, created_ms "
          "FROM handoffs ORDER BY created_ms DESC, id DESC LIMIT 1;"
        : "SELECT id, session_id, file_path, git_branch, git_head,"
          "       tokens_before, tokens_after, created_ms "
          "FROM handoffs WHERE session_id = ?1 ORDER BY created_ms DESC, id DESC LIMIT 1;";

    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    if (!session_id.empty()) {
        sqlite3_bind_text(g.stmt, 1, session_id.data(),
                          static_cast<int>(session_id.size()), SQLITE_TRANSIENT);
    }
    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        HandoffRecord h;
        h.id            = sqlite3_column_int64(g.stmt, 0);
        h.session_id    = col_text(g.stmt, 1);
        h.file_path     = col_text(g.stmt, 2);
        h.git_branch    = col_text(g.stmt, 3);
        h.git_head      = col_text(g.stmt, 4);
        h.tokens_before = sqlite3_column_int64(g.stmt, 5);
        h.tokens_after  = sqlite3_column_int64(g.stmt, 6);
        h.created_ms    = sqlite3_column_int64(g.stmt, 7);
        return h;
    }
    return std::nullopt;
}

} // namespace wh::storage
