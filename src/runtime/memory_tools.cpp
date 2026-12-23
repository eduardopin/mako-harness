#include "memory_internal.hpp"
#include <algorithm>
#include <cstdio>

namespace wh {

using namespace memory_detail;

std::vector<std::pair<std::string, std::string>> memory_tool_schemas_json() {
    auto make_tool = [](const std::string& name,
                        const std::string& description,
                        Json properties,
                        std::vector<std::string> required) -> std::pair<std::string, std::string> {
        Json params = Json::object();
        params["type"] = "object";
        params["properties"] = std::move(properties);
        Json req = Json::array();
        for (const auto& r : required) req.push(r);
        params["required"] = std::move(req);

        Json fn = Json::object();
        fn["name"]        = name;
        fn["description"] = description;
        fn["parameters"]  = std::move(params);

        Json tool = Json::object();
        tool["type"]     = "function";
        tool["function"] = std::move(fn);
        return {name, tool.dump()};
    };

    auto prop_str = [](const std::string& desc) {
        Json p = Json::object();
        p["type"] = "string";
        p["description"] = desc;
        return p;
    };
    auto prop_bool = [](const std::string& desc) {
        Json p = Json::object();
        p["type"] = "boolean";
        p["description"] = desc;
        return p;
    };
    auto prop_int = [](const std::string& desc) {
        Json p = Json::object();
        p["type"] = "integer";
        p["description"] = desc;
        return p;
    };
    auto prop_str_array = [](const std::string& desc) {
        Json p = Json::object();
        p["type"] = "array";
        Json items = Json::object();
        items["type"] = "string";
        p["items"] = std::move(items);
        p["description"] = desc;
        return p;
    };

    std::vector<std::pair<std::string, std::string>> schemas;

    {
        Json props = Json::object();
        props["query"]              = prop_str("Search query describing the fact, file, symbol, or decision to recall.");
        props["category"]           = prop_str("Optional category filter (e.g., architecture, decision, bugfix, hardware, preference, workflow).");
        props["include_historical"] = prop_bool("If true, include superseded/historical memories in results (default false).");
        props["limit"]              = prop_int("Maximum number of memory entries to return (default 8).");
        props["active_files"]       = prop_str_array("Optional active file paths to boost entity-linked memories.");
        schemas.push_back(make_tool(
            "memory_recall",
            "Recall durable facts, architectural decisions, bug root causes, and user preferences from Sovereign Memory.",
            std::move(props),
            {"query"}));
    }

    {
        Json props = Json::object();
        props["title"]    = prop_str("Short factual summary (<= 120 chars).");
        props["content"]  = prop_str("Detailed factual memory body.");
        Json scope_prop   = prop_str("Storage scope: 'project' (default, workspace-local) or 'global' (cross-project user/hardware facts).");
        Json scope_enum   = Json::array();
        scope_enum.push("project");
        scope_enum.push("global");
        scope_prop["enum"] = std::move(scope_enum);
        props["scope"]    = std::move(scope_prop);
        props["category"] = prop_str("Category such as architecture, preference, bugfix, hardware, decision, workflow.");
        props["tags"]     = prop_str_array("Searchable keywords/tags.");
        props["entities"] = prop_str_array("Linked file paths, symbols, service names, or model names.");
        props["pinned"]   = prop_bool("If true, include in the stable cache-friendly system prompt prefix.");
        schemas.push_back(make_tool(
            "memory_store",
            "Store or deduplicate-refresh a durable fact in Sovereign Memory (shared across all models).",
            std::move(props),
            {"title", "content"}));
    }

    {
        Json props = Json::object();
        props["old_id"]  = prop_str("ID of the existing active memory entry being replaced (e.g., mem_...).");
        props["title"]   = prop_str("Short summary of the updated/replacement fact (<= 120 chars).");
        props["content"] = prop_str("Full factual body of the replacement memory.");
        props["reason"]  = prop_str("Why the previous memory was superseded.");
        schemas.push_back(make_tool(
            "memory_supersede",
            "Bi-temporally supersede an outdated memory with a new fact while preserving chronological audit history.",
            std::move(props),
            {"old_id", "title", "content"}));
    }

    {
        Json props = Json::object();
        props["id"] = prop_str("ID of the active memory entry to invalidate (e.g., mem_...).");
        schemas.push_back(make_tool(
            "memory_forget",
            "Soft-invalidate an obsolete or incorrect memory entry while preserving the append-only WAL audit trail.",
            std::move(props),
            {"id"}));
    }

    return schemas;
}

std::string SovereignMemoryStore::build_stable_memory_block(size_t max_chars) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (max_chars == 0) return {};

