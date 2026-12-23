#include "tools_internal.hpp"
#include "harness/platform.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace wh {

namespace tools_detail {

std::string one_line_summary(const std::string& text, size_t max_chars) {
    std::string out;
    out.reserve(std::min(text.size(), max_chars));
    bool prev_space = false;
    for (char c : text) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c == ' ') {
            if (prev_space || out.empty()) continue;
            prev_space = true;
        } else {
            prev_space = false;
        }
        out.push_back(c);
        if (out.size() >= max_chars) break;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

bool is_lsp_read_only_tool(const std::string& name) {
    return name == "lsp_diagnostics" || name == "lsp_definition" || name == "lsp_symbols";
}

} // namespace tools_detail

using namespace tools_detail;

Json ToolRegistry::make_tool_schema(const std::string& name,
                                    const std::string& description,
                                    const Json& properties,
                                    const std::vector<std::string>& required) {
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = properties;
    Json req = Json::array();
    for (const auto& r : required) req.push(r);
    params["required"] = std::move(req);

    Json fn = Json::object();
    fn["name"] = name;
    fn["description"] = description;
    fn["parameters"] = std::move(params);

    Json tool = Json::object();
    tool["type"] = "function";
    tool["function"] = std::move(fn);
    return tool;
}

Json ToolRegistry::prop_str(const std::string& desc) {
    Json p = Json::object();
    p["type"] = "string";
    p["description"] = desc;
    return p;
}

Json ToolRegistry::prop_int(const std::string& desc) {
    Json p = Json::object();
    p["type"] = "integer";
    p["description"] = desc;
    return p;
}

namespace {

Json make_mcp_tool_schema_json(const McpToolInfo& t) {
    Json params = t.input_schema.is_object() ? t.input_schema : Json::object();
    if (!params.has("type")) params["type"] = "object";
    if (!params.has("properties")) params["properties"] = Json::object();

    Json fn = Json::object();
    fn["name"]        = t.qualified_name;
    fn["description"] = t.description;
    fn["parameters"]  = std::move(params);

    Json full_tool = Json::object();
    full_tool["type"]     = "function";
    full_tool["function"] = std::move(fn);
    return full_tool;
}

std::map<std::string, Json> build_deferred_lsp_tool_schemas() {
    auto mk_str = [](const std::string& d) {
        Json p = Json::object();
        p["type"] = "string";
        p["description"] = d;
        return p;
    };
    auto mk_int = [](const std::string& d) {
        Json p = Json::object();
        p["type"] = "integer";
        p["description"] = d;
        return p;
    };
    auto mk_tool = [](const std::string& name,
                      const std::string& desc,
                      const Json& props,
                      const std::vector<std::string>& required) {
        Json params = Json::object();
        params["type"] = "object";
        params["properties"] = props;
        Json req = Json::array();
        for (const auto& r : required) req.push(r);
        params["required"] = std::move(req);

        Json fn = Json::object();
        fn["name"]        = name;
        fn["description"] = desc;
        fn["parameters"]  = std::move(params);

        Json tool = Json::object();
        tool["type"]     = "function";
        tool["function"] = std::move(fn);
        return tool;
    };

    std::map<std::string, Json> out;
    {
        Json props = Json::object();
        props["path"]       = mk_str("Workspace-relative path to file to inspect via LSP.");
        props["timeout_ms"] = mk_int("Optional timeout in milliseconds (clamped to [500, 60000], default 3000).");
        out["lsp_diagnostics"] = mk_tool(
            "lsp_diagnostics",
            "Get compiler and type-checker diagnostics (errors/warnings) for a workspace file via LSP.",
            props, {"path"});
    }
    {
        Json props = Json::object();
        props["path"]       = mk_str("Workspace-relative path to file.");
        props["line"]       = mk_int("1-based line number of the symbol.");
        props["col"]        = mk_int("1-based column number of the symbol.");
        props["timeout_ms"] = mk_int("Optional timeout in milliseconds (clamped to [500, 60000], default 3000).");
        out["lsp_definition"] = mk_tool(
            "lsp_definition",
            "Resolve go-to-definition location(s) for a symbol at 1-based line and column via LSP.",
            props, {"path", "line", "col"});
    }
    {
        Json props = Json::object();
        props["path"]       = mk_str("Optional workspace-relative path for document symbols.");
        props["query"]      = mk_str("Optional workspace symbol search query (used when path is omitted).");
        props["language"]   = mk_str("Optional language hint for workspace symbol search (e.g. cpp, python, typescript, rust, go).");
        props["timeout_ms"] = mk_int("Optional timeout in milliseconds (clamped to [500, 60000], default 3000).");
        out["lsp_symbols"] = mk_tool(
            "lsp_symbols",
            "List document symbols in a workspace file or search workspace symbols by query via LSP.",
            props, {});
    }
    return out;
}

} // namespace

