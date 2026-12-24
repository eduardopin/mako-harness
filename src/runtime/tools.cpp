#include "tools_internal.hpp"
#include "harness/sandbox_otel.hpp"
#include "harness/shell_safety.hpp"

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <sstream>

namespace wh {

using namespace tools_detail;

namespace {

std::string pick_nonempty_str_arg(const Json& args,
                                  std::initializer_list<const char*> keys,
                                  const std::string& def = "") {
    if (!args.is_object()) return def;
    for (const char* k : keys) {
        if (args.has(k) && args.get(k).is_string()) {
            const std::string v = args.get(k).as_str();
            if (!v.empty()) return v;
        }
    }
    return def;
}

bool try_pick_str_arg(const Json& args,
                      std::initializer_list<const char*> keys,
                      std::string& out) {
    if (!args.is_object()) return false;
    for (const char* k : keys) {
        if (args.has(k) && args.get(k).is_string()) {
            out = args.get(k).as_str();
            return true;
        }
    }
    return false;
}

const char* lsp_severity_label(int severity) {
    switch (severity) {
        case 1: return "error";
        case 2: return "warning";
        case 3: return "info";
        case 4: return "hint";
        default: return "error";
    }
}

} // namespace

ToolResult ToolRegistry::execute(const ToolCall& call,
                                 const SafetyPolicy* policy,
                                 const HookRunner* hooks,
                                 bool preview_edits,
                                 FileDiff* out_diff,
                                 const ApprovalFn* approval_fn,
                                 std::set<std::string>* session_approved_tools,
                                 AgentExecutionMode exec_mode,
                                 std::chrono::steady_clock::time_point deadline) const {
    ToolResult tr;
    tr.call_id = call.id;
    tr.name = call.name;

    Json args = Json::object();
    if (!call.arguments_json.empty()) {
        if (call.arguments_json.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0 ||
            !Json::try_parse(call.arguments_json, args) || !args.is_object()) {
            tr.exit_code = 1;
            tr.output = "Error: Invalid/truncated tool arguments JSON. Tool call arguments for '" +
                        call.name +
                        "' were truncated or invalid JSON (increase conciseness or split edits into smaller chunks). Please retry.";
            return tr;
        }
    }

    // Hooks may only replace arguments. Keep the original tool identity and call ID.
    using Clock = std::chrono::steady_clock;
    auto remaining_ms = [&] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    };
    HookOutcome pre;
    if (hooks) {
        if (remaining_ms() <= 0) {
            tr.exit_code = 124;
            tr.output = "wall_exceeded";
            return tr;
        }
        pre = hooks->run_pre_tool(call.name, args, std::clamp<int64_t>(remaining_ms(), 1, 10000));
        if (pre.action == HookAction::Block) {
            tr.exit_code = pre.exit_code ? pre.exit_code : 2;
            tr.output = "Blocked by pre_tool hook: " + pre.reason;
            return tr;
        }
    }
    const bool rewritten = !pre.rewritten_args_json.empty();
    if (rewritten && (!Json::try_parse(pre.rewritten_args_json, args) || !args.is_object())) {
        tr.exit_code = 2;
        tr.output = "Invalid pre_tool rewrite";
        return tr;
    }

    // Extract canonical path & command target with LLM parameter alias resilience.
    std::string target_path;
    std::string cmd_arg;
    if (args.is_object()) {
        if (call.name == "list_files" || call.name == "grep_search") {
            target_path = pick_nonempty_str_arg(args, {"dir", "path"}, ".");
        } else if (call.name == "run_command") {
            cmd_arg = pick_nonempty_str_arg(args, {"cmd", "command"});
        } else {
            target_path = pick_nonempty_str_arg(args, {"path", "file_path", "file", "dir"});
        }
    }
    const std::string target_summary =
        (call.name == "run_command") ? cmd_arg : (target_path.empty() ? call.name : target_path);

    const bool has_approval_fn     = (approval_fn != nullptr && static_cast<bool>(*approval_fn));
    const bool is_lsp_tool         = is_lsp_read_only_tool(call.name);
    const bool is_read_only        = SecurityModePolicy::is_read_only_tool(call.name) || is_lsp_tool;
    const bool is_mutating_or_exec = !is_read_only;
    auto is_session_approved = [&]() -> bool {
        return session_approved_tools != nullptr && session_approved_tools->count(call.name) > 0;
    };