    std::vector<const MemoryEntry*> pinned;
    pinned.reserve(entries_.size());
    for (const auto& [id, e] : entries_) {
        if (e.is_active() && e.pinned) {
            pinned.push_back(&e);
        }
    }
    if (pinned.empty()) return {};

    std::sort(pinned.begin(), pinned.end(), [](const MemoryEntry* a, const MemoryEntry* b) {
        if (a->scope != b->scope) {
            return static_cast<uint8_t>(a->scope) < static_cast<uint8_t>(b->scope);
        }
        if (a->category != b->category) return a->category < b->category;
        return a->id < b->id;
    });

    std::string out = "## Sovereign Memory (Pinned)\n";
    std::string cur_group;

    for (const MemoryEntry* e : pinned) {
        std::string group_key = std::string(memory_scope_name(e->scope)) + "/" + e->category;
        std::string section_hdr;
        if (group_key != cur_group) {
            section_hdr = "### [" + std::string(memory_scope_name(e->scope)) + "] " + e->category + "\n";
        }

        std::string line = "- `" + e->id + "` **" +
                           sanitize_single_line(e->title) + "**: " +
                           sanitize_single_line(e->content);
        if (!e->entities.empty()) {
            line += " [entities: ";
            for (size_t i = 0; i < e->entities.size(); ++i) {
                if (i > 0) line += ", ";
                line += e->entities[i];
            }
            line += "]";
        }
        line.push_back('\n');

        if (out.size() + section_hdr.size() + line.size() > max_chars) {
            if (out.size() <= 32 && max_chars > out.size() + 8) {
                std::string combined = section_hdr + line;
                size_t avail = max_chars - out.size() - 4;
                out += truncate_utf8(combined, avail) + "...\n";
            }
            break;
        }
        if (!section_hdr.empty()) {
            out += section_hdr;
            cur_group = group_key;
        }
        out += line;
    }
    return out;
}

std::string SovereignMemoryStore::build_dynamic_recall_block(const RecallQuery& q, size_t max_chars) const {
    if (max_chars == 0) return {};
    auto hits = recall(q);
    if (hits.empty()) return {};

    std::string out = "## Recalled Memory\n";
    for (const auto& h : hits) {
        char score_buf[32];
        std::snprintf(score_buf, sizeof(score_buf), "%.2f", h.score);

        std::string line = "- **[" + std::string(memory_scope_name(h.entry.scope)) + "/" +
                           h.entry.category + "]** `" + h.entry.id + "` **" +
                           sanitize_single_line(h.entry.title) + "**: " +
                           sanitize_single_line(h.entry.content);
        if (!h.entry.is_active()) {
            line += " _(historical";
            if (!h.entry.superseded_by.empty()) {
                line += ", superseded by " + h.entry.superseded_by;
            }
            line += ")_";
        }
        line += " _(score=" + std::string(score_buf);
        if (!h.match_reason.empty()) {
            line += ", " + h.match_reason;
        }
        line += ")_\n";

        if (out.size() + line.size() > max_chars) {
            if (out.size() <= 24 && max_chars > out.size() + 8) {
                size_t avail = max_chars - out.size() - 4;
                out += truncate_utf8(line, avail) + "...\n";
            }
            break;
        }
        out += line;
    }
    return out;
}