void ToolRegistry::promote_lsp_tool(const std::string& tool_name) const {
    if (!is_lsp_read_only_tool(tool_name)) return;
    std::lock_guard<std::mutex> lk(promoted_lsp_mu_);
    promoted_lsp_tools_.insert(tool_name);
}

bool ToolRegistry::is_lsp_tool_promoted(const std::string& tool_name) const {
    std::lock_guard<std::mutex> lk(promoted_lsp_mu_);
    return promoted_lsp_tools_.count(tool_name) > 0;
}

void ToolRegistry::clear_promoted_lsp_tools() const {
    std::lock_guard<std::mutex> lk(promoted_lsp_mu_);
    promoted_lsp_tools_.clear();
}

void ToolRegistry::promote_mcp_tool(const std::string& qualified_name) const {
    if (qualified_name.empty()) return;
    std::lock_guard<std::mutex> lk(promoted_mcp_mu_);
    promoted_mcp_tools_.insert(qualified_name);
}

void ToolRegistry::promote_mcp_server_tools(const std::string& server_name) const {
    if (!mcp_manager_ || server_name.empty()) return;
    auto tools = mcp_manager_->all_discovered_tools();
    std::lock_guard<std::mutex> lk(promoted_mcp_mu_);
    for (const auto& t : tools) {
        if (t.server == server_name) {
            promoted_mcp_tools_.insert(t.qualified_name);
        }
    }
}

bool ToolRegistry::is_mcp_tool_promoted(const std::string& qualified_name) const {
    std::lock_guard<std::mutex> lk(promoted_mcp_mu_);
    return promoted_mcp_tools_.count(qualified_name) > 0;
}

void ToolRegistry::clear_promoted_mcp_tools() const {
    std::lock_guard<std::mutex> lk(promoted_mcp_mu_);
    promoted_mcp_tools_.clear();
}