    // Hard security boundary: mutating/exec and LSP tools escaping workspace are NEVER bypassable.
    if ((rewritten || is_mutating_or_exec || is_lsp_tool) && !target_path.empty() &&
        !SafetyPolicy::is_path_within_workspace(workspace_dir_, target_path)) {
        tr.exit_code = 2;
        tr.output = "Blocked: path escapes workspace: " + target_path;
        return tr;
    }

    const auto rule = policy_rules_.evaluate(call.name, target_path, cmd_arg);
    if (rule == PolicyDecision::Deny || cmd_arg.find('\0') != std::string::npos) {
        tr.exit_code = 2;
        tr.output = "Blocked by policy: " + call.name;
        return tr;
    }

    bool user_approved_this_call = false;
    auto ask_interactive = [&](const std::string& reason,
                               const std::string& mode_label,
                               bool allow_session_skip,
                               bool force_prompt = false) -> bool {
        if (!force_prompt && user_approved_this_call) return true;
        if (!force_prompt && !rewritten && rule != PolicyDecision::Ask && allow_session_skip && is_session_approved()) {
            user_approved_this_call = true;
            return true;
        }
        if (!has_approval_fn) return false;
        ApprovalRequest req;
        req.tool_name      = call.name;
        req.target         = target_summary;
        req.arguments_json = rewritten ? pre.rewritten_args_json : call.arguments_json;
        req.reason         = reason;
        req.mode_label     = mode_label;
        req.tool_call_id   = call.id;
        const ApprovalDecision dec = (*approval_fn)(req);
        if (dec == ApprovalDecision::AllowSessionTool) {
            if (session_approved_tools != nullptr) {
                session_approved_tools->insert(call.name);
            }
            user_approved_this_call = true;
            return true;
        }
        if (dec == ApprovalDecision::AllowOnce) {
            user_approved_this_call = true;
            return true;
        }
        return false;
    };

    // C1 & P2-C2: Enforce --restricted / --safe-mode SecurityModePolicy BEFORE running any tool.
    if (security_mode_ != SecurityMode::Standard) {
        if (is_lsp_tool) {
            const std::string lsp_lang_hint =
                (call.name == "lsp_symbols") ? pick_nonempty_str_arg(args, {"language", "language_id"})
                                             : std::string{};
            const bool lsp_already_running =
                (lsp_manager_ != nullptr &&
                 lsp_manager_->is_server_running_for_path(target_path, lsp_lang_hint));
            if (!lsp_already_running) {
                tr.exit_code = 2;
                tr.output = "Blocked in safe/restricted security mode (" +
                            std::string(security_mode_name(security_mode_)) +
                            "): spawning external LSP server is not permitted";
                return tr;
            }
        }
        const std::string sec_tool_name = is_lsp_tool ? std::string("read_file") : call.name;
        HookOutcome sec_out = SecurityModePolicy::evaluate_tool(
            security_mode_, sec_tool_name, target_path, workspace_dir_);
        if (sec_out.action == HookDecision::Block) {
            tr.exit_code = sec_out.exit_code ? sec_out.exit_code : 2;
            tr.output = "Blocked by security mode (" + std::string(security_mode_name(security_mode_)) +
                        "): " + sec_out.reason;
            return tr;
        }
        if (sec_out.action == HookDecision::Defer || sec_out.action == HookDecision::Ask) {
            if (has_approval_fn) {
                if (!ask_interactive(sec_out.reason, "SAFE-MODE", /*allow_session_skip=*/false)) {
                    tr.exit_code = 3;
                    tr.output = "Denied by user: " + sec_out.reason;
                    return tr;
                }
            } else {
                tr.exit_code = 3;
                tr.output = "Deferred (explicit approval required" +
                            (sec_out.ask_id.empty() ? std::string{} : (", ask_id=" + sec_out.ask_id)) +
                            "): " + sec_out.reason;
                return tr;
            }
        }
    }

