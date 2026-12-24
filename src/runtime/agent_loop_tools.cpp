#include "agent_loop_internal.hpp"
#include "harness/speculative_reads.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <future>
#include <mutex>
#include <sstream>

namespace wh {

using namespace agent_detail;

bool AgentEngine::execute_tool_batch(
    const std::vector<ToolCall>& acc_calls, const TurnCallbacks& cb,
    bool preview_edits, bool round_truncated, TurnResult& res, SpeculativeReadPool& reads,
    const std::function<void(const std::string&)>& emit_live_tool_stats,
    const std::function<void(const ToolCall&, ToolResult&, const FileDiff&, bool)>& finalize_tool_result) {
    // Execute requested tools with role governance + safety policy + Context Mode compression.
    // Contiguous runs of pure read-only tools execute concurrently (bounded to 4 threads) while
    // preserving exact original acc_calls order in history_ and metrics; all mutating tools run
    // strictly sequentially.
    const ToolRegistry::ApprovalFn* approval_ptr =
        cb.on_approval_request ? &cb.on_approval_request : nullptr;

    auto is_truncated_or_invalid_args = [&](const std::string& raw) -> bool {
        if (raw.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0) return true;
        if (round_truncated) return true;
        if (raw.empty()) return false;
        Json parsed_args;
        return !Json::try_parse(raw, parsed_args) || !parsed_args.is_object();
    };

    using Clock = std::chrono::steady_clock;
    const auto deadline = cb.budget ? cb.budget->deadline : Clock::time_point::max();
    if (hooks_.has_pre_tool_hooks()) reads.discard();
    reads.finish(acc_calls);
    size_t call_idx = 0;
    while (call_idx < acc_calls.size()) {
        if (Clock::now() >= deadline) {
            res.ok = false;
            res.error = "wall_exceeded";
            res.stop_reason = TurnStopReason::BudgetExceeded;
            res.cockpit = cockpit_.snapshot();
            return false;
        }
        if (cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed)) {
            res.ok = false;
            res.error = "Cancelled by user";
            res.cockpit = cockpit_.snapshot();
            return false;
        }

        // Commit only the matching prefix, using the ordinary ordered result path.
        const auto& current = acc_calls[call_idx];
        if (auto result = reads.take(call_idx, current)) {
            emit_live_tool_stats(current.name);
            ++res.tool_calls_executed;
            ++res.speculative_reads_executed;
            cockpit_.record_tool_call(current.name, current.arguments_json);
            if (cb.on_tool_start) cb.on_tool_start(current);
            // As in ToolRegistry, rejected calls never dispatch a post-tool hook.
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
            if (!result->command_hint.empty() && remaining.count() > 0)
                (void)hooks_.run_post_tool(current.name, *result, std::min<int64_t>(10000, remaining.count()));
            finalize_tool_result(current, *result, {}, false);
            ++call_idx;
            continue;
        }

        // Detect contiguous run of pure read-only tool calls eligible for parallel execution.
        size_t run_end = call_idx;
        if (deadline == Clock::time_point::max() && acc_calls.size() > 1) {
            while (run_end < acc_calls.size() &&
                   is_parallel_read_only_tool(acc_calls[run_end].name)) {
                ++run_end;
            }
        }
        const size_t run_len = run_end - call_idx;

        if (run_len >= 2) {
            // Announce start & record tool calls deterministically on main thread before spawning workers
            for (size_t i = call_idx; i < run_end; ++i) {
                const auto& tc = acc_calls[i];
                emit_live_tool_stats(tc.name);
                ++res.tool_calls_executed;
                cockpit_.record_tool_call(tc.name, tc.arguments_json);
                if (cb.on_tool_start) cb.on_tool_start(tc);
            }

            std::vector<ToolResult> batch_results(run_len);
            std::atomic<size_t> next_slot{0};
            std::mutex cb_mu;

            ToolRegistry::ApprovalFn locked_approval;
            const ToolRegistry::ApprovalFn* worker_approval_ptr = nullptr;
            if (approval_ptr != nullptr) {
                locked_approval = [&](const ApprovalRequest& req) -> ApprovalDecision {
                    std::lock_guard<std::mutex> lk(cb_mu);
                    return (*approval_ptr)(req);
                };
                worker_approval_ptr = &locked_approval;
            }

            const size_t worker_count = std::min<size_t>(run_len, 4);
            std::vector<std::future<void>> futures;
            futures.reserve(worker_count);

            for (size_t w = 0; w < worker_count; ++w) {
                futures.push_back(std::async(std::launch::async, [&]() {
                    while (true) {
                        if (cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed)) {
                            break;
                        }
                        const size_t slot = next_slot.fetch_add(1, std::memory_order_relaxed);
                        if (slot >= run_len) break;

                        const ToolCall& tc = acc_calls[call_idx + slot];
                        ToolResult tr;
                        tr.call_id = tc.id;
                        tr.name    = tc.name;

                        auto rdec = check_role_tool_permission(governance_.role, tc.name);
                        if (is_truncated_or_invalid_args(tc.arguments_json)) {
                            tr.exit_code = 1;
                            tr.output = "Error: Invalid/truncated tool arguments JSON. Tool call arguments for '" +
                                        tc.name +
                                        "' were truncated or invalid JSON (increase conciseness or split edits into smaller chunks). Please retry.";
                        } else if (!rdec.allowed) {
                            tr.exit_code = 1;
                            tr.output = "[governance] " + rdec.reason;
                        } else if (tc.name == "memory_recall") {
                            Json args_j = Json::object();
                            if (!tc.arguments_json.empty() &&
                                (!Json::try_parse(tc.arguments_json, args_j) || !args_j.is_object())) {
                                tr.exit_code = 1;
                                tr.output = "Error: Invalid/truncated tool arguments JSON";
                            } else {
                                tr.output = memory_.execute_memory_tool(tc.name, args_j, cfg_.model_name, "");
                                Json res_j;
                                bool ok_mem = Json::try_parse(tr.output, res_j) && res_j.get("ok").as_bool(true);
                                tr.exit_code = ok_mem ? 0 : 1;
                            }
                        } else if (tc.name == "read_artifact") {
                            Json args = Json::object();
                            if (!tc.arguments_json.empty() &&
                                (!Json::try_parse(tc.arguments_json, args) || !args.is_object())) {
                                tr.exit_code = 1;
                                tr.output = "Error: Invalid/truncated tool arguments JSON";
                            } else {
                                std::string aid = args.get("id").as_str();
                                int s = static_cast<int>(args.get("start_line").as_int(1));
                                int e = static_cast<int>(args.get("end_line").as_int(200));
                                tr.output = compactor_.read_artifact(aid, s, e);
                                tr.exit_code = tr.output.empty() ? 1 : 0;
                            }
                        } else {
                            tr = tools_.execute(tc, &policy_, &hooks_, /*preview_edits=*/false, nullptr,
                                                worker_approval_ptr, nullptr, execution_mode_);
                        }
                        batch_results[slot] = std::move(tr);
                    }
                }));
            }

            for (auto& fut : futures) {
                fut.get();
            }

            if (cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed)) {
                res.ok = false;
                res.error = "Cancelled by user";
                res.cockpit = cockpit_.snapshot();
                return false;
            }