std::vector<std::pair<std::string, std::string>> ToolRegistry::get_tool_schemas(bool include_extended) const {
    std::map<std::string, std::string> sorted;

    {
        Json props = Json::object();
        props["path"]        = prop_str("Workspace-relative path to file to edit.");
        props["target"]      = prop_str("Exact existing text block to replace.");
        props["replacement"] = prop_str("Replacement text block.");
        sorted["edit_file"] = make_tool_schema(
            "edit_file",
            "Replace an exact target snippet in a file and return a unified diff.",
            props, {"path", "target", "replacement"}).dump();
    }
    {
        Json props = Json::object();
        props["pattern"] = prop_str("Regex or literal substring pattern to search for.");
        props["dir"]     = prop_str("Directory inside workspace to search (default '.').");
        sorted["grep_search"] = make_tool_schema(
            "grep_search",
            "Search files in workspace for lines matching pattern.",
            props, {"pattern"}).dump();
    }
    {
        Json props = Json::object();
        props["dir"]         = prop_str("Directory inside workspace to list (default '.').");
        props["max_entries"] = prop_int("Maximum number of entries to return (default 200).");
        sorted["list_files"] = make_tool_schema(
            "list_files",
            "List files recursively inside workspace directory.",
            props, {}).dump();
    }
    {
        Json props = Json::object();
        props["path"]       = prop_str("Workspace-relative path to file.");
        props["start_line"] = prop_int("1-based inclusive start line (default 1).");
        props["end_line"]   = prop_int("1-based inclusive end line (optional).");
        sorted["read_file"] = make_tool_schema(
            "read_file",
            "Read lines from a file inside the workspace.",
            props, {"path"}).dump();
    }
    {
        Json props = Json::object();
        props["cmd"]        = prop_str("Shell command to execute inside workspace.");
        props["timeout_ms"] = prop_int("Execution timeout in milliseconds (default 30000).");
        sorted["run_command"] = make_tool_schema(
            "run_command",
            "Execute a command in the workspace and return stdout/stderr and exit code.",
            props, {"cmd"}).dump();
    }

    if (include_extended) {
        {
            Json props = Json::object();
            props["path"]       = prop_str("Workspace-relative path to file.");
            props["start_line"] = prop_int("1-based inclusive start line (default 1).");
            props["end_line"]   = prop_int("1-based inclusive end line (optional, max 300 lines default).");
            sorted["read_file_hashline"] = make_tool_schema(
                "read_file_hashline",
                "Read file lines annotated with LINE#HH| content hashes and a header sha12 digest for surgical Hashline edits.",
                props, {"path"}).dump();
        }
        {
            Json edit_item = Json::object();
            edit_item["type"] = "object";
            Json item_props = Json::object();
            item_props["op"]          = prop_str("Operation: replace_range | insert_after | delete_range.");
            item_props["start"]       = prop_str("Start/anchor LINE#HH reference (e.g. '12#a4').");
            item_props["end"]         = prop_str("End LINE#HH reference for range ops (optional for single line).");
            item_props["content"]     = prop_str("New text for replace_range or insert_after.");
            item_props["range_sha12"] = prop_str("Optional 12-hex SHA-256 of [start..end] lines to reject mid-range drift.");
            edit_item["properties"] = std::move(item_props);

            Json edits_prop = Json::object();
            edits_prop["type"]        = "array";
            edits_prop["description"] = "Atomic list of Hashline edit operations (verified before applying).";
            edits_prop["items"]       = std::move(edit_item);

            Json props = Json::object();
            props["path"]           = prop_str("Workspace-relative path to file.");
            props["expected_sha12"] = prop_str("12-hex sha12 from read_file_hashline header (recommended to reject mid-range external edits).");
            props["edits"]          = std::move(edits_prop);
            sorted["edit_file_hashline"] = make_tool_schema(
                "edit_file_hashline",
                "Apply atomic multi-hunk edits using LINE#HH anchors and optional expected_sha12 without repeating old code.",
                props, {"path", "edits"}).dump();
        }
        {
            Json props = Json::object();
            props["id"]         = prop_str("12-hex artifact ID from [artifact:<sha12>].");
            props["start_line"] = prop_int("1-based start line (default 1).");
            props["end_line"]   = prop_int("1-based end line (default 200).");
            sorted["read_artifact"] = make_tool_schema(
                "read_artifact",
                "Read a line slice from an externalized tool artifact by 12-hex ID.",
                props, {"id"}).dump();
        }
        {
            Json props = Json::object();
            props["query"] = prop_str("Keyword or tool name to load full JSON schema(s) on demand.");
            sorted["tool_search"] = make_tool_schema(
                "tool_search",
                "Search available built-in and deferred MCP tools and load their full JSON schemas on demand.",
                props, {"query"}).dump();
        }
        {
            Json props = Json::object();
            props["name"] = prop_str("Skill/plugin/command name or search keyword (empty lists installed skills).");
            sorted["load_skill"] = make_tool_schema(
                "load_skill",
                "Search or load the full instructions of any installed skill, plugin, or workflow from Claude Code, Codex, Pi, AGY, Opencode, or MAKO.",
                props, {"name"}).dump();
        }
        {
            Json step_props = Json::object();
            step_props["title"]  = prop_str("Short step title (2-8 words).");
            step_props["status"] = prop_str("One of: pending, in_progress, done, failed, skipped.");
            Json step_item = Json::object();
            step_item["type"] = Json("object");
            step_item["properties"] = std::move(step_props);
            Json req_item = Json::array();
            req_item.push(Json("title"));
            req_item.push(Json("status"));
            step_item["required"] = std::move(req_item);

            Json steps_arr = Json::object();
            steps_arr["type"] = Json("array");
            steps_arr["description"] = Json("Full ordered checklist shown live in the STEPS sidebar tab.");
            steps_arr["items"] = std::move(step_item);

            Json props = Json::object();
            props["steps"] = std::move(steps_arr);
            sorted["update_steps"] = make_tool_schema(
                "update_steps",
                "Update the live STEPS checklist in the MAKO sidebar (persisted across compaction and handoffs).",
                props, {"steps"}).dump();
        }
        {
            Json props = Json::object();
            props["path"]    = prop_str("Workspace-relative path to create or overwrite.");
            props["content"] = prop_str("Full file content to write atomically.");
            sorted["write_file"] = make_tool_schema(
                "write_file",
                "Create or atomically overwrite a file inside the workspace (creates parent directories and returns a unified diff).",
                props, {"path", "content"}).dump();
        }
        {
            Json props = Json::object();
            props["role"] = prop_str(
                "Specialist subagent ID or role (e.g. research, architect, verifier, coder, warpgrid, studio3d, letsmarketing, or any persona from .mako/harness/subagents.json or ~/projects/skills/agents/*.md).");
            props["task"] = prop_str(
                "Self-contained task prompt specifying exact scope, files/symbols to inspect or edit, and expected output format.");
            Json ro = Json::object();
            ro["type"]        = Json("boolean");
            ro["description"] = Json("Optional. Force read-only Plan isolation (default follows specialist profile).");
            props["read_only"] = std::move(ro);
            sorted["invoke_subagent"] = make_tool_schema(
                "invoke_subagent",
                "Delegate a focused subtask to an isolated specialist sub-session (read-only Plan mode or isolated git worktree) without polluting parent context.",
                props, {"role", "task"}).dump();
        }
        {
            Json props = Json::object();
            props["situation"] = prop_str("Triggering situation, failure mode, or domain pattern (1 concise line).");
            props["lesson"]    = prop_str("Actionable rule or workaround to prevent recurrence (1-2 concise lines).");
            props["evidence"]  = prop_str("Optional file path, command, or metric backing the lesson.");
            sorted["record_lesson"] = make_tool_schema(
                "record_lesson",
                "Persist a reusable Harness² situational lesson into .mako/harness/EXPERIENCE.md for automatic future retrieval.",
                props, {"situation", "lesson"}).dump();
        }
    }

    for (const auto& [srv, client] : mcp_clients_) {
        (void)srv;
        if (!client) continue;
        for (const auto& [tname, summary] : client->compact_tool_summaries()) {
            (void)summary;
            if (client->is_schema_loaded(tname)) {
                std::string schema;
                if (client->get_tool_schema(tname, schema)) {
                    sorted[tname] = std::move(schema);
                }
            }
        }
    }

    if (mcp_manager_) {
        std::set<std::string> promoted_copy;
        {
            std::lock_guard<std::mutex> lk(promoted_mcp_mu_);
            promoted_copy = promoted_mcp_tools_;
        }
        if (!promoted_copy.empty()) {
            for (const auto& t : mcp_manager_->all_discovered_tools()) {
                if (promoted_copy.count(t.qualified_name) > 0) {
                    sorted[t.qualified_name] = make_mcp_tool_schema_json(t).dump();
                }
            }
        }
    }

    {
        std::set<std::string> promoted_lsp_copy;
        {
            std::lock_guard<std::mutex> lk(promoted_lsp_mu_);
            promoted_lsp_copy = promoted_lsp_tools_;
        }
        if (!promoted_lsp_copy.empty()) {
            auto lsp_schemas = build_deferred_lsp_tool_schemas();
            for (const auto& lname : promoted_lsp_copy) {
                auto it = lsp_schemas.find(lname);
                if (it != lsp_schemas.end()) {
                    sorted[lname] = it->second.dump();
                }
            }
        }
    }

    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(sorted.size());
    for (auto& [k, v] : sorted) out.emplace_back(k, std::move(v));
    return out;
}

