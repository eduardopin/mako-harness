#include "harness/agenfk.hpp"

#include <cctype>
#include <filesystem>
#include <sstream>

namespace wh {

namespace {

std::string trim_str(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string truncate_clean(const std::string& s, size_t max_chars) {
    const std::string t = trim_str(s);
    if (t.size() <= max_chars) return t;
    if (max_chars <= 3) return t.substr(0, max_chars);
    return t.substr(0, max_chars - 3) + "...";
}

std::string first_nonempty_str(const Json& obj,
                               const char* k1,
                               const char* k2 = nullptr,
                               const char* k3 = nullptr) {
    if (!obj.is_object()) return {};
    if (k1 != nullptr && obj.has(k1) && obj.get(k1).is_string()) {
        std::string v = obj.get(k1).as_str();
        if (!v.empty()) return v;
    }
    if (k2 != nullptr && obj.has(k2) && obj.get(k2).is_string()) {
        std::string v = obj.get(k2).as_str();
        if (!v.empty()) return v;
    }
    if (k3 != nullptr && obj.has(k3) && obj.get(k3).is_string()) {
        std::string v = obj.get(k3).as_str();
        if (!v.empty()) return v;
    }
    return {};
}

std::string extract_jira_item(const Json& obj) {
    if (!obj.is_object()) return {};
    const char* keys[] = {"jiraItem", "jira_item"};
    for (const char* k : keys) {
        if (!obj.has(k)) continue;
        const Json& v = obj.get(k);
        if (v.is_string()) {
            if (!v.as_str().empty()) return v.as_str();
        } else if (v.is_object()) {
            std::string key = first_nonempty_str(v, "key", "id");
            if (!key.empty()) return key;
        }
    }
    return {};
}

bool try_parse_json_output(const std::string& raw, Json& out) {
    const std::string t = trim_str(raw);
    if (t.empty()) return false;
    if (Json::try_parse(t, out)) return true;

    const size_t first_arr = t.find('[');
    const size_t first_obj = t.find('{');
    size_t start = std::string::npos;
    char close_ch = '\0';
    if (first_arr != std::string::npos && (first_obj == std::string::npos || first_arr < first_obj)) {
        start = first_arr;
        close_ch = ']';
    } else if (first_obj != std::string::npos) {
        start = first_obj;
        close_ch = '}';
    }
    if (start == std::string::npos) return false;
    const size_t end = t.rfind(close_ch);
    if (end == std::string::npos || end <= start) return false;
    return Json::try_parse(t.substr(start, end - start + 1), out);
}

} // namespace

namespace agenfk_detail {

bool is_forbidden_status_mutation(const std::vector<std::string>& args) {
    bool has_update = false;
    bool has_status = false;
    for (const auto& a : args) {
        if (a == "update") has_update = true;
        if (a == "--status" || a == "-s" || a.rfind("--status=", 0) == 0) has_status = true;
    }
    return has_update && has_status;
}

} // namespace agenfk_detail

std::string build_card_prompt(const AgenFkItem& item,
                              const std::string& gatekeeper_output) {
    const std::string short_ref = !item.short_id.empty()
                                      ? item.short_id
                                      : (item.id.size() > 8 ? item.id.substr(0, 8) : item.id);
    const std::string type_label = item.type.empty() ? "ITEM" : item.type;

    std::ostringstream oss;
    oss << "[AgenFK " << type_label;
    if (!short_ref.empty()) {
        oss << " " << short_ref;
    }
    oss << "] " << (item.title.empty() ? "(untitled)" : item.title) << "\n";

    oss << "ID: " << (item.id.empty() ? "-" : item.id)
        << " | Status: " << (item.status.empty() ? "UNKNOWN" : item.status);
    if (!item.branch_name.empty()) {
        oss << " | Branch: " << item.branch_name;
    }
    if (!item.jira_item.empty()) {
        oss << " | Jira: " << item.jira_item;
    }
    oss << "\n";

    const std::string desc = truncate_clean(item.description, 600);
    if (!desc.empty()) {
        oss << "Context: " << desc << "\n";
    }

    const std::string gk = truncate_clean(gatekeeper_output, 600);
    if (!gk.empty()) {
        oss << "Gatekeeper: " << gk << "\n";
    }

    oss << "Action: Work on this card following AgenFK workflow; advance only via "
           "`agenfk verify "
        << (item.id.empty() ? "<id>" : item.id)
        << " --evidence \"...\"` (never `update --status`).";
    return oss.str();
}

std::vector<std::pair<std::string, std::string>> scan_local_project_dirs(
    const std::string& root_dir) {
    std::vector<std::pair<std::string, std::string>> entries;
    const std::string resolved_root = root_dir.empty()
                                          ? expand_user_path("~/projects")
                                          : expand_user_path(root_dir);
    if (resolved_root.empty()) return entries;

    std::error_code ec;
    const std::filesystem::path root_path(resolved_root);
    if (!std::filesystem::exists(root_path, ec) || ec) return entries;
    if (!std::filesystem::is_directory(root_path, ec) || ec) return entries;

    std::filesystem::directory_iterator it(
        root_path,
        std::filesystem::directory_options::skip_permission_denied,
        ec);
    if (ec) return entries;

    const std::filesystem::directory_iterator end;
    for (; it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        const std::filesystem::path p = it->path();
        const std::string name = p.filename().string();
        if (name.empty() || name[0] == '.') continue;

        std::error_code dir_ec;
        if (!std::filesystem::is_directory(p, dir_ec) || dir_ec) continue;

        entries.emplace_back(name, p.string());
    }

    std::sort(entries.begin(), entries.end(),
              [](const std::pair<std::string, std::string>& a,
                 const std::pair<std::string, std::string>& b) {
                  if (a.first != b.first) return a.first < b.first;
                  return a.second < b.second;
              });
    return entries;
}

AgenFkClient::AgenFkClient()
    : binary_path_(find_executable_in_path("agenfk")),
      exec_fn_(nullptr),
      timeout_ms_(kDefaultTimeoutMs) {}

AgenFkClient::AgenFkClient(std::string binary_path,
                           ExecFn exec_fn,
                           int timeout_ms)
    : binary_path_(std::move(binary_path)),
      exec_fn_(std::move(exec_fn)),
      timeout_ms_(clamp_timeout(timeout_ms)) {}

bool AgenFkClient::is_available() const {
    if (binary_path_.empty()) return false;
    if (exec_fn_) return true;
    return !find_executable_in_path(binary_path_).empty();
}

std::vector<AgenFkProject> AgenFkClient::list_projects(std::string* err_out) const {
    clear_err(err_out);
    std::vector<AgenFkProject> out;

    const IsolatedProcessResult proc = exec_cli({"list-projects", "--json"}, ".");
    if (!check_proc_ok(proc, err_out)) return out;

    Json root;
    if (!try_parse_json_output(proc.stdout_data, root)) {
        set_err(err_out, "failed to parse JSON from `agenfk list-projects --json`");
        return out;
    }

    const Json* arr = nullptr;
    if (root.is_array()) {
        arr = &root;
    } else if (root.is_object()) {
        if (root.has("projects") && root.get("projects").is_array()) {
            arr = &root.get("projects");
        } else if (root.has("data") && root.get("data").is_array()) {
            arr = &root.get("data");
        }
    }
    if (arr == nullptr) {
        set_err(err_out, "unexpected JSON structure from `agenfk list-projects --json`");
        return out;
    }

    out.reserve(arr->as_arr().size());
    for (const Json& elem : arr->as_arr()) {
        if (!elem.is_object()) continue;
        AgenFkProject p;
        p.id             = first_nonempty_str(elem, "id");
        p.name           = first_nonempty_str(elem, "name");
        p.description    = first_nonempty_str(elem, "description");
        p.project_root   = first_nonempty_str(elem, "projectRoot", "project_root");
        p.verify_command = first_nonempty_str(elem, "verifyCommand", "verify_command");
        p.flow_id        = first_nonempty_str(elem, "flowId", "flow_id");
        if (!p.id.empty() || !p.name.empty()) {
            out.push_back(std::move(p));
        }
    }
    return out;
}

std::string AgenFkClient::current_project(const std::string& cwd, std::string* err_out) const {
    clear_err(err_out);
    const std::string target_cwd = cwd.empty() ? "." : cwd;
    const IsolatedProcessResult proc = exec_cli({"current-project"}, target_cwd);
    if (!check_proc_ok(proc, err_out)) return {};

    const std::string trimmed = trim_str(proc.stdout_data);
    if (trimmed.empty()) return {};

    std::istringstream iss(trimmed);
    std::string line;
    while (std::getline(iss, line)) {
        const std::string cleaned = trim_str(line);
        if (!cleaned.empty()) return cleaned;
    }
    return {};
}

std::vector<AgenFkItem> AgenFkClient::list_items(const std::string& project_id,
                                                 bool active_only,
                                                 std::string* err_out) const {
    clear_err(err_out);
    std::vector<AgenFkItem> out;

    std::vector<std::string> args = {"list"};
    if (!project_id.empty()) {
        args.push_back("--project");
        args.push_back(project_id);
    }
    if (active_only) {
        args.push_back("--active");
    }
    args.push_back("--json");

    const IsolatedProcessResult proc = exec_cli(args, ".");
    if (!check_proc_ok(proc, err_out)) return out;

    Json root;
    if (!try_parse_json_output(proc.stdout_data, root)) {
        set_err(err_out, "failed to parse JSON from `agenfk list --json`");
        return out;
    }

    const Json* arr = nullptr;
    if (root.is_array()) {
        arr = &root;
    } else if (root.is_object()) {
        if (root.has("items") && root.get("items").is_array()) {
            arr = &root.get("items");
        } else if (root.has("data") && root.get("data").is_array()) {
            arr = &root.get("data");
        }
    }
    if (arr == nullptr) {
        set_err(err_out, "unexpected JSON structure from `agenfk list --json`");
        return out;
    }

    out.reserve(arr->as_arr().size());
    for (const Json& elem : arr->as_arr()) {
        if (!elem.is_object()) continue;
        AgenFkItem item;
        item.id          = first_nonempty_str(elem, "id");
        item.short_id    = first_nonempty_str(elem, "shortId", "short_id");
        if (item.short_id.empty() && !item.id.empty()) {
            item.short_id = item.id.substr(0, std::min<size_t>(8, item.id.size()));
        }
        item.type        = first_nonempty_str(elem, "type");
        item.title       = first_nonempty_str(elem, "title");
        item.status      = first_nonempty_str(elem, "status");
        item.branch_name = first_nonempty_str(elem, "branchName", "branch_name", "branch");
        item.project_id  = first_nonempty_str(elem, "projectId", "project_id");
        item.description = first_nonempty_str(elem, "description");
        item.jira_item   = extract_jira_item(elem);
        if (!item.id.empty() || !item.title.empty()) {
            out.push_back(std::move(item));
        }
    }
    return out;
}

std::vector<AgenFkFlowStep> AgenFkClient::get_flow(const std::string& project_id,
                                                   std::string* err_out) const {
    clear_err(err_out);
    std::vector<AgenFkFlowStep> out;

    std::vector<std::string> args = {"flow", "show"};
    if (!project_id.empty()) {
        args.push_back("--project");
        args.push_back(project_id);
    }
    args.push_back("--json");

    const IsolatedProcessResult proc = exec_cli(args, ".");
    if (!check_proc_ok(proc, err_out)) return out;

    Json root;
    if (!try_parse_json_output(proc.stdout_data, root)) {
        set_err(err_out, "failed to parse JSON from `agenfk flow show --json`");
        return out;
    }

    const Json* steps = nullptr;
    if (root.is_array()) {
        steps = &root;
    } else if (root.is_object()) {
        if (root.has("steps") && root.get("steps").is_array()) {
            steps = &root.get("steps");
        } else if (root.has("flow") && root.get("flow").is_object() &&
                   root.get("flow").has("steps") && root.get("flow").get("steps").is_array()) {
            steps = &root.get("flow").get("steps");
        }
    }
    if (steps == nullptr) {
        set_err(err_out, "unexpected JSON structure from `agenfk flow show --json`");
        return out;
    }

    out.reserve(steps->as_arr().size());
    for (const Json& elem : steps->as_arr()) {
        if (!elem.is_object()) continue;
        AgenFkFlowStep st;
        st.name          = first_nonempty_str(elem, "name");
        st.label         = first_nonempty_str(elem, "label");
        if (st.label.empty()) st.label = st.name;
        st.exit_criteria = first_nonempty_str(elem, "exitCriteria", "exit_criteria");
        if (!st.name.empty() || !st.label.empty()) {
            out.push_back(std::move(st));
        }
    }
    return out;
}

AgenFkActionResult AgenFkClient::gatekeeper(const std::string& item_id,
                                            const std::string& intent,
                                            const std::string& cwd) const {
    if (intent.empty()) {
        return make_error_result("gatekeeper requires a non-empty intent");
    }
    std::vector<std::string> args = {"gatekeeper", "--intent", intent};
    if (!item_id.empty()) {
        args.push_back("--item-id");
        args.push_back(item_id);
    }
    return to_action_result(exec_cli(args, cwd.empty() ? "." : cwd));
}

AgenFkActionResult AgenFkClient::verify_item(const std::string& item_id,
                                             const std::string& evidence,
                                             const std::string& cwd) const {
    if (item_id.empty()) {
        return make_error_result("verify requires a non-empty item_id");
    }
    if (evidence.empty()) {
        return make_error_result("verify requires non-empty evidence");
    }
    std::vector<std::string> args = {"verify", item_id, "--evidence", evidence};
    return to_action_result(exec_cli(args, cwd.empty() ? "." : cwd));
}

AgenFkActionResult AgenFkClient::comment_item(const std::string& item_id,
                                              const std::string& text,
                                              const std::string& cwd) const {
    if (item_id.empty()) {
        return make_error_result("comment requires a non-empty item_id");
    }
    if (text.empty()) {
        return make_error_result("comment requires non-empty text");
    }
    std::vector<std::string> args = {"comment", item_id, text};
    return to_action_result(exec_cli(args, cwd.empty() ? "." : cwd));
}

AgenFkActionResult AgenFkClient::create_item(const std::string& project_id,
                                             const std::string& type,
                                             const std::string& title,
                                             const std::string& cwd) const {
    if (type.empty()) {
        return make_error_result("create requires a non-empty item type");
    }
    if (title.empty()) {
        return make_error_result("create requires a non-empty title");
    }
    std::vector<std::string> args = {"create", type, title};
    if (!project_id.empty()) {
        args.push_back("--project");
        args.push_back(project_id);
    }
    return to_action_result(exec_cli(args, cwd.empty() ? "." : cwd));
}

AgenFkActionResult AgenFkClient::open_ui(const std::string& item_id) const {
    std::vector<std::string> args = {"ui"};
    if (!item_id.empty()) {
        args.push_back("--open");
        args.push_back(item_id);
    }
    const int ui_timeout = std::min(timeout_ms_, kUiTimeoutMs);
    return to_action_result(exec_cli(args, ".", ui_timeout));
}

AgenFkActionResult AgenFkClient::make_error_result(const std::string& msg) {
    AgenFkActionResult res;
    res.ok = false;
    res.message = msg;
    res.exit_code = -1;
    return res;
}

IsolatedProcessResult AgenFkClient::exec_cli(const std::vector<std::string>& args,
                                             const std::string& cwd,
                                             int timeout_override_ms) const {
    IsolatedProcessResult res;
    if (agenfk_detail::is_forbidden_status_mutation(args)) {
        res.spawn_failed = true;
        res.exit_code = -1;
        res.error = "blocked: `agenfk update --status` is forbidden; use `agenfk verify --evidence`";
        return res;
    }
    if (!is_available()) {
        res.spawn_failed = true;
        res.exit_code = -1;
        res.error = "agenfk CLI binary not available";
        return res;
    }
    const int eff_timeout = clamp_timeout(timeout_override_ms > 0 ? timeout_override_ms : timeout_ms_);
    if (exec_fn_) {
        return exec_fn_(binary_path_, args, cwd, eff_timeout);
    }
    return run_process_isolated(binary_path_, args, cwd, {}, {}, "", nullptr, eff_timeout);
}

bool AgenFkClient::check_proc_ok(const IsolatedProcessResult& proc, std::string* err_out) {
    if (proc.spawn_failed) {
        set_err(err_out, proc.error.empty() ? "failed to spawn agenfk CLI" : proc.error);
        return false;
    }
    if (proc.timed_out) {
        set_err(err_out, proc.error.empty() ? "agenfk CLI timed out" : proc.error);
        return false;
    }
    if (proc.exit_code != 0) {
        const std::string err_txt = trim_str(proc.stderr_data);
        const std::string out_txt = trim_str(proc.stdout_data);
        if (!err_txt.empty()) {
            set_err(err_out, err_txt);
        } else if (!out_txt.empty()) {
            set_err(err_out, out_txt);
        } else {
            set_err(err_out, "agenfk exited with code " + std::to_string(proc.exit_code));
        }
        return false;
    }
    return true;
}

AgenFkActionResult AgenFkClient::to_action_result(const IsolatedProcessResult& proc) {
    AgenFkActionResult res;
    res.exit_code = proc.exit_code;
    res.raw_stdout = proc.stdout_data;
    if (proc.spawn_failed || proc.timed_out) {
        res.ok = false;
        res.message = proc.error.empty() ? "agenfk CLI execution failed" : proc.error;
        return res;
    }
    if (proc.exit_code != 0) {
        res.ok = false;
        const std::string err_txt = trim_str(proc.stderr_data);
        const std::string out_txt = trim_str(proc.stdout_data);
        if (!err_txt.empty()) {
            res.message = err_txt;
        } else if (!out_txt.empty()) {
            res.message = out_txt;
        } else {
            res.message = "agenfk exited with code " + std::to_string(proc.exit_code);
        }
        return res;
    }
    res.ok = true;
    const std::string out_txt = trim_str(proc.stdout_data);
    res.message = out_txt.empty() ? "ok" : out_txt;
    return res;
}

} // namespace wh