size_t SovereignMemoryStore::consolidate_from_ledger(const GroundTruthLedger& ledger,
                                                     const std::string& source_model) {
    std::vector<std::string>      decisions = ledger.decisions();
    std::vector<TestRunRecord>    tests     = ledger.recent_tests();
    std::vector<EditedFileRecord> edits     = ledger.edited_files();
    std::vector<Checkpoint>       ckpts     = ledger.checkpoints();

    std::string commit_sha;
    if (!ckpts.empty() && !ckpts.back().head_sha.empty()) {
        commit_sha = ckpts.back().head_sha;
    } else {
        GitState git = ledger.capture_git_state();
        if (git.is_git_repo && !git.head_sha.empty()) {
            commit_sha = git.head_sha;
        }
    }

    size_t newly_created = 0;

    for (const auto& dec_raw : decisions) {
        std::string dec = trim(dec_raw);
        if (dec.empty()) continue;

        MemoryEntry e;
        e.scope         = MemoryScope::Project;
        e.layer         = MemoryLayer::Semantic;
        e.category      = "decision";
        e.title         = truncate_utf8(sanitize_single_line(dec), 100);
        e.content       = dec;
        e.tags          = {"ledger", "decision"};
        e.confidence    = 0.92;
        e.source_model  = source_model;
        e.source_commit = commit_sha;

        bool created = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            store_locked(std::move(e), &created, false);
        }
        if (created) ++newly_created;
    }

    for (const auto& t : tests) {
        std::string cmd = trim(t.command);
        if (cmd.empty()) continue;

        MemoryEntry e;
        e.scope         = MemoryScope::Project;
        e.layer         = (t.exit_code == 0) ? MemoryLayer::Procedural : MemoryLayer::Episodic;
        e.category      = "testing";
        e.title         = truncate_utf8(
                              std::string(t.exit_code == 0 ? "Test recipe: " : "Test failure: ") +
                              sanitize_single_line(cmd),
                              110);
        e.content       = "Command `" + cmd + "` exited with code " + std::to_string(t.exit_code) +
                          (t.summary.empty() ? "." : (" — " + t.summary));
        e.tags          = {"ledger", "test", t.exit_code == 0 ? "pass" : "fail"};
        e.confidence    = (t.exit_code == 0) ? 0.88 : 0.82;
        e.source_model  = source_model;
        e.source_commit = commit_sha;

        bool created = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            store_locked(std::move(e), &created, false);
        }
        if (created) ++newly_created;
    }

    for (const auto& ed : edits) {
        std::string path   = trim(ed.path);
        std::string reason = trim(ed.reason);
        if (path.empty() || reason.empty()) continue;

        MemoryEntry e;
        e.scope         = MemoryScope::Project;
        e.layer         = MemoryLayer::Episodic;
        e.category      = "code_change";
        e.title         = truncate_utf8(
                              "Edit " + path + ": " + sanitize_single_line(reason),
                              110);
        e.content       = "Edited `" + path + "` (lines " + std::to_string(ed.start_line) + "-" +
                          std::to_string(ed.end_line) + "): " + reason;
        e.tags          = {"ledger", "edit"};
        e.entities      = {path};
        e.confidence    = 0.85;
        e.source_model  = source_model;
        e.source_commit = commit_sha;

        bool created = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            store_locked(std::move(e), &created, false);
        }
        if (created) ++newly_created;
    }

    if (newly_created > 0) {
        std::lock_guard<std::mutex> lk(mu_);
        if (is_open_) {
            regenerate_markdown_locked(MemoryScope::Project);
        }
    }
    return newly_created;
}