std::vector<std::pair<std::string, std::string>> ToolRegistry::get_compact_tool_index(bool include_extended) const {
    std::map<std::string, std::string> idx;
    idx["edit_file"]   = "Replace exact text block in file and return unified diff";
    idx["grep_search"] = "Search files in workspace by regex or literal substring";
    idx["list_files"]  = "List files recursively inside workspace directory";
    idx["read_file"]   = "Read numbered line slice from workspace file";
    idx["run_command"] = "Execute shell command in workspace (logs >80L auto-compressed)";

    if (include_extended) {
        idx["edit_file_hashline"] = "Atomic LINE#HH anchor edits (replace_range/insert_after/delete_range)";
        idx["invoke_subagent"]    = "Delegate focused subtask to an isolated specialist subagent (research/architect/verifier/coder/studio3d/warpgrid/letsmarketing)";
        idx["load_skill"]         = "Search or load full instructions of any installed skill/plugin/workflow";
        idx["lsp_definition"]     = "Go to symbol definition at 1-based line/col via LSP (use tool_search)";
        idx["lsp_diagnostics"]    = "Get compiler/type diagnostics for a file via LSP (use tool_search)";
        idx["lsp_symbols"]        = "List document symbols or search workspace symbols via LSP (use tool_search)";
        idx["read_artifact"]      = "Read line slice from offloaded [artifact:<sha12>] file";
        idx["read_file_hashline"] = "Read file annotated as LINE#HH|content for Hashline editing";
        idx["record_lesson"]      = "Persist reusable Harness² situational lesson into .mako/harness/EXPERIENCE.md";
        idx["tool_search"]        = "Load full JSON schemas on demand for built-in/MCP/LSP tools";
        idx["update_steps"]       = "Update the live STEPS checklist in the MAKO sidebar";
        idx["write_file"]         = "Create or overwrite a workspace file atomically with diff preview";
    }

    for (const auto& [tname, summary] : get_mcp_compact_index()) {
        idx[tname] = summary;
    }

    if (mcp_manager_) {
        std::set<std::string> servers_with_tools;
        for (const auto& t : mcp_manager_->all_discovered_tools()) {
            servers_with_tools.insert(t.server);
        }
        std::vector<std::string> pending;
        for (const auto& srv : mcp_manager_->servers()) {
            if (!srv.trusted) continue;
            if (servers_with_tools.count(srv.name) > 0) continue;
            pending.push_back(srv.name);
        }
        if (!pending.empty()) {
            if (include_extended) {
                for (const auto& sname : pending) {
                    idx["mcp__" + sname + "__*"] =
                        "MCP server '" + sname + "' (use tool_search)";
                }
            } else {
                idx["mcp__*"] = std::to_string(pending.size()) +
                                " MCP servers installed (use tool_search)";
            }
        }
    }

    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(idx.size());
    for (auto& [k, v] : idx) out.emplace_back(k, std::move(v));
    return out;
}