    // P2-C2: Gate first LSP server spawn per workspace in Plan or ReadOnly mode.
    if (is_lsp_tool &&
        (exec_mode == AgentExecutionMode::Plan ||
         (policy != nullptr && policy->mode() == SafetyMode::ReadOnly))) {
        const std::string lsp_lang_hint =
            (call.name == "lsp_symbols") ? pick_nonempty_str_arg(args, {"language", "language_id"})
                                         : std::string{};
        const bool lsp_approved =
            (lsp_manager_ != nullptr &&
             (lsp_manager_->is_workspace_approved() ||
              lsp_manager_->is_server_running_for_path(target_path, lsp_lang_hint)));
        if (!lsp_approved) {
            const std::string reason = "Start sandboxed LSP server for workspace";
            const std::string mode_label =
                (exec_mode == AgentExecutionMode::Plan) ? "PLAN" : "READ-ONLY";
            if (has_approval_fn) {
                if (!ask_interactive(reason, mode_label, /*allow_session_skip=*/false,
                                     /*force_prompt=*/true)) {
                    tr.exit_code = 3;
                    tr.output = "Denied by user: " + reason;
                    return tr;
                }
                if (lsp_manager_) {
                    lsp_manager_->set_workspace_approved(true);
                }
            } else {
                tr.exit_code = 3;
                tr.output = "Approval required: " + reason;
                return tr;
            }
        }
    }

    // Execution Mode Gate (PLAN / MANUAL / AUTO).
    if (is_mutating_or_exec) {
        if (exec_mode == AgentExecutionMode::Plan) {
            const std::string reason = "Plan mode (read-only) requires approval for tool: " + call.name;
            if (has_approval_fn) {
                if (!ask_interactive(reason, "PLAN", /*allow_session_skip=*/false)) {
                    tr.exit_code = 3;
                    tr.output = "Denied by user: " + reason;
                    return tr;
                }
            } else {
                tr.exit_code = 3;
                tr.output = "Blocked in PLAN mode (read-only): " + call.name;
                return tr;
            }
        } else if (exec_mode == AgentExecutionMode::Manual) {
            if (has_approval_fn) {
                const std::string reason = "Manual mode requires approval for tool: " + call.name;
                if (!ask_interactive(reason, "MANUAL", /*allow_session_skip=*/true)) {
                    tr.exit_code = 3;
                    tr.output = "Denied by user: " + reason;
                    return tr;
                }
            }
        } else if (exec_mode == AgentExecutionMode::Auto) {
            if (call.name == "run_command" && is_destructive_shell_command(cmd_arg)) {
                // Fail closed, before the policy runs: AutoWorktree would allow every run_command.
                if (!has_approval_fn) {
                    tr.exit_code = 3;
                    tr.output = "Blocked dangerous shell command in headless AUTO mode (no interactive approver): " +
                                cmd_arg;
                    return tr;
                }
                const std::string reason = "Dangerous shell command requires approval in AUTO mode: " + cmd_arg;
                if (!ask_interactive(reason, "AUTO", /*allow_session_skip=*/false)) {
                    tr.exit_code = 3;
                    tr.output = "Denied by user: " + reason;
                    return tr;
                }
            }
        }
    }

    if (policy) {
        // Map extended tools to their canonical safety classes without altering hooks.cpp.
        std::string policy_tool = call.name;
        if (policy_tool == "read_file_hashline" || policy_tool == "tool_search" ||
            policy_tool == "load_skill" || is_lsp_tool) {
            policy_tool = "read_file";
        } else if (policy_tool == "edit_file_hashline" || policy_tool == "write_file") {
            policy_tool = "edit_file";
        }
        HookOutcome po = policy->check_tool(policy_tool, target_path);
        if (po.action != HookAction::Allow) {
            if (po.action == HookAction::Block) {
                tr.exit_code = 2;
                tr.output = "Blocked: " + po.reason;
                return tr;
            }

            const bool safe_auto_allowed =
                (exec_mode == AgentExecutionMode::Auto &&
                 po.action == HookAction::Ask &&
                 (SecurityModePolicy::is_workspace_edit_tool(call.name) ||
                  (call.name == "run_command" && !is_destructive_shell_command(cmd_arg))));

            if (!safe_auto_allowed && !user_approved_this_call) {
                if (has_approval_fn) {
                    const bool allow_sess = (exec_mode == AgentExecutionMode::Manual);
                    if (!ask_interactive(po.reason, execution_mode_name(exec_mode), allow_sess)) {
                        tr.exit_code = 3;
                        tr.output = "Denied by user: " + po.reason;
                        return tr;
                    }
                } else {
                    tr.exit_code = 3;
                    tr.output = "Needs approval: " + po.reason;
                    return tr;
                }
            }
        }
    }