std::string SovereignMemoryStore::execute_memory_tool(const std::string& tool_name,
                                                      const Json& args,
                                                      const std::string& source_model,
                                                      const std::string& source_commit) {
    if (!args.is_object()) {
        Json err = Json::object();
        err["ok"]    = false;
        err["error"] = "tool arguments must be a JSON object";
        return err.dump();
    }

    if (tool_name == "memory_recall") {
        RecallQuery q;
        q.text               = args.get("query").as_str();
        q.category_filter    = args.get("category").as_str();
        q.include_historical = args.get("include_historical").as_bool(false);
        int64_t lim          = args.get("limit").as_int(8);
        q.limit              = static_cast<size_t>(std::clamp<int64_t>(lim, 1, 100));
        if (args.has("active_files") && args.get("active_files").is_array()) {
            for (const auto& f : args.get("active_files").as_arr()) {
                if (f.is_string() && !f.as_str().empty()) {
                    q.active_files.push_back(f.as_str());
                }
            }
        }
        if (args.has("scope") && args.get("scope").is_string()) {
            std::string sc = to_lower_ascii(args.get("scope").as_str());
            if (sc == "global") {
                q.include_global  = true;
                q.include_project = false;
            } else if (sc == "project") {
                q.include_global  = false;
                q.include_project = true;
            }
        }

        auto hits = recall(q);
        Json resp = Json::object();
        resp["ok"]    = true;
        resp["count"] = static_cast<uint64_t>(hits.size());
        Json arr = Json::array();
        for (const auto& h : hits) {
            Json item = entry_to_json(h.entry);
            item["active"]       = h.entry.is_active();
            item["score"]        = h.score;
            item["match_reason"] = h.match_reason;
            arr.push(std::move(item));
        }
        resp["hits"] = std::move(arr);
        return resp.dump();
    }

    if (tool_name == "memory_store") {
        std::string title   = trim(args.get("title").as_str());
        std::string content = trim(args.get("content").as_str());
        if (title.empty() && content.empty()) {
            Json err = Json::object();
            err["ok"]    = false;
            err["error"] = "memory_store requires non-empty title or content";
            return err.dump();
        }
        MemoryEntry e;
        e.title         = title;
        e.content       = content.empty() ? title : content;
        e.scope         = parse_memory_scope(args.get("scope").as_str("project"));
        e.layer         = parse_memory_layer(args.get("layer").as_str("semantic"));
        e.category      = args.get("category").as_str("general");
        e.pinned        = args.get("pinned").as_bool(false);
        e.confidence    = std::clamp(args.get("confidence").as_num(0.9), 0.0, 1.0);
        e.source_model  = source_model;
        e.source_commit = source_commit;
        if (args.has("tags") && args.get("tags").is_array()) {
            for (const auto& t : args.get("tags").as_arr()) {
                if (t.is_string() && !t.as_str().empty()) e.tags.push_back(t.as_str());
            }
        }
        if (args.has("entities") && args.get("entities").is_array()) {
            for (const auto& ent : args.get("entities").as_arr()) {
                if (ent.is_string() && !ent.as_str().empty()) e.entities.push_back(ent.as_str());
            }
        }

        bool created = false;
        std::string id = store(std::move(e), &created);
        MemoryEntry stored;
        get_entry(id, stored);

        Json resp = Json::object();
        resp["ok"]       = !id.empty();
        resp["id"]       = id;
        resp["created"]  = created;
        resp["deduped"]  = !created;
        resp["scope"]    = std::string(memory_scope_name(stored.scope));
        resp["category"] = stored.category;
        resp["pinned"]   = stored.pinned;
        return resp.dump();
    }

    if (tool_name == "memory_supersede") {
        std::string old_id  = trim(args.get("old_id").as_str());
        std::string title   = trim(args.get("title").as_str());
        std::string content = trim(args.get("content").as_str());
        std::string reason  = trim(args.get("reason").as_str());

        if (old_id.empty() || (title.empty() && content.empty())) {
            Json err = Json::object();
            err["ok"]    = false;
            err["error"] = "memory_supersede requires old_id and replacement title/content";
            return err.dump();
        }

        MemoryEntry repl;
        repl.title         = title;
        repl.content       = content.empty() ? title : content;
        if (!reason.empty() && repl.content.find(reason) == std::string::npos) {
            repl.content += " [Reason: " + reason + "]";
        }
        repl.source_model  = source_model;
        repl.source_commit = source_commit;
        if (args.has("category") && args.get("category").is_string()) {
            repl.category = args.get("category").as_str();
        }
        if (args.has("pinned") && args.get("pinned").is_bool()) {
            repl.pinned = args.get("pinned").as_bool(false);
        }
        if (args.has("tags") && args.get("tags").is_array()) {
            for (const auto& t : args.get("tags").as_arr()) {
                if (t.is_string() && !t.as_str().empty()) repl.tags.push_back(t.as_str());
            }
        }
        if (args.has("entities") && args.get("entities").is_array()) {
            for (const auto& ent : args.get("entities").as_arr()) {
                if (ent.is_string() && !ent.as_str().empty()) repl.entities.push_back(ent.as_str());
            }
        }

        std::string new_id;
        bool ok = supersede(old_id, std::move(repl), &new_id);
        Json resp = Json::object();
        resp["ok"]     = ok;
        resp["old_id"] = old_id;
        if (ok) {
            resp["new_id"] = new_id;
            if (!reason.empty()) resp["reason"] = reason;
        } else {
            resp["error"] = "memory not found or already inactive: " + old_id;
        }
        return resp.dump();
    }

    if (tool_name == "memory_forget") {
        std::string id = trim(args.get("id").as_str());
        if (id.empty()) {
            Json err = Json::object();
            err["ok"]    = false;
            err["error"] = "memory_forget requires id";
            return err.dump();
        }
        bool ok = forget(id);
        Json resp = Json::object();
        resp["ok"] = ok;
        resp["id"] = id;
        if (!ok) {
            resp["error"] = "memory not found or already inactive: " + id;
        }
        return resp.dump();
    }

    Json err = Json::object();
    err["ok"]    = false;
    err["error"] = "unknown memory tool: " + tool_name;
    return err.dump();
}

} // namespace wh