std::vector<std::pair<std::string, std::string>> ToolRegistry::get_mcp_compact_index() const {
    std::map<std::string, std::string> idx;
    for (const auto& [srv, client] : mcp_clients_) {
        (void)srv;
        if (!client) continue;
        for (const auto& [tname, summary] : client->compact_tool_summaries()) {
            idx[tname] = summary;
        }
    }
    if (mcp_manager_) {
        for (const auto& t : mcp_manager_->all_discovered_tools()) {
            idx[t.qualified_name] = one_line_summary(t.description);
        }
    }
    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(idx.size());
    for (auto& [k, v] : idx) out.emplace_back(k, std::move(v));
    return out;
}

std::string ToolRegistry::deferred_tool_index() const {
    std::map<std::string, std::string> idx;
    idx["edit_file_hashline"] = "Atomic LINE#HH anchor edits (replace_range/insert_after/delete_range)";
    idx["invoke_subagent"]    = "Delegate focused subtask to an isolated specialist subagent (research/architect/verifier/coder/studio3d/warpgrid/letsmarketing)";
    idx["load_skill"]         = "Search or load full instructions of any installed skill/plugin/workflow";
    idx["lsp_definition"]     = "Go to symbol definition at 1-based line/col via LSP (use tool_search)";
    idx["lsp_diagnostics"]    = "Get compiler/type diagnostics for a file via LSP (use tool_search)";
    idx["lsp_symbols"]        = "List document symbols or search workspace symbols via LSP (use tool_search)";
    idx["read_artifact"]      = "Read line slice from offloaded [artifact:<sha12>] file";
    idx["read_file_hashline"] = "Read file annotated as LINE#HH|content for Hashline editing";
    idx["record_lesson"]      = "Persist reusable Harness² situational lesson into .mako/harness/EXPERIENCE.md";
    idx["tool_search"]        = "Load full JSON schemas on demand for built-in/MCP/LSP tools";
    idx["update_steps"]       = "Update the live STEPS checklist in the MAKO sidebar";
    idx["write_file"]         = "Create or overwrite a workspace file atomically with diff preview";

    for (const auto& [tname, summary] : get_mcp_compact_index()) {
        idx[tname] = summary;
    }

    // Also advertise discovered trusted (not-yet-connected) MCP servers in a single ultra-compact
    // line so the LLM knows every available external tool suite without bloating Zone 1 prefill.
    if (mcp_manager_) {
        std::vector<std::string> pending_srvs;
        for (const auto& srv : mcp_manager_->servers()) {
            if (!srv.trusted || mcp_manager_->is_connected(srv.name)) continue;
            pending_srvs.push_back(srv.name);
        }
        if (!pending_srvs.empty()) {
            std::string list;
            for (size_t i = 0; i < pending_srvs.size(); ++i) {
                if (i > 0) list += ", ";
                list += pending_srvs[i];
            }
            idx["mcp__*"] = std::to_string(pending_srvs.size()) +
                            " installed servers (" + list + ") — call tool_search(\"<name>\")";
        }
    }

    std::ostringstream oss;
    for (const auto& [name, desc] : idx) {
        oss << name;
        if (!desc.empty()) {
            oss << ": " << desc;
        }
        oss << "\n";
    }
    return oss.str();
}