    if (rule == PolicyDecision::Ask &&
        !ask_interactive("Explicit approval required by policy", "POLICY", false)) {
        tr.exit_code = 3;
        tr.output = "Denied or missing approval required by policy: " + call.name;
        return tr;
    }
    if (pre.action == HookAction::Defer || pre.action == HookAction::Ask) {
        const auto reason = pre.reason.empty() ? "PreToolUse hook requires approval for: " + call.name : pre.reason;
        if (!ask_interactive(reason, execution_mode_name(exec_mode), false, true)) {
            tr.exit_code = has_approval_fn ? 3 : (pre.exit_code ? pre.exit_code : 2);
            tr.output = "Blocked by pre_tool hook: " + reason;
            return tr;
        }
    }
    if (remaining_ms() <= 0) {
        tr.exit_code = 124;
        tr.output = "wall_exceeded";
        return tr;
    }

    if (call.name == "read_file") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        tr = read_file(fpath,
                       static_cast<int>(args.get("start_line").as_int(1)),
                       static_cast<int>(args.get("end_line").as_int(-1)));
    } else if (call.name == "read_file_hashline") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        tr = read_file_hashline(fpath,
                                static_cast<int>(args.get("start_line").as_int(1)),
                                static_cast<int>(args.get("end_line").as_int(-1)));
    } else if (call.name == "write_file") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        tr.name = "write_file";
        tr.command_hint = "write_file " + fpath;
        std::string content;
        if (!try_pick_str_arg(args, {"content", "contents", "text"}, content)) {
            tr.exit_code = 1;
            tr.output = "Error: write_file requires string parameter 'content'";
        } else {
            auto er = write_file(fpath, content, preview_edits);
            if (!er.ok) {
                tr.exit_code = 1;
                tr.output = "Error: " + er.error;
            } else {
                if (out_diff) *out_diff = er.diff;
                tr.exit_code = 0;
                std::ostringstream oss;
                oss << (er.applied ? "Wrote" : "Preview write for") << " " << er.diff.path
                    << " (+" << er.diff.added << " -" << er.diff.removed << ", "
                    << er.diff.hunks.size() << " hunks)\n";
                for (const auto& h : er.diff.hunks) {
                    oss << h.header << "\n";
                    for (const auto& l : h.lines) oss << l << "\n";
                }
                tr.output = oss.str();
            }
        }
    } else if (call.name == "edit_file_hashline") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        tr.name = "edit_file_hashline";
        tr.command_hint = "edit_file_hashline " + fpath;
        std::vector<HashlineEditOp> ops;
        std::string parse_err;
        if (args.has("edits") && args.get("edits").is_array()) {
            for (const auto& je : args.get("edits").as_arr()) {
                if (!je.is_object()) {
                    parse_err = "edit_file_hashline edit entry must be a JSON object";
                    break;
                }
                HashlineEditOp op;
                std::string kind_s = "replace_range";
                if (je.has("op")) {
                    if (!je.get("op").is_string()) {
                        parse_err = "edit_file_hashline 'op' must be a string (replace, replace_range, insert_after, delete_range)";
                        break;
                    }
                    kind_s = je.get("op").as_str();
                }
                if (kind_s == "replace" || kind_s == "replace_range") {
                    op.kind = HashlineOpKind::ReplaceRange;
                } else if (kind_s == "insert_after") {
                    op.kind = HashlineOpKind::InsertAfter;
                } else if (kind_s == "delete_range") {
                    op.kind = HashlineOpKind::DeleteRange;
                } else {
                    parse_err = "edit_file_hashline unknown op '" + kind_s +
                                "' (allowed: replace, replace_range, insert_after, delete_range)";
                    break;
                }

                op.start_ref = je.get("start").as_str();
                if (op.start_ref.empty()) op.start_ref = je.get("start_ref").as_str();
                if (op.start_ref.empty()) op.start_ref = je.get("anchor").as_str();

                op.end_ref = je.get("end").as_str();
                if (op.end_ref.empty()) op.end_ref = je.get("end_ref").as_str();

                if (op.kind == HashlineOpKind::ReplaceRange || op.kind == HashlineOpKind::InsertAfter) {
                    if (!try_pick_str_arg(je, {"content", "new_text"}, op.new_text)) {
                        parse_err = "edit_file_hashline requires string parameter 'content' for op '" + kind_s + "'";
                        break;
                    }
                } else {
                    (void)try_pick_str_arg(je, {"content", "new_text"}, op.new_text);
                }

                op.expected_range_sha12 = je.get("range_sha12").as_str();
                if (op.expected_range_sha12.empty()) {
                    op.expected_range_sha12 = je.get("expected_range_sha12").as_str();
                }
                ops.push_back(std::move(op));
            }
        }
        if (!parse_err.empty()) {
            tr.exit_code = 1;
            tr.output = "Error: " + parse_err;
        } else {
            std::string exp_sha12 = args.get("expected_sha12").as_str();
            if (exp_sha12.empty()) exp_sha12 = args.get("expected_file_sha12").as_str();
            if (exp_sha12.empty()) exp_sha12 = args.get("sha12").as_str();
            auto er = edit_file_hashline(fpath, ops, preview_edits, exp_sha12);
            if (!er.ok) {
                tr.exit_code = 1;
                tr.output = "Error: " + er.error;
            } else {
                if (out_diff) *out_diff = er.diff;
                tr.exit_code = 0;
                std::ostringstream oss;
                oss << (er.applied ? "Applied" : "Preview") << " hashline diff for " << er.diff.path
                    << " (+" << er.diff.added << " -" << er.diff.removed << ", "
                    << er.diff.hunks.size() << " hunks)\n";
                for (const auto& h : er.diff.hunks) {
                    oss << h.header << "\n";
                    for (const auto& l : h.lines) oss << l << "\n";
                }
                tr.output = oss.str();
            }
        }
    } else if (call.name == "tool_search") {
        tr = tool_search(pick_nonempty_str_arg(args, {"query", "pattern"}));
    } else if (call.name == "load_skill") {
        tr = load_skill(pick_nonempty_str_arg(args, {"name", "skill", "query"}));
    } else if (call.name == "edit_file") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        tr.name = "edit_file";
        tr.command_hint = "edit_file " + fpath;
        std::string tgt;
        const bool has_tgt = try_pick_str_arg(args, {"target", "old_text", "old_string", "old_str"}, tgt);
        std::string repl;
        const bool has_repl = try_pick_str_arg(args, {"replacement", "new_text", "new_string", "new_str"}, repl);
        if (!has_tgt || tgt.empty()) {
            tr.exit_code = 1;
            tr.output = "Error: edit_file requires non-empty string parameter 'target'";
        } else if (!has_repl) {
            tr.exit_code = 1;
            tr.output = "Error: edit_file requires string parameter 'replacement'";
        } else {
            auto er = edit_file(fpath, tgt, repl, preview_edits);
            if (!er.ok) {
                tr.exit_code = 1;
                tr.output = "Error: " + er.error;
            } else {
                if (out_diff) *out_diff = er.diff;
                tr.exit_code = 0;
                std::ostringstream oss;
                oss << (er.applied ? "Applied" : "Preview") << " diff for " << er.diff.path
                    << " (+" << er.diff.added << " -" << er.diff.removed << ", "
                    << er.diff.hunks.size() << " hunks)\n";
                for (const auto& h : er.diff.hunks) {
                    oss << h.header << "\n";
                    for (const auto& l : h.lines) oss << l << "\n";
                }
                tr.output = oss.str();
            }
        }
    } else if (call.name == "list_files") {
        const std::string dir = pick_nonempty_str_arg(args, {"dir", "path"}, ".");
        tr = list_files(dir, static_cast<int>(args.get("max_entries").as_int(200)));
    } else if (call.name == "grep_search") {
        const std::string pat = pick_nonempty_str_arg(args, {"pattern", "query"});
        const std::string dir = pick_nonempty_str_arg(args, {"dir", "path"}, ".");
        tr = grep_search(pat, dir);
    } else if (call.name == "run_command") {
        auto timeout = args.get("timeout_ms").as_int(30000);
        if (deadline != Clock::time_point::max())
            timeout = std::clamp<int64_t>(timeout > 0 ? timeout : 30000, 1, std::max<int64_t>(1, remaining_ms()));
        tr = run_command(cmd_arg, static_cast<int>(timeout));
    } else if (call.name == "lsp_diagnostics") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        tr.command_hint = "lsp_diagnostics " + fpath;
        if (fpath.empty()) {
            tr.exit_code = 1;
            tr.output = "Error: lsp_diagnostics requires 'path'";
        } else if (!SafetyPolicy::is_path_within_workspace(workspace_dir_, fpath)) {
            tr.exit_code = 2;
            tr.output = "Error: path escapes workspace: " + fpath;
        } else if (!lsp_manager_) {
            tr.exit_code = 1;
            tr.output = "Error: LSP manager is not attached";
        } else {
            std::vector<LspDiagnostic> diags;
            std::string lerr;
            const int raw_tmo = args.has("timeout_ms") && args.get("timeout_ms").is_number()
                                    ? static_cast<int>(args.get("timeout_ms").as_int(3000))
                                    : 3000;
            const int tmo = std::clamp(raw_tmo, 500, 60000);
            if (!lsp_manager_->get_diagnostics(fpath, diags, tmo, &lerr)) {
                tr.exit_code = 1;
                tr.output = "LSP error: " + lerr;
            } else {
                tr.exit_code = 0;
                if (diags.empty()) {
                    if (!lerr.empty()) {
                        tr.output = lerr + "\n";
                    } else {
                        tr.output = "No diagnostics for " + fpath + ".\n";
                    }
                } else {
                    std::ostringstream oss;
                    constexpr size_t kMaxDiagItems = 100u;
                    constexpr size_t kMaxOutBytes  = 16384u;
                    size_t shown = 0;
                    for (const auto& d : diags) {
                        if (shown >= kMaxDiagItems || oss.str().size() >= kMaxOutBytes) {
                            oss << "... (" << (diags.size() - shown) << " more diagnostics)\n";
                            break;
                        }
                        oss << d.rel_path << ":" << d.line << ":" << d.col
                            << " [" << lsp_severity_label(d.severity) << "]";
                        if (!d.source.empty()) oss << " (" << d.source << ")";
                        oss << ": " << one_line_summary(d.message, 240) << "\n";
                        ++shown;
                    }
                    tr.output = oss.str();
                }
            }
        }
    } else if (call.name == "lsp_definition") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        const int line = static_cast<int>(args.get("line").as_int(0));
        const int col  = static_cast<int>(args.get("col").as_int(
                             args.has("column") ? args.get("column").as_int(0) : 0));
        tr.command_hint = "lsp_definition " + fpath + ":" + std::to_string(line) + ":" + std::to_string(col);
        if (fpath.empty() || line < 1 || col < 1) {
            tr.exit_code = 1;
            tr.output = "Error: lsp_definition requires 'path', 1-based 'line' (>=1), and 1-based 'col' (>=1)";
        } else if (!SafetyPolicy::is_path_within_workspace(workspace_dir_, fpath)) {
            tr.exit_code = 2;
            tr.output = "Error: path escapes workspace: " + fpath;
        } else if (!lsp_manager_) {
            tr.exit_code = 1;
            tr.output = "Error: LSP manager is not attached";
        } else {
            std::vector<LspLocation> locs;
            std::string lerr;
            const int raw_tmo = args.has("timeout_ms") && args.get("timeout_ms").is_number()
                                    ? static_cast<int>(args.get("timeout_ms").as_int(3000))
                                    : 3000;
            const int tmo = std::clamp(raw_tmo, 500, 60000);
            if (!lsp_manager_->goto_definition(fpath, line, col, locs, tmo, &lerr)) {
                tr.exit_code = 1;
                tr.output = "LSP error: " + lerr;
            } else {
                tr.exit_code = 0;
                if (locs.empty()) {
                    tr.output = "No definition found at " + fpath + ":" +
                                std::to_string(line) + ":" + std::to_string(col) + ".\n";
                } else {
                    std::ostringstream oss;
                    constexpr size_t kMaxLocs = 50u;
                    size_t shown = 0;
                    for (const auto& loc : locs) {
                        if (shown >= kMaxLocs) {
                            oss << "... (" << (locs.size() - shown) << " more locations)\n";
                            break;
                        }
                        oss << loc.rel_path << ":" << loc.line << ":" << loc.col << "\n";
                        ++shown;
                    }
                    tr.output = oss.str();
                }
            }
        }
    } else if (call.name == "lsp_symbols") {
        const std::string fpath = pick_nonempty_str_arg(args, {"path", "file_path", "file"});
        const std::string query = pick_nonempty_str_arg(args, {"query", "pattern"});
        const std::string lang  = pick_nonempty_str_arg(args, {"language", "language_id"});
        tr.command_hint = fpath.empty() ? ("lsp_symbols " + query) : ("lsp_symbols " + fpath);
        if (!fpath.empty() && !SafetyPolicy::is_path_within_workspace(workspace_dir_, fpath)) {
            tr.exit_code = 2;
            tr.output = "Error: path escapes workspace: " + fpath;
        } else if (!lsp_manager_) {
            tr.exit_code = 1;
            tr.output = "Error: LSP manager is not attached";
        } else {
            std::vector<LspSymbol> syms;
            std::string lerr;
            const int raw_tmo = args.has("timeout_ms") && args.get("timeout_ms").is_number()
                                    ? static_cast<int>(args.get("timeout_ms").as_int(3000))
                                    : 3000;
            const int tmo = std::clamp(raw_tmo, 500, 60000);
            const bool ok = !fpath.empty()
                                ? lsp_manager_->document_symbols(fpath, syms, tmo, &lerr)
                                : lsp_manager_->workspace_symbols(query, syms, lang, tmo, &lerr);
            if (!ok) {
                tr.exit_code = 1;
                tr.output = "LSP error: " + lerr;
            } else {
                tr.exit_code = 0;
                if (syms.empty()) {
                    tr.output = "No symbols found.\n";
                } else {
                    std::ostringstream oss;
                    constexpr size_t kMaxSyms     = 150u;
                    constexpr size_t kMaxOutBytes = 16384u;
                    size_t shown = 0;
                    for (const auto& s : syms) {
                        if (shown >= kMaxSyms || oss.str().size() >= kMaxOutBytes) {
                            oss << "... (" << (syms.size() - shown) << " more symbols)\n";
                            break;
                        }
                        oss << "[" << s.kind << "] " << s.name;
                        if (!s.rel_path.empty()) {
                            oss << " — " << s.rel_path << ":" << s.line << ":" << s.col;
                        } else if (s.line > 0) {
                            oss << " — :" << s.line << ":" << s.col;
                        }
                        oss << "\n";
                        ++shown;
                    }
                    tr.output = oss.str();
                }
            }
        }
    } else {
        bool dispatched = false;
        if (mcp_manager_ && call.name.rfind("mcp__", 0) == 0) {
            std::string mcp_out, mcp_err;
            bool is_err = false;
            const bool ok = mcp_manager_->invoke(call.name, args, mcp_out, is_err, 30000, &mcp_err);
            tr.command_hint = call.name;
            tr.exit_code    = (ok && !is_err) ? 0 : 1;
            tr.output       = ok ? mcp_out : ("MCP error: " + mcp_err);
            dispatched      = true;
        }
        if (!dispatched) {
            for (const auto& [srv, client] : mcp_clients_) {
                (void)srv;
                if (client && client->has_tool(call.name)) {
                    std::string mcp_out, mcp_err;
                    bool is_err = false;
                    bool ok = client->call_tool(call.name, args, mcp_out, is_err, mcp_err);
                    tr.exit_code = (ok && !is_err) ? 0 : 1;
                    tr.output = ok ? mcp_out : ("MCP error: " + mcp_err);
                    dispatched = true;
                    break;
                }
            }
        }
        if (!dispatched) {
            tr.exit_code = 1;
            tr.output = "Error: unknown tool: " + call.name;
        }
    }

    tr.call_id = call.id;
    if (hooks && remaining_ms() > 0) {
        (void)hooks->run_post_tool(call.name, tr, std::clamp<int64_t>(remaining_ms(), 1, 10000));
    }
    return tr;
}

} // namespace wh