            // Append Role::Tool results and record metrics in EXACT original acc_calls order!
            const FileDiff empty_diff;
            for (size_t slot = 0; slot < run_len; ++slot) {
                finalize_tool_result(acc_calls[call_idx + slot], batch_results[slot], empty_diff, false);
            }

            call_idx = run_end;
            continue;
        }

        // Strictly sequential execution for mutating tools or single read-only calls.
        const auto& tc = acc_calls[call_idx];
        emit_live_tool_stats(tc.name);

        ++res.tool_calls_executed;
        cockpit_.record_tool_call(tc.name, tc.arguments_json);
        if (cb.on_tool_start) cb.on_tool_start(tc);
        ToolResult tr;
        FileDiff diff;
        bool has_diff = false;

        auto rdec = check_role_tool_permission(governance_.role, tc.name);
        if (is_truncated_or_invalid_args(tc.arguments_json)) {
            tr.call_id = tc.id;
            tr.name = tc.name;
            tr.exit_code = 1;
            tr.output = "Error: Invalid/truncated tool arguments JSON. Tool call arguments for '" +
                        tc.name +
                        "' were truncated or invalid JSON (increase conciseness or split edits into smaller chunks). Please retry.";
        } else if (!rdec.allowed) {
            tr.call_id = tc.id;
            tr.name = tc.name;
            tr.exit_code = 1;
            tr.output = "[governance] " + rdec.reason;
        } else if (tc.name == "memory_recall" || tc.name == "memory_store" ||
                   tc.name == "memory_supersede" || tc.name == "memory_forget") {
            tr.call_id = tc.id;
            tr.name = tc.name;
            bool mem_approved = (tc.name == "memory_recall");
            if (!mem_approved && cfg_.security_mode != SecurityMode::Standard) {
                HookOutcome sec_out = SecurityModePolicy::evaluate_tool(
                    cfg_.security_mode, tc.name, "", cfg_.workspace_dir);
                if (sec_out.action == HookDecision::Block) {
                    tr.exit_code = 2;
                    tr.output = "Blocked by security mode: " + sec_out.reason;
                } else if (sec_out.action == HookDecision::Defer || sec_out.action == HookDecision::Ask) {
                    if (approval_ptr) {
                        ApprovalRequest req{tc.name, tc.name, tc.arguments_json, sec_out.reason, "SAFE-MODE", tc.id};
                        ApprovalDecision dec = (*approval_ptr)(req);
                        if (dec == ApprovalDecision::AllowSessionTool) {
                            session_approved_tools_.insert(tc.name);
                            mem_approved = true;
                        } else if (dec == ApprovalDecision::AllowOnce) {
                            mem_approved = true;
                        } else {
                            tr.exit_code = 3;
                            tr.output = "Denied by user: " + sec_out.reason;
                        }
                    } else {
                        tr.exit_code = 3;
                        tr.output = "Deferred (explicit approval required): " + sec_out.reason;
                    }
                }
            }
            if (tr.output.empty() && !mem_approved) {
                if (execution_mode_ == AgentExecutionMode::Plan) {
                    const std::string reason = "Plan mode (read-only) requires approval for tool: " + tc.name;
                    if (approval_ptr) {
                        ApprovalRequest req{tc.name, tc.name, tc.arguments_json, reason, "PLAN", tc.id};
                        ApprovalDecision dec = (*approval_ptr)(req);
                        if (dec == ApprovalDecision::AllowSessionTool) {
                            session_approved_tools_.insert(tc.name);
                            mem_approved = true;
                        } else if (dec == ApprovalDecision::AllowOnce) {
                            mem_approved = true;
                        } else {
                            tr.exit_code = 3;
                            tr.output = "Denied by user: " + reason;
                        }
                    } else {
                        tr.exit_code = 3;
                        tr.output = "Blocked in PLAN mode (read-only): " + tc.name;
                    }
                } else if (execution_mode_ == AgentExecutionMode::Manual && approval_ptr &&
                           session_approved_tools_.count(tc.name) == 0) {
                    const std::string reason = "Manual mode requires approval for tool: " + tc.name;
                    ApprovalRequest req{tc.name, tc.name, tc.arguments_json, reason, "MANUAL", tc.id};
                    ApprovalDecision dec = (*approval_ptr)(req);
                    if (dec == ApprovalDecision::AllowSessionTool) {
                        session_approved_tools_.insert(tc.name);
                    } else if (dec == ApprovalDecision::Deny) {
                        tr.exit_code = 3;
                        tr.output = "Denied by user: " + reason;
                    }
                }
            }
            if (tr.output.empty()) {
                Json args_j = Json::object();
                if (!tc.arguments_json.empty() &&
                    (!Json::try_parse(tc.arguments_json, args_j) || !args_j.is_object())) {
                    tr.exit_code = 1;
                    tr.output = "Error: Invalid/truncated tool arguments JSON";
                } else {
                    tr.output = memory_.execute_memory_tool(tc.name, args_j, cfg_.model_name, "");
                    Json res_j;
                    bool ok_mem = Json::try_parse(tr.output, res_j) && res_j.get("ok").as_bool(true);
                    tr.exit_code = ok_mem ? 0 : 1;
                }
            }
        } else if (tc.name == "update_steps") {
            tr.call_id = tc.id;
            tr.name = tc.name;
            Json args = Json::object();
            if (!tc.arguments_json.empty() &&
                (!Json::try_parse(tc.arguments_json, args) || !args.is_object())) {
                tr.exit_code = 1;
                tr.output = "Error: Invalid/truncated tool arguments JSON";
            } else {
                std::vector<PlanStep> next_steps;
                if (args.has("steps") && args.get("steps").is_array()) {
                    int idx = 1;
                    for (const auto& item : args.get("steps").as_arr()) {
                        if (!item.is_object()) continue;
                        std::string title = item.get("title").as_str();
                        if (title.empty()) continue;
                        std::string st = item.get("status").as_str("pending");
                        for (char& c : st) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        PlanStep ps;
                        ps.id = "s" + std::to_string(idx++);
                        ps.title = std::move(title);
                        if (st == "done" || st == "completed") ps.status = StepStatus::Done;
                        else if (st == "in_progress" || st == "running" || st == "active") ps.status = StepStatus::InProgress;
                        else if (st == "failed" || st == "error") ps.status = StepStatus::Failed;
                        else if (st == "skipped") ps.status = StepStatus::Skipped;
                        else ps.status = StepStatus::Pending;
                        next_steps.push_back(std::move(ps));
                        if (next_steps.size() >= 16) break;
                    }
                }
                ledger_.set_plan_steps(next_steps);
                tr.exit_code = 0;
                tr.output = "Updated " + std::to_string(next_steps.size()) + " step(s) in STEPS checklist.";
            }
        } else if (tc.name == "record_lesson") {
            tr.call_id = tc.id;
            tr.name = tc.name;
            Json args = Json::object();
            if (!tc.arguments_json.empty() &&
                (!Json::try_parse(tc.arguments_json, args) || !args.is_object())) {
                tr.exit_code = 1;
                tr.output = "Error: Invalid/truncated tool arguments JSON";
            } else {
                const std::string situation = args.get("situation").as_str();
                const std::string lesson    = args.get("lesson").as_str();
                const std::string evidence  = args.get("evidence").as_str();
                std::string rec_err;
                if (harness2_.record_lesson(situation, lesson, evidence, &rec_err)) {
                    tr.exit_code = 0;
                    tr.output = "[harness2] Lesson persisted to .mako/harness/EXPERIENCE.md (" +
                                std::to_string(harness2_.load_lessons().size()) + " total).";
                } else {
                    tr.exit_code = 1;
                    tr.output = "[harness2] Failed to record lesson: " + rec_err;
                }
            }
        } else if (tc.name == "invoke_subagent") {
            tr.call_id = tc.id;
            tr.name = tc.name;
            Json args = Json::object();
            if (!tc.arguments_json.empty() &&
                (!Json::try_parse(tc.arguments_json, args) || !args.is_object())) {
                tr.exit_code = 1;
                tr.output = "Error: Invalid/truncated tool arguments JSON";
            } else if (cb.budget) {
                tr.exit_code = 2;
                tr.output = "Unmetered subagents disabled during goal execution.";
            } else if (g_mako_subagent_depth >= 1) {
                tr.exit_code = 1;
                tr.output = "Error: Nested invoke_subagent recursion is disabled (depth limit = 1). Complete the subtask directly.";
            } else {
                const std::string role = args.get("role").as_str("research");
                const std::string sub_task = args.get("task").as_str();
                const bool force_ro = args.has("read_only") && args.get("read_only").is_bool()
                                          ? args.get("read_only").as_bool(false)
                                          : false;
                if (sub_task.empty()) {
                    tr.exit_code = 1;
                    tr.output = "Error: invoke_subagent requires non-empty 'task'.";
                } else {
                    auto sres = run_specialist_subagent(role, sub_task, force_ro, cb);
                    tr.exit_code = sres.ok ? 0 : 1;
                    std::ostringstream oss;
                    oss << "[subagent:" << sres.role
                        << " mode=" << (sres.read_only ? "read-only" : "worktree")
                        << " ok=" << (sres.ok ? "true" : "false")
                        << " tools=" << sres.tool_calls << "]";
                    if (!sres.error.empty()) oss << "\nError: " << sres.error;
                    if (!sres.git_diff_stat.empty()) oss << "\nDiff:\n" << sres.git_diff_stat;
                    if (!sres.patch_path.empty()) oss << "\nPatch: " << sres.patch_path;
                    if (!sres.output.empty()) oss << "\n" << truncate_bounded(sres.output, 3800u);
                    tr.output = oss.str();
                }
            }
        } else if (tc.name == "read_artifact") {
            tr.call_id = tc.id;
            tr.name = tc.name;
            Json args = Json::object();
            if (!tc.arguments_json.empty() &&
                (!Json::try_parse(tc.arguments_json, args) || !args.is_object())) {
                tr.exit_code = 1;
                tr.output = "Error: Invalid/truncated tool arguments JSON";
            } else {
                std::string aid = args.get("id").as_str();
                int s = static_cast<int>(args.get("start_line").as_int(1));
                int e = static_cast<int>(args.get("end_line").as_int(200));
                tr.output = compactor_.read_artifact(aid, s, e);
                tr.exit_code = tr.output.empty() ? 1 : 0;
            }
        } else {
            FileDiff maybe_diff;
            tr = tools_.execute(tc, &policy_, &hooks_, preview_edits, &maybe_diff,
                                approval_ptr, &session_approved_tools_, execution_mode_, deadline);
            if ((tc.name == "edit_file" || tc.name == "edit_file_hashline" || tc.name == "write_file") &&
                tr.exit_code == 0 && !maybe_diff.hunks.empty()) {
                diff = std::move(maybe_diff);
                diff.applied = !preview_edits;
                has_diff = true;
                pending_diffs_.push_back(diff);
                if (!preview_edits) {
                    int start_l = diff.hunks.empty() ? 1 : diff.hunks.front().new_start;
                    int end_l   = diff.hunks.empty() ? 1 : (diff.hunks.back().new_start + diff.hunks.back().new_count);
                    ledger_.record_edited_file(diff.path, start_l, end_l, tc.name);
                }
                if (cb.on_pending_diff) cb.on_pending_diff(diff);
            }
            if (tc.name == "run_command") {
                std::string summary = tr.output.size() > 160 ? tr.output.substr(tr.output.size() - 160) : tr.output;
                ledger_.record_test_run(tr.command_hint, tr.exit_code, summary);
            }
        }

        finalize_tool_result(tc, tr, diff, has_diff);
        ++call_idx;
    }
    return true;
}

} // namespace wh