ToolResult ToolRegistry::tool_search(const std::string& query) const {
    ToolResult tr;
    tr.name = "tool_search";
    tr.command_hint = "tool_search " + query;

    std::string q = query;
    for (char& c : q) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    auto matches = [&](const std::string& name, const std::string& desc) {
        if (q.empty() || q == "*") return true;
        std::string nl = name, dl = desc;
        for (char& c : nl) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (char& c : dl) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return nl.find(q) != std::string::npos || dl.find(q) != std::string::npos;
    };

    Json out_arr = Json::array();
    std::set<std::string> seen_names;
    // 1. Built-in + extended schemas
    for (const auto& [name, schema_str] : get_tool_schemas(/*include_extended=*/true)) {
        if (matches(name, schema_str)) {
            Json parsed;
            if (Json::try_parse(schema_str, parsed)) {
                seen_names.insert(name);
                out_arr.push(std::move(parsed));
            }
        }
    }
    // 2. Lazily discover & load matching legacy MCP tools on demand
    for (const auto& [srv, client] : mcp_clients_) {
        (void)srv;
        if (!client) continue;
        for (const auto& [tname, summary] : client->compact_tool_summaries()) {
            if (seen_names.count(tname) > 0 || client->is_schema_loaded(tname)) continue;
            if (matches(tname, summary)) {
                std::string schema_str;
                if (client->get_tool_schema(tname, schema_str)) {
                    Json parsed;
                    if (Json::try_parse(schema_str, parsed)) {
                        seen_names.insert(tname);
                        out_arr.push(std::move(parsed));
                    }
                }
            }
        }
    }
    // 3. Deferred LSP tools (cheap in-memory check before lazily connecting MCP servers)
    for (auto& [lname, lschema] : build_deferred_lsp_tool_schemas()) {
        const std::string dump_str = lschema.dump();
        if (matches(lname, dump_str)) {
            promote_lsp_tool(lname);
            if (seen_names.count(lname) == 0) {
                seen_names.insert(lname);
                out_arr.push(std::move(lschema));
            }
        }
    }
    // 4. Attached McpRuntimeManager deferred tools (auto-promote matched tools into get_tool_schemas())
    if (mcp_manager_) {
        // Step 4a: Connect any trusted MCP server whose name matches the query directly or as substring
        if (!q.empty() && q != "*") {
            for (const auto& srv : mcp_manager_->servers()) {
                if (!srv.trusted || mcp_manager_->is_connected(srv.name)) continue;
                std::string sl = srv.name;
                for (char& c : sl) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                const std::string pfx = "mcp__" + sl;
                if (q == sl || q == pfx || q == (pfx + "__*") ||
                    q.rfind(pfx + "__", 0) == 0 || sl.find(q) != std::string::npos ||
                    q.find(sl) != std::string::npos) {
                    (void)mcp_manager_->connect_server(srv.name, 4000);
                }
            }
        }
        auto matched_mcp = mcp_manager_->search_tools(query);
        // Step 4b: If NOTHING matched yet (neither built-in, LSP, legacy MCP, nor connected MCP)
        // and the query is an external capability keyword (e.g. "browser", "docs", "card", "terraform"),
        // lazily connect remaining trusted MCP servers (bounded 3s each) so the agent finds ALL machine tools!
        if (out_arr.as_arr().empty() && matched_mcp.empty() && !q.empty() && q != "*") {
            bool connected_any = false;
            for (const auto& srv : mcp_manager_->servers()) {
                if (!srv.trusted || mcp_manager_->is_connected(srv.name)) continue;
                if (mcp_manager_->connect_server(srv.name, 3000)) {
                    connected_any = true;
                }
            }
            if (connected_any) {
                matched_mcp = mcp_manager_->search_tools(query);
            }
        }
        for (const auto& t : matched_mcp) {
            promote_mcp_tool(t.qualified_name);
            if (seen_names.count(t.qualified_name) > 0) continue;
            seen_names.insert(t.qualified_name);
            out_arr.push(make_mcp_tool_schema_json(t));
        }
    }

    tr.exit_code = 0;
    tr.output = out_arr.dump();
    return tr;
}

ToolResult ToolRegistry::load_skill(const std::string& name_or_query) const {
    ToolResult tr;
    tr.name = "load_skill";
    tr.command_hint = "load_skill " + name_or_query;

    std::vector<SkillMeta> skills_copy;
    {
        std::lock_guard<std::mutex> lk(skills_mu_);
        skills_copy = discovered_skills_;
    }
    if (skills_copy.empty()) {
        skills_copy = discover_skills(workspace_dir_, home_directory());
    }

    std::string q = name_or_query;
    while (!q.empty() && std::isspace(static_cast<unsigned char>(q.front()))) q.erase(q.begin());
    while (!q.empty() && std::isspace(static_cast<unsigned char>(q.back()))) q.pop_back();

    auto lower_s = [](const std::string& s) {
        std::string r = s;
        for (char& c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return r;
    };
    const std::string qlow = lower_s(q);

    // 1. Exact name match -> load full body immediately
    if (!qlow.empty()) {
        for (const auto& sk : skills_copy) {
            if (lower_s(sk.name) == qlow) {
                const std::string body = load_skill_body(sk, 12288);
                tr.exit_code = 0;
                tr.output = "[skill: " + sk.name + " | source: " + sk.source + " | path: " + sk.path + "]\n\n" + body;
                return tr;
            }
        }
    }

    // 2. Substring search across name, description, source
    std::vector<const SkillMeta*> matches;
    for (const auto& sk : skills_copy) {
        if (qlow.empty() || qlow == "*" ||
            lower_s(sk.name).find(qlow) != std::string::npos ||
            lower_s(sk.description).find(qlow) != std::string::npos ||
            lower_s(sk.source).find(qlow) != std::string::npos) {
            matches.push_back(&sk);
        }
    }

    if (matches.size() == 1 && !qlow.empty()) {
        const SkillMeta* sk = matches.front();
        const std::string body = load_skill_body(*sk, 12288);
        tr.exit_code = 0;
        tr.output = "[skill: " + sk->name + " | source: " + sk->source + " | path: " + sk->path + "]\n\n" + body;
        return tr;
    }

    if (matches.empty()) {
        tr.exit_code = 1;
        tr.output = "No skill or plugin matched '" + q + "' (" + std::to_string(skills_copy.size()) + " installed).";
        return tr;
    }

    std::ostringstream oss;
    oss << "Matching skills/plugins (" << matches.size() << " of " << skills_copy.size()
        << " installed — call load_skill(name=\"<exact_name>\") to load full instructions):\n";
    const size_t cap = std::min<size_t>(matches.size(), 40);
    for (size_t i = 0; i < cap; ++i) {
        const auto* sk = matches[i];
        std::string desc = sk->description;
        if (desc.size() > 140) desc = desc.substr(0, 137) + "...";
        oss << "- " << sk->name << " [" << sk->source << "]: " << desc << "\n";
    }
    if (matches.size() > cap) {
        oss << "... (+" << (matches.size() - cap) << " more; refine query)\n";
    }
    tr.exit_code = 0;
    tr.output = oss.str();
    return tr;
}

} // namespace wh
