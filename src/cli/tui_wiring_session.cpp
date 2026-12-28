#include "tui_wiring_internal.hpp"
#include "harness/collie_spaces_adapter.hpp"
#include "harness/loop_guard.hpp"
#include "harness/sha256.hpp"
#include "harness/worktree_subagent.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <sstream>
#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace wh::cli {

using tui_wiring_detail::atomic_write_regular_file_bytes;
using tui_wiring_detail::canonical_ws_path;
using tui_wiring_detail::compact_snippet;
using tui_wiring_detail::emit_collie_beacon_async;
using tui_wiring_detail::run_shell_command_portable;
using tui_wiring_detail::tui_workspace_meta_key;

namespace {

std::string utf8_tail_bounded(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t start = s.size() - max_bytes;
    while (start < s.size() && (static_cast<unsigned char>(s[start]) & 0xC0u) == 0x80u) {
        ++start;
    }
    return s.substr(start);
}

std::string map_engine_phase_pt(const std::string& phase) {
    if (phase == "prefill")    return "lendo prompt";
    if (phase == "thinking")   return "pensando";
    if (phase == "generating") return "gerando";
    if (phase == "tool")       return "tool";
    return phase.empty() ? "lendo prompt" : phase;
}

bool is_test_shell_command(const std::string& cmd) {
    std::string low = cmd;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return low.find("test") != std::string::npos || low.find("pytest") != std::string::npos ||
           low.find("ctest") != std::string::npos || low.find("cargo test") != std::string::npos ||
           low.find("npm test") != std::string::npos || low.find("go test") != std::string::npos;
}

bool read_regular_file_exact_bytes(const std::filesystem::path& p, std::string& out) {
#ifdef _WIN32
    std::error_code ec;
    auto st = std::filesystem::symlink_status(p, ec);
    if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) return false;
#else
    struct stat st{};
    if (::lstat(p.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) return false;
#endif
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    out.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

} // namespace

namespace tui_wiring_detail {

wh::IsolatedProcessResult run_shell_command_portable(const std::string& cmd,
                                                     const std::string& cwd,
                                                     int timeout_ms) {
#ifdef _WIN32
    std::string win_cmd = cmd;
    std::string tr = wh::trim_ws(cmd);
    if (tr == "ls" || tr == "ls -la" || tr == "ls -l" || tr == "ls -a") {
        win_cmd = (tr == "ls") ? "dir /b" : "dir";
    } else if (tr == "pwd") {
        win_cmd = "cd";
    }
    return wh::run_process_isolated("cmd.exe", {"/C", win_cmd}, cwd, {}, {}, "", nullptr, timeout_ms);
#else
    return wh::run_process_isolated("/bin/sh", {"-c", cmd}, cwd, {}, {}, "", nullptr, timeout_ms);
#endif
}

} // namespace tui_wiring_detail

void LiveTuiRuntime::Impl::join_previous_worker_if_done() {
    if (turn_worker_.joinable() && !turn_running_.load(std::memory_order_acquire)) {
        turn_worker_.join();
    }
}

void LiveTuiRuntime::Impl::start_async_llm_turn(const std::string& pid, const std::string& text, bool from_remote) {
    if (turn_running_.load(std::memory_order_acquire)) {
        app.state().status_flash = "Turno em andamento (Esc para cancelar)";
        return;
    }
    join_previous_worker_if_done();

    auto it = pane_engines.find(pid);
    if (it == pane_engines.end() || !it->second) return;
    wh::AgentEngine* eng = it->second.get();

    auto& st = app.state();
    if (!from_remote) {
        st.input_buffer.clear();
        st.input_cursor = 0;
    }

    // Immediately show user prompt + Pac-Man bar on VERY NEXT FRAME (<16 ms)!
    pane_has_optimistic_user[pid] = true;
    append_chat_message(pid, wh::Role::User, text, /*mirror_to_space=*/!from_remote);
    st.supervisor_alert.clear();
    st.live.active = true;
    st.live.phase = "lendo prompt";
    st.live.active_tool.clear();
    st.live.live_tokens = 0;
    st.live.live_tok_s = 0.0f;
    st.live.elapsed_sec = 0.0;
    st.live.streaming_reasoning.clear();
    st.live.streaming_content.clear();
    st.supervisor_alert.clear();
    space_mgr.set_pane_state(pid, wh::PaneState::Working);
    emit_collie_beacon_async("working", compact_snippet(text, 80), store_session_id, eng->config().workspace_dir);

    turn_cancel_.store(false, std::memory_order_release);
    turn_running_.store(true, std::memory_order_release);

    const auto started_tp = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(turn_mu_);
        shared_turn_ = SharedTurnState{};
        shared_turn_.pane_id    = pid;
        shared_turn_.phase      = "lendo prompt";
        shared_turn_.started_at = started_tp;
    }

    eng->config().resume_session_id = store_session_id;
    const std::string prompt_copy = text;
    const bool run_goal_mode = (active_goal_.active && active_goal_.pane_id == pid && !active_goal_.objective.empty());
    ActiveGoalState goal_cfg = run_goal_mode ? active_goal_ : ActiveGoalState{};

    turn_worker_ = std::thread([this, eng, pid, prompt_copy, run_goal_mode, goal_cfg]() mutable {
        ttsr_engine.reset_stream_position();
        uint32_t turn_tests = 0;
        uint32_t turn_tests_green = 0;
        uint64_t peak_live_tokens = 0;
        float last_live_tps = 0.0f;
        std::string worker_ttsr_alert;

        // Collie durable-wire v1 live streaming & structured tool item state
        const bool emit_collie_live = collie_server.running();
        std::string collie_think_id;
        std::string collie_think_acc;
        bool        collie_think_open = false;
        int64_t     collie_last_think_ms = 0;
        std::string collie_reply_id;
        std::string collie_reply_acc;
        bool        collie_reply_open = false;
        int64_t     collie_last_reply_ms = 0;
        std::mutex  collie_tool_mu;
        std::map<std::string, std::string> collie_tool_ids;
        std::map<std::string, std::string> collie_tool_summaries;
        bool        collie_reply_finalized = false;

        auto finalize_collie_think = [&]() {
            if (emit_collie_live && collie_think_open && !collie_think_id.empty()) {
                space_mgr.upsert_pane_item(pid, collie_think_id, "thinking", collie_think_acc, /*partial=*/false);
                collie_think_open = false;
            }
        };
        auto finalize_collie_reply = [&]() {
            if (emit_collie_live && (collie_reply_open || !collie_reply_acc.empty())) {
                if (collie_reply_id.empty()) {
                    collie_reply_id = "reply-" + collie_runtime_nonce_ + "-" +
                                      std::to_string(collie_item_seq_.fetch_add(1) + 1);
                }
                const std::string kind =
                    wh::collie_detail::has_markdown_syntax(collie_reply_acc) ? "markdown" : "reply";
                space_mgr.upsert_pane_item(pid, collie_reply_id, kind, collie_reply_acc, /*partial=*/false);
                collie_reply_open = false;
                collie_reply_finalized = true;
            }
        };

        wh::AgentEngine::TurnCallbacks cb;
        cb.cancel_flag = &turn_cancel_;

        // Live STEPS auto-tracking + auto-checkpoint before first write/edit in turn
        bool model_managed_steps = false;
        bool auto_ckpt_done = false;
        std::vector<wh::PlanStep> auto_steps = eng->ledger().plan_steps();
        if (auto_steps.size() >= 12) {
            auto_steps.erase(auto_steps.begin(), auto_steps.begin() + static_cast<std::ptrdiff_t>(auto_steps.size() - 8));
        }
        const std::string turn_step_id = "turn-" + std::to_string(steady_now_ms());
        {
            wh::PlanStep ps;
            ps.id     = turn_step_id;
            ps.title  = compact_snippet(prompt_copy, 34);
            ps.status = wh::StepStatus::InProgress;
            auto_steps.push_back(std::move(ps));
            eng->ledger().set_plan_steps(auto_steps);
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.live_steps     = auto_steps;
            shared_turn_.has_live_steps = true;
        }

        cb.on_reasoning_delta = [this, pid, emit_collie_live, &collie_think_id,
                                 &collie_think_acc, &collie_think_open, &collie_last_think_ms](const std::string& delta) {
            if (emit_collie_live && !delta.empty()) {
                collie_think_acc += delta;
                if (collie_think_id.empty()) {
                    collie_think_id = "th-" + collie_runtime_nonce_ + "-" +
                                      std::to_string(collie_item_seq_.fetch_add(1) + 1);
                }
                const int64_t now = steady_now_ms();
                if (!collie_think_open || (now - collie_last_think_ms >= 250)) {
                    space_mgr.upsert_pane_item(pid, collie_think_id, "thinking", collie_think_acc, /*partial=*/true);
                    collie_think_open = true;
                    collie_last_think_ms = now;
                }
            }
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.streaming_reasoning += delta;
            if (shared_turn_.streaming_reasoning.size() > 600) {
                shared_turn_.streaming_reasoning = utf8_tail_bounded(shared_turn_.streaming_reasoning, 600);
            }
            shared_turn_.phase = "pensando";
        };

        cb.on_content_delta = [this, pid, emit_collie_live, &worker_ttsr_alert, &finalize_collie_think,
                               &collie_reply_id, &collie_reply_acc, &collie_reply_open,
                               &collie_last_reply_ms](const std::string& delta) {
            if (emit_collie_live && !delta.empty()) {
                finalize_collie_think();
                collie_reply_acc += delta;
                if (collie_reply_id.empty()) {
                    collie_reply_id = "reply-" + collie_runtime_nonce_ + "-" +
                                      std::to_string(collie_item_seq_.fetch_add(1) + 1);
                }
                const int64_t now = steady_now_ms();
                if (!collie_reply_open || (now - collie_last_reply_ms >= 250)) {
                    const std::string kind =
                        wh::collie_detail::has_markdown_syntax(collie_reply_acc) ? "markdown" : "reply";
                    space_mgr.upsert_pane_item(pid, collie_reply_id, kind, collie_reply_acc, /*partial=*/true);
                    collie_reply_open = true;
                    collie_last_reply_ms = now;
                }
            }
            // Linear-time TTSR scan (< 1 us/chunk)
            auto matches = ttsr_engine.feed_chunk(delta);
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.streaming_content += delta;
            shared_turn_.phase = "gerando";
            if (!matches.empty()) {
                const auto& m = matches.front();
                worker_ttsr_alert = "[⚠ TTSR " + m.rule_id + "] " + compact_snippet(m.injection_text, 96);
                shared_turn_.ttsr_alert = worker_ttsr_alert;
                shared_turn_.pending_logs.push_back(worker_ttsr_alert);
            }
        };

        cb.on_live_tokens = [this, &peak_live_tokens, &last_live_tps](const wh::LiveTokenStats& stats) {
            std::lock_guard<std::mutex> lk(turn_mu_);
            if (stats.phase == "prefill") { // a new LLM round begins
                shared_turn_.round_started_at = std::chrono::steady_clock::now();
                shared_turn_.live_tok_s       = 0.0f;
            }
            shared_turn_.live_tokens = stats.total_tokens;
            // Tool phases come after the engine booked the round; sub-agent tokens are not this session's.
            shared_turn_.uncommitted_tokens =
                (stats.phase == "thinking" || stats.phase == "generating") ? stats.total_tokens : 0;
            if (stats.total_tokens > peak_live_tokens) peak_live_tokens = stats.total_tokens;
            if (stats.tok_per_sec > 0.05f) {
                shared_turn_.live_tok_s = stats.tok_per_sec;
                last_live_tps = stats.tok_per_sec;
            }
            shared_turn_.elapsed_sec = static_cast<double>(stats.elapsed_ms) / 1000.0;
            shared_turn_.phase       = map_engine_phase_pt(stats.phase);
            if (!stats.active_tool.empty()) {
                shared_turn_.active_tool = stats.active_tool;
            }
        };

        cb.on_tool_start = [this, eng, pid, emit_collie_live,
                            &model_managed_steps, &auto_ckpt_done, &auto_steps,
                            &finalize_collie_think, &finalize_collie_reply,
                            &collie_think_id, &collie_think_acc, &collie_reply_id, &collie_reply_acc,
                            &collie_tool_mu, &collie_tool_ids, &collie_tool_summaries](const wh::ToolCall& tc) {
            if (emit_collie_live) {
                finalize_collie_think();
                collie_think_id.clear();
                collie_think_acc.clear();
                finalize_collie_reply();
                collie_reply_id.clear();
                collie_reply_acc.clear();
                const std::string tid = "tool-" + collie_runtime_nonce_ + "-" +
                                        std::to_string(collie_item_seq_.fetch_add(1) + 1);
                const std::string tsum = tc.name + " " + compact_snippet(tc.arguments_json, 120);
                {
                    std::lock_guard<std::mutex> tlk(collie_tool_mu);
                    if (!tc.id.empty()) collie_tool_ids[tc.id] = tid;
                    collie_tool_ids["name:" + tc.name] = tid;
                    collie_tool_summaries[tid] = tsum;
                }
                space_mgr.upsert_pane_tool_item(pid, tid, tc.name, tsum, "running", "");
            }
            std::string target;
            wh::Json parsed;
            if (wh::Json::try_parse(tc.arguments_json, parsed) && parsed.is_object()) {
                for (const char* key : {"path", "file_path", "file", "cmd", "command"}) {
                    target = parsed.get(key).as_str();
                    if (!target.empty()) break;
                }
            }
            const bool is_write = tc.name == "edit_file" || tc.name == "edit_file_hashline" || tc.name == "write_file";

            // Auto-checkpoint once per turn before the first file mutation!
            std::string auto_ckpt_log;
            if (is_write && !auto_ckpt_done) {
                auto_ckpt_done = true;
                const std::string tgt = !target.empty() ? target : tc.name;
                const std::string ck_label = "auto: pre-" + compact_snippet(tgt, 22);
                (void)create_workspace_checkpoint(eng, ck_label, &auto_ckpt_log);
            }

            // Live STEPS tracking
            if (tc.name == "update_steps") {
                model_managed_steps = true;
            } else if (!model_managed_steps) {
                std::string step_lbl = tc.name;
                if (!target.empty()) step_lbl += " " + compact_snippet(target, 20);
                wh::PlanStep ps;
                ps.id     = !tc.id.empty() ? tc.id : ("tool-" + std::to_string(auto_steps.size() + 1));
                ps.title  = std::move(step_lbl);
                ps.status = wh::StepStatus::InProgress;
                if (auto_steps.size() >= 14) auto_steps.erase(auto_steps.begin());
                auto_steps.push_back(std::move(ps));
                eng->ledger().set_plan_steps(auto_steps);
            }

            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.phase       = "tool";
            shared_turn_.active_tool = tc.name;
            if (!model_managed_steps) {
                shared_turn_.live_steps     = auto_steps;
                shared_turn_.has_live_steps = true;
            }
            if (!auto_ckpt_log.empty()) {
                shared_turn_.live_checkpoints     = eng->ledger().checkpoints();
                shared_turn_.has_live_checkpoints = true;
                shared_turn_.pending_logs.push_back(auto_ckpt_log);
            }
            shared_turn_.pending_logs.push_back(
                "[tool] ▶ " + tc.name + "(" + compact_snippet(tc.arguments_json, 72) + ")");
        };

        cb.on_tool_done = [this, eng, pid, emit_collie_live, &turn_tests, &turn_tests_green,
                           &model_managed_steps, &auto_steps,
                           &collie_tool_mu, &collie_tool_ids, &collie_tool_summaries](const wh::ToolResult& tr) {
            if (emit_collie_live) {
                std::string tid;
                std::string tsum;
                {
                    std::lock_guard<std::mutex> tlk(collie_tool_mu);
                    auto it = !tr.call_id.empty() ? collie_tool_ids.find(tr.call_id) : collie_tool_ids.end();
                    if (it == collie_tool_ids.end()) it = collie_tool_ids.find("name:" + tr.name);
                    tid = (it != collie_tool_ids.end())
                              ? it->second
                              : ("tool-" + collie_runtime_nonce_ + "-" +
                                 std::to_string(collie_item_seq_.fetch_add(1) + 1));
                    auto sit = collie_tool_summaries.find(tid);
                    tsum = (sit != collie_tool_summaries.end()) ? sit->second : tr.name;
                }
                const bool denied = (tr.exit_code == 3 && tr.output.find("Denied") != std::string::npos);
                const std::string st = denied ? "denied" : (tr.exit_code != 0 ? "failed" : "done");
                space_mgr.upsert_pane_tool_item(pid, tid, tr.name, tsum, st, tr.output);
            }
            // Gamification counts test commands only. Evidence ordering belongs to AgentEngine.
            if (tr.name == "run_command" && is_test_shell_command(tr.command_hint) &&
                !wh::is_inspection_shell_command(tr.command_hint)) {
                ++turn_tests;
                if (tr.exit_code == 0) ++turn_tests_green;
            }
            std::vector<wh::PlanStep> updated_steps;
            if (tr.name == "update_steps" || model_managed_steps) {
                updated_steps = eng->ledger().plan_steps();
            } else {
                for (auto it = auto_steps.rbegin(); it != auto_steps.rend(); ++it) {
                    if (it->status == wh::StepStatus::InProgress &&
                        ((!tr.call_id.empty() && it->id == tr.call_id) ||
                         it->title.rfind(tr.name, 0) == 0)) {
                        it->status = (tr.exit_code == 0) ? wh::StepStatus::Done : wh::StepStatus::Failed;
                        break;
                    }
                }
                eng->ledger().set_plan_steps(auto_steps);
                updated_steps = auto_steps;
            }
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.live_steps     = std::move(updated_steps);
            shared_turn_.has_live_steps = true;
            shared_turn_.pending_logs.push_back(
                std::string("[tool] ") + (tr.exit_code == 0 ? "✓ " : "✖ ") + tr.name +
                " (exit=" + std::to_string(tr.exit_code) + ", " +
                std::to_string(tr.output.size()) + " B)");
        };

        cb.on_pending_diff = [this](const wh::FileDiff& diff) {
            std::lock_guard<std::mutex> lk(turn_mu_);
            const bool has_pending_hunk = std::any_of(diff.hunks.begin(), diff.hunks.end(), [](const wh::DiffHunk& h) {
                return h.decision == wh::HunkDecision::Pending;
            });
            if (diff.applied && !has_pending_hunk) {
                const std::string note = "[diff-ok] Arquivo salvo: " + diff.path + " (+" +
                                         std::to_string(diff.added) + " -" +
                                         std::to_string(diff.removed) + ") · +15 XP";
                shared_turn_.pending_logs.push_back(note);
                shared_turn_.pending_skill_notices.push_back(note);
            } else {
                shared_turn_.live_pending_diffs.push_back(diff);
                shared_turn_.has_live_diffs = true;
            }
        };

        cb.on_log = [this](const std::string& line) {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.pending_logs.push_back(line);
            const bool surface_in_chat =
                (line.rfind("[supervisor][mid-turn]", 0) == 0) ||
                (line.rfind("[skills] ", 0) == 0) ||
                (line.rfind("[squad] ", 0) == 0) ||
                (line.rfind("[agente:", 0) == 0) ||
                (line.rfind("[subagent:", 0) == 0) ||
                (line.rfind("[HiCache-N2] ", 0) == 0) ||
                (line.rfind("[N2-handoff] ", 0) == 0) ||
                (line.rfind("[missao] ", 0) == 0);
            if (surface_in_chat) {
                shared_turn_.pending_skill_notices.push_back(line);
            }
            if (line.rfind("[agente:architect]", 0) == 0) {
                shared_turn_.phase = "arquiteto planejando";
            } else if (line.rfind("[agente:builder]", 0) == 0) {
                shared_turn_.phase = "builder construindo";
            } else if (line.rfind("[agente:verifier]", 0) == 0) {
                shared_turn_.phase = "verificador auditando";
            }
        };

        cb.on_approval_request = [this, pid, ws_dir = eng->config().workspace_dir](const wh::ApprovalRequest& req) -> wh::ApprovalDecision {
            std::string ask_title = "Aprovar " + req.tool_name +
                                    (req.mode_label.empty() ? "" : (" [" + req.mode_label + "]"));
            std::string ask_body = req.target;
            if (!req.reason.empty()) {
                if (!ask_body.empty()) ask_body += "\n";
                ask_body += req.reason;
            }
            const std::string ask_id = space_mgr.open_pane_ask(
                pid, "permission", ask_title, ask_body,
                {"Permitir 1x", "Permitir na sessao", "Negar"});
            emit_collie_beacon_async("blocked", ask_title, store_session_id, ws_dir);

            wh::ApprovalDecision dec = wh::ApprovalDecision::Deny;
            std::string leftover_ask;
            {
                std::unique_lock<std::mutex> lk(turn_mu_);
                shared_turn_.pending_approval_req       = req;
                shared_turn_.pending_approval_ask_id    = ask_id;
                shared_turn_.pending_approval_pane_id   = pid;
                shared_turn_.approval_pending           = true;
                shared_turn_.approval_resolved          = false;
                shared_turn_.approval_resolved_remotely = false;
                shared_turn_.pending_approval_decision  = wh::ApprovalDecision::Deny;
                shared_turn_.phase                      = "aguardando aprovacao";
                shared_turn_.active_tool                = req.tool_name;
                approval_cv_.wait(lk, [this]() {
                    return shared_turn_.approval_resolved ||
                           turn_cancel_.load(std::memory_order_acquire) ||
                           app_exiting_.load(std::memory_order_acquire);
                });
                shared_turn_.approval_pending = false;
                leftover_ask = std::move(shared_turn_.pending_approval_ask_id);
                shared_turn_.pending_approval_pane_id.clear();
                if (!turn_cancel_.load(std::memory_order_acquire) &&
                    !app_exiting_.load(std::memory_order_acquire)) {
                    dec = shared_turn_.pending_approval_decision;
                }
            }
            if (!leftover_ask.empty()) {
                (void)space_mgr.answer_pane_ask(
                    pid, leftover_ask,
                    dec == wh::ApprovalDecision::AllowOnce          ? "Permitir 1x"
                    : dec == wh::ApprovalDecision::AllowSessionTool ? "Permitir na sessao"
                                                                    : "Negar");
            }
            if (dec != wh::ApprovalDecision::Deny) {
                emit_collie_beacon_async("working", req.tool_name, store_session_id, ws_dir);
            }
            return dec;
        };

        // Approved edits in MANUAL (gated by ApprovalModal) & AUTO persist immediately to disk.
        // PLAN mode remains preview-only (and mutating tools are blocked by SafetyPolicy anyway).
        const bool preview_edits = (eng->execution_mode() == wh::AgentExecutionMode::Plan);
        // H7: Pass -1 so AgentEngine honors configurable max_tool_rounds (TOML / --max-tool-rounds, default 32).
        wh::AgentEngine::TurnResult res;
        if (!run_goal_mode) {
            res = eng->run_turn(prompt_copy, cb, /*max_tool_rounds=*/-1, preview_edits);
        } else {
            const int max_iters = std::clamp(goal_cfg.max_iterations, 1, 25);
            const std::string ws_cwd = eng->config().workspace_dir.empty() ? "." : eng->config().workspace_dir;
            std::string iter_prompt;
            bool goal_passed = false;
            std::string accumulated_goal_notes;
            for (int iter = 1; iter <= max_iters; ++iter) {
                if (turn_cancel_.load(std::memory_order_acquire) || app_exiting_.load(std::memory_order_acquire)) {
                    break;
                }
                {
                    std::lock_guard<std::mutex> lk(turn_mu_);
                    active_goal_.current_iter = iter;
                    shared_turn_.phase = "goal " + std::to_string(iter) + "/" + std::to_string(max_iters);
                    shared_turn_.pending_logs.push_back(
                        "[goal] Iteracao " + std::to_string(iter) + "/" + std::to_string(max_iters) +
                        " — " + compact_snippet(goal_cfg.objective, 72));
                }
                if (iter == 1) {
                    iter_prompt =
                        "[MAKO:ACTIVE_GOAL iter=1/" + std::to_string(max_iters) + "]\n"
                        "OBJETIVO OBRIGATORIO (NAO PERCA O FOCO):\n" + goal_cfg.objective + "\n"
                        "INSTRUCOES DE EXECUCAO:\n"
                        "- Execute usando tools reais (MCP/arquivos/comandos) sem parar em listas de pendencias.\n"
                        "- Nao invente resultados; verifique tudo no disco/engine.\n"
                        "- So encerre a entrega emitindo o marcador literal [GOAL_COMPLETE] quando 100% do objetivo estiver cumprido.\n";
                    if (!prompt_copy.empty() && prompt_copy != goal_cfg.objective) {
                        iter_prompt += "\nPedido atual do usuario:\n" + prompt_copy;
                    }
                }
                res = eng->run_turn(iter_prompt, cb, /*max_tool_rounds=*/-1, preview_edits);
                if (turn_cancel_.load(std::memory_order_acquire) || app_exiting_.load(std::memory_order_acquire)) {
                    break;
                }
                if (!res.ok) {
                    const bool is_loop_err =
                        res.error.find("repetition loop") != std::string::npos ||
                        res.error.find("loop") != std::string::npos;
                    if (is_loop_err && iter < max_iters) {
                        {
                            std::lock_guard<std::mutex> lk(turn_mu_);
                            shared_turn_.pending_logs.push_back(
                                "[goal] WarpGrid loop recuperado — continuando com passo atomico (" +
                                std::to_string(iter + 1) + "/" + std::to_string(max_iters) + ")");
                        }
                        iter_prompt =
                            "[MAKO:ACTIVE_GOAL iter=" + std::to_string(iter + 1) + "/" + std::to_string(max_iters) + "]\n"
                            "OBJETIVO OBRIGATORIO:\n" + goal_cfg.objective + "\n"
                            "A rodada anterior atingiu loop de repeticao no gerador. NAO reescreva arquivos grandes inteiros nem .tscn extensos. "
                            "Faca APENAS UMA edicao pequena e objetiva por vez, verifique o resultado e avance ate concluir com [GOAL_COMPLETE].";
                        continue;
                    }
                    break;
                }

                // Check explicit verifier command if provided
                if (!goal_cfg.verify_cmd.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(turn_mu_);
                        shared_turn_.phase = "verificando goal";
                        shared_turn_.active_tool = "goal_verify";
                    }
                    auto vres = run_shell_command_portable(goal_cfg.verify_cmd, ws_cwd, 90000);
                    std::string vout = vres.stdout_data;
                    if (!vres.stderr_data.empty()) {
                        if (!vout.empty() && vout.back() != '\n') vout += "\n";
                        vout += vres.stderr_data;
                    }
                    if (vout.size() > 2000u) vout = vout.substr(vout.size() - 2000u);
                    {
                        std::lock_guard<std::mutex> lk(turn_mu_);
                        active_goal_.last_verify_exit = vres.exit_code;
                        active_goal_.last_verify_tail = vout;
                        shared_turn_.pending_logs.push_back(
                            "[goal:verify] exit=" + std::to_string(vres.exit_code) + " (" +
                            compact_snippet(goal_cfg.verify_cmd, 48) + ")");
                    }
                    if (vres.exit_code == 0) {
                        goal_passed = true;
                        accumulated_goal_notes = "\n\n[goal] CONCLUIDO na iteracao " + std::to_string(iter) +
                                                 "/" + std::to_string(max_iters) + " (verify exit=0).";
                        break;
                    }
                    iter_prompt =
                        "[MAKO:ACTIVE_GOAL iter=" + std::to_string(iter + 1) + "/" + std::to_string(max_iters) + "]\n"
                        "OBJETIVO OBRIGATORIO:\n" + goal_cfg.objective + "\n"
                        "O verificador independente falhou (exit=" + std::to_string(vres.exit_code) +
                        " em `" + goal_cfg.verify_cmd + "`). Corrija usando tools reais e avance ate passar:\n" +
                        (vout.empty() ? "(sem saida)" : vout);
                } else {
                    const bool marked_done = (res.assistant_text.find("[GOAL_COMPLETE]") != std::string::npos);
                    const bool stopped_early = (res.stop_reason == wh::TurnStopReason::MaxToolRounds ||
                                                res.stop_reason == wh::TurnStopReason::LoopGuardWrapup);
                    if (marked_done && !stopped_early && (res.tool_calls_executed > 0 || iter > 1)) {
                        goal_passed = true;
                        accumulated_goal_notes = "\n\n[goal] CONCLUIDO na iteracao " + std::to_string(iter) +
                                                 "/" + std::to_string(max_iters) + ".";
                        break;
                    }
                    iter_prompt =
                        "[MAKO:ACTIVE_GOAL iter=" + std::to_string(iter + 1) + "/" + std::to_string(max_iters) + "]\n"
                        "OBJETIVO OBRIGATORIO:\n" + goal_cfg.objective + "\n"
                        "O objetivo AINDA NAO FOI CONCLUIDO (voce ainda nao concluiu tudo nem emitiu [GOAL_COMPLETE]). "
                        "NAO repita o que ja foi feito e NAO pare em lista de pendencias. "
                        "Execute AGORA os proximos passos concretos com tools reais (MCP/arquivos/comandos) ate entregar tudo e entao finalize com [GOAL_COMPLETE].";
                }
            }
            if (goal_passed) {
                if (!accumulated_goal_notes.empty()) res.assistant_text += accumulated_goal_notes;
                if (mako_store.is_open() && !goal_cfg.goal_id.empty()) {
                    (void)mako_store.update_goal_status(goal_cfg.goal_id, "passed");
                }
                std::lock_guard<std::mutex> lk(turn_mu_);
                active_goal_.active = false;
            } else if (!turn_cancel_.load(std::memory_order_acquire) && res.ok) {
                res.assistant_text += "\n\n[goal] Limite de " + std::to_string(max_iters) +
                                      " iteracoes atingido sem conclusao total. Use `/goal status` ou envie uma mensagem para continuar.";
                if (mako_store.is_open() && !goal_cfg.goal_id.empty()) {
                    (void)mako_store.update_goal_status(goal_cfg.goal_id, "failed");
                }
            }
        }
        finalize_collie_think();
        finalize_collie_reply();

        // Finalize auto-step status for this turn unless model explicitly called update_steps
        if (!model_managed_steps) {
            for (auto& s : auto_steps) {
                if (s.id == turn_step_id && s.status == wh::StepStatus::InProgress) {
                    s.status = res.ok ? wh::StepStatus::Done : wh::StepStatus::Failed;
                }
            }
            eng->ledger().set_plan_steps(auto_steps);
        }

        // One shadow record per turn, from the same evaluation as headless and Collie.
        const auto& sdec = res.supervisor_verdict;
        (void)shadow_recorder.record_decision(sdec);
        std::string sup_alert = res.supervisor_alert.empty() ? worker_ttsr_alert
                                                             : compact_snippet(res.supervisor_alert, 160);

        // 2. Live GamificationEngine update (strictly efficiency-only)
        std::string gbadge;
        {
            std::lock_guard<std::mutex> mlk(state_meta_mu_);
            ++gamify_turn_count;
            if (sdec.triggered_layer == wh::supervisor::SupervisorLayer::L2 ||
                res.cockpit.verdict == wh::CockpitVerdict::Loop) {
                ++gamify_loop_events;
            }
            gamify_total_tests      += turn_tests;
            gamify_first_pass_tests += turn_tests_green;

            const uint64_t new_cached = (res.cockpit.total_cached_tokens > gamify_last_cached_tok)
                                            ? (res.cockpit.total_cached_tokens - gamify_last_cached_tok)
                                            : 0;
            gamify_last_cached_tok = res.cockpit.total_cached_tokens;
            if (new_cached > 0) gamification.record_cache_hit(new_cached);

            const uint64_t new_pruned = (res.cockpit.artifacts_pruned > gamify_last_pruned_cnt)
                                            ? (res.cockpit.artifacts_pruned - gamify_last_pruned_cnt)
                                            : 0;
            gamify_last_pruned_cnt = res.cockpit.artifacts_pruned;
            if (new_pruned > 0) {
                const uint64_t est_saved = new_pruned * 1500u;
                gamify_tokens_saved_cum += est_saved;
                gamification.record_avoided_prefill(est_saved);
            }
            if (turn_tests > 0 && turn_tests == turn_tests_green && res.last_test_passed_after_edit) {
                gamification.record_verified_milestone(
                    wh::ecosystem::MilestoneKind::TestsPassedFirstTry, true,
                    "turn-" + std::to_string(gamify_turn_count), steady_now_ms());
            }

            const double cache_rate = std::clamp(static_cast<double>(res.cockpit.cache_hit_pct) / 100.0, 0.0, 1.0);
            const uint64_t total_saved = gamification.savings_ledger().tokens_saved;
            const uint64_t denom_tok = std::max<uint64_t>(1u, res.cockpit.total_input_tokens + total_saved);
            wh::ecosystem::EfficiencyMetrics em;
            em.cache_hit_rate             = cache_rate;
            em.tokens_saved_ratio         = std::clamp(static_cast<double>(total_saved) / static_cast<double>(denom_tok), 0.0, 1.0);
            em.loop_free_ratio            = wh::ecosystem::EfficiencyMetrics::compute_loop_free_ratio(gamify_loop_events);
            em.first_pass_test_green_rate = (gamify_total_tests > 0)
                                                ? (static_cast<double>(gamify_first_pass_tests) / static_cast<double>(gamify_total_tests))
                                                : 1.0;
            em.total_tokens_burned        = res.cockpit.total_input_tokens + res.cockpit.total_output_tokens;
            em.turn_count                 = gamify_turn_count;
            em.loop_events                = gamify_loop_events;
            gamification.update_metrics(em);
            gbadge = gamification.format_statusbar(steady_now_ms());
        }

        // 3. Persist turn summary into local MakoStore (.mako/mako.db WAL)
        if (mako_store.is_open()) {
            std::lock_guard<std::mutex> mlk(state_meta_mu_);
            wh::storage::TurnRecord urec;
            urec.session_id  = store_session_id;
            urec.parent_id   = store_last_turn_id;
            urec.role        = "user";
            urec.content     = prompt_copy;
            urec.token_count = static_cast<int64_t>(std::max<size_t>(1, prompt_copy.size() / 4));
            urec.created_ms  = steady_now_ms();
            wh::storage::TurnRecord saved_u;
            if (mako_store.append_turn(urec, &saved_u)) {
                store_last_turn_id = saved_u.id;
            }

            wh::storage::TurnRecord arec;
            arec.session_id  = store_session_id;
            arec.parent_id   = store_last_turn_id;
            arec.role        = "assistant";
            arec.content     = res.ok ? res.assistant_text : ("[error] " + res.error);
            arec.token_count = static_cast<int64_t>(peak_live_tokens > 0 ? peak_live_tokens : res.cockpit.total_output_tokens);
            arec.created_ms  = steady_now_ms();
            wh::storage::TurnRecord saved_a;
            if (mako_store.append_turn(arec, &saved_a)) {
                store_last_turn_id = saved_a.id;
                write_last_session_pointer(mako_store_ws, store_session_id, store_last_turn_id);
                const std::string ws_canon = canonical_ws_path(mako_store_ws);
                if (!ws_canon.empty()) {
                    wh::storage::TurnRecord ws_ptr;
                    ws_ptr.session_id  = tui_workspace_meta_key(ws_canon);
                    ws_ptr.role        = "meta";
                    ws_ptr.content     = store_session_id;
                    ws_ptr.artifact_id = ws_canon;
                    ws_ptr.created_ms  = steady_now_ms();
                    (void)mako_store.append_turn(ws_ptr);
                }
            }
        }

        float final_tps = (res.cockpit.decode_tok_s > 0.05f) ? res.cockpit.decode_tok_s : last_live_tps;
        uint64_t final_toks = (peak_live_tokens > 0) ? peak_live_tokens : res.cockpit.total_output_tokens;

        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.finished_result             = std::move(res);
            shared_turn_.finished_supervisor_alert   = std::move(sup_alert);
            shared_turn_.finished_gamification_badge = gbadge;
            shared_turn_.finished_tok_s              = final_tps;
            shared_turn_.finished_tokens             = final_toks;
            shared_turn_.collie_reply_finalized      = collie_reply_finalized;
            shared_turn_.turn_finished               = true;
            shared_turn_.approval_pending            = false;
        }
        turn_running_.store(false, std::memory_order_release);
    });
}

void LiveTuiRuntime::Impl::start_async_goal_loop(const std::string& pid,
                                                 const std::string& objective,
                                                 const std::string& verify_cmd,
                                                 int max_iterations,
                                                 bool from_remote) {
    if (turn_running_.load(std::memory_order_acquire)) {
        app.state().status_flash = "Turno em andamento (Esc ou /goal stop para cancelar)";
        return;
    }
    ActiveGoalState gs;
    gs.active         = true;
    gs.pane_id        = pid;
    gs.goal_id        = "goal-" + std::to_string(steady_now_ms());
    gs.objective      = objective;
    gs.verify_cmd     = verify_cmd;
    gs.max_iterations = std::clamp(max_iterations, 1, 25);
    gs.current_iter   = 0;

    if (mako_store.is_open()) {
        wh::storage::GoalRecord rec;
        rec.id         = gs.goal_id;
        rec.session_id = store_session_id;
        rec.title      = objective;
        rec.started_ms = steady_now_ms();
        (void)mako_store.create_goal(rec);
    }
    {
        std::lock_guard<std::mutex> lk(turn_mu_);
        active_goal_ = gs;
    }

    std::string banner = "[goal] Objetivo ativado (" + std::to_string(gs.max_iterations) + " iter max): " + objective;
    if (!verify_cmd.empty()) banner += "\n  Verify: " + verify_cmd;
    append_chat_message(pid, wh::Role::System, banner, /*mirror_to_space=*/!from_remote);
    start_async_llm_turn(pid, objective, from_remote);
}

void LiveTuiRuntime::Impl::start_async_shell_command(const std::string& pid,
                                                     const std::string& cmd,
                                                     const std::string& cwd,
                                                     bool require_approval,
                                                     const std::string& reason,
                                                     const std::string& mode_label,
                                                     std::optional<std::string> terminal_oldpwd) {
    if (turn_running_.load(std::memory_order_acquire)) {
        app.state().status_flash = "Turno em andamento (Esc para cancelar)";
        return;
    }
    join_previous_worker_if_done();

    auto& st = app.state();
    st.input_buffer.clear();
    st.input_cursor = 0;

    append_chat_message(pid, wh::Role::User, "$ " + cmd);
    st.live.active = true;
    st.live.phase  = require_approval ? "aguardando aprovacao" : "tool";
    st.live.active_tool = "shell";
    st.live.live_tokens = 0;
    st.live.live_tok_s  = 0.0f;
    st.live.elapsed_sec = 0.0;
    st.live.streaming_reasoning.clear();
    st.live.streaming_content.clear();
    space_mgr.set_pane_state(pid, wh::PaneState::Working);

    turn_cancel_.store(false, std::memory_order_release);
    turn_running_.store(true, std::memory_order_release);

    const auto started_tp = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(turn_mu_);
        shared_turn_ = SharedTurnState{};
        shared_turn_.pane_id       = pid;
        shared_turn_.is_shell_task = true;
        shared_turn_.phase         = require_approval ? "aguardando aprovacao" : "tool";
        shared_turn_.active_tool   = "shell";
        shared_turn_.started_at    = started_tp;
    }

    turn_worker_ = std::thread([this, pid, cmd, cwd, require_approval, reason, mode_label, terminal_oldpwd]() {
        if (require_approval) {
            wh::ApprovalRequest req;
            req.tool_name  = "shell";
            req.target     = cmd;
            req.reason     = "Pasta: " + cwd + " · " + reason;
            req.mode_label = mode_label;
            std::string ask_title = "Aprovar shell [" + mode_label + "]";
            std::string ask_body  = req.target + "\n" + req.reason;
            const std::string ask_id = space_mgr.open_pane_ask(
                pid, "permission", ask_title, ask_body,
                {"Permitir 1x", "Permitir na sessao", "Negar"});
            emit_collie_beacon_async("blocked", ask_title, store_session_id, cwd);

            wh::ApprovalDecision dec = wh::ApprovalDecision::Deny;
            std::string leftover_ask;
            {
                std::unique_lock<std::mutex> lk(turn_mu_);
                shared_turn_.pending_approval_req       = req;
                shared_turn_.pending_approval_ask_id    = ask_id;
                shared_turn_.pending_approval_pane_id   = pid;
                shared_turn_.approval_pending           = true;
                shared_turn_.approval_resolved          = false;
                shared_turn_.approval_resolved_remotely = false;
                shared_turn_.pending_approval_decision  = wh::ApprovalDecision::Deny;
                shared_turn_.phase                      = "aguardando aprovacao";
                approval_cv_.wait(lk, [this]() {
                    return shared_turn_.approval_resolved ||
                           turn_cancel_.load(std::memory_order_acquire) ||
                           app_exiting_.load(std::memory_order_acquire);
                });
                shared_turn_.approval_pending = false;
                leftover_ask = std::move(shared_turn_.pending_approval_ask_id);
                shared_turn_.pending_approval_pane_id.clear();
                if (!turn_cancel_.load(std::memory_order_acquire) &&
                    !app_exiting_.load(std::memory_order_acquire)) {
                    dec = shared_turn_.pending_approval_decision;
                }
            }
            if (!leftover_ask.empty()) {
                (void)space_mgr.answer_pane_ask(
                    pid, leftover_ask,
                    dec == wh::ApprovalDecision::AllowOnce          ? "Permitir 1x"
                    : dec == wh::ApprovalDecision::AllowSessionTool ? "Permitir na sessao"
                                                                    : "Negar");
            }
            if (dec == wh::ApprovalDecision::Deny) {
                std::lock_guard<std::mutex> lk(turn_mu_);
                shared_turn_.finished_shell_exit  = 3;
                shared_turn_.finished_shell_reply =
                    "$ " + cmd + "  [" + cwd + "]\n[negado pelo usuario — comando nao executado]";
                shared_turn_.turn_finished = true;
                turn_running_.store(false, std::memory_order_release);
                return;
            }
            emit_collie_beacon_async("working", cmd, store_session_id, cwd);
            auto eng_it = pane_engines.find(pid);
            if (auto* sh_eng = eng_it != pane_engines.end() ? eng_it->second.get() : nullptr) {
                std::string ck_log;
                (void)create_workspace_checkpoint(sh_eng, "auto: pre-" + compact_snippet(cmd, 20), &ck_log);
                if (!ck_log.empty()) {
                    std::lock_guard<std::mutex> lk(turn_mu_);
                    shared_turn_.live_checkpoints     = sh_eng->ledger().checkpoints();
                    shared_turn_.has_live_checkpoints = true;
                    shared_turn_.pending_logs.push_back(ck_log);
                }
            }
        }

        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.phase = "tool";
            shared_turn_.active_tool = "shell";
        }
        if (terminal_oldpwd) {
            auto result = run_terminal_process(cmd, cwd, *terminal_oldpwd);
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.terminal_result = std::move(result);
            shared_turn_.turn_finished = true;
            turn_running_.store(false, std::memory_order_release);
            return;
        }
        auto res = run_shell_command_portable(cmd, cwd, 30000);
        std::string body = res.stdout_data;
        if (!res.stderr_data.empty()) {
            if (!body.empty() && body.back() != '\n') body.push_back('\n');
            body += res.stderr_data;
        }
        if (body.size() > 8192) body = body.substr(0, 8192) + "\n... [truncado]";
        std::ostringstream oss;
        oss << "$ " << cmd << "  [" << cwd << "]";
        if (!body.empty()) {
            oss << "\n" << body;
            if (body.back() != '\n') oss << "\n";
        } else {
            oss << "\n";
        }
        oss << "(exit " << res.exit_code << " · 0 tokens LLM)";

        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.finished_shell_exit  = res.exit_code;
            shared_turn_.finished_shell_reply = oss.str();
            shared_turn_.turn_finished        = true;
        }
        turn_running_.store(false, std::memory_order_release);
    });
}

wh::ApprovalDecision LiveTuiRuntime::Impl::request_interactive_approval_from_worker(const std::string& pid,
                                                                                    const std::string& ws_dir,
                                                                                    const wh::ApprovalRequest& req) {
    std::string ask_title = "Aprovar " + req.tool_name +
                            (req.mode_label.empty() ? "" : (" [" + req.mode_label + "]"));
    std::string ask_body = req.target;
    if (!req.reason.empty()) {
        if (!ask_body.empty()) ask_body += "\n";
        ask_body += req.reason;
    }
    const std::string ask_id = space_mgr.open_pane_ask(
        pid, "permission", ask_title, ask_body,
        {"Permitir 1x", "Permitir na sessao", "Negar"});
    emit_collie_beacon_async("blocked", ask_title, store_session_id, ws_dir);

    wh::ApprovalDecision dec = wh::ApprovalDecision::Deny;
    std::string leftover_ask;
    {
        std::unique_lock<std::mutex> lk(turn_mu_);
        shared_turn_.pending_approval_req       = req;
        shared_turn_.pending_approval_ask_id    = ask_id;
        shared_turn_.pending_approval_pane_id   = pid;
        shared_turn_.approval_pending           = true;
        shared_turn_.approval_resolved          = false;
        shared_turn_.approval_resolved_remotely = false;
        shared_turn_.pending_approval_decision  = wh::ApprovalDecision::Deny;
        shared_turn_.phase                      = "aguardando aprovacao";
        shared_turn_.active_tool                = req.tool_name;
        approval_cv_.wait(lk, [this]() {
            return shared_turn_.approval_resolved ||
                   turn_cancel_.load(std::memory_order_acquire) ||
                   app_exiting_.load(std::memory_order_acquire);
        });
        shared_turn_.approval_pending = false;
        leftover_ask = std::move(shared_turn_.pending_approval_ask_id);
        shared_turn_.pending_approval_pane_id.clear();
        if (!turn_cancel_.load(std::memory_order_acquire) &&
            !app_exiting_.load(std::memory_order_acquire)) {
            dec = shared_turn_.pending_approval_decision;
        }
    }
    if (!leftover_ask.empty()) {
        (void)space_mgr.answer_pane_ask(
            pid, leftover_ask,
            dec == wh::ApprovalDecision::AllowOnce          ? "Permitir 1x"
            : dec == wh::ApprovalDecision::AllowSessionTool ? "Permitir na sessao"
                                                            : "Negar");
    }
    if (dec != wh::ApprovalDecision::Deny) {
        emit_collie_beacon_async("working", req.tool_name, store_session_id, ws_dir);
    }
    return dec;
}

void LiveTuiRuntime::Impl::start_async_subagent_task(const std::string& pid,
                                                     wh::AgentEngine* eng,
                                                     const std::string& prompt) {
    if (!eng) return;
    if (turn_running_.load(std::memory_order_acquire)) {
        app.state().status_flash = "Turno em andamento (Esc para cancelar)";
        append_chat_message(pid, wh::Role::Assistant,
                            "[subagent] turno em andamento (pressione Esc para cancelar antes de iniciar outro).");
        return;
    }
    join_previous_worker_if_done();

    auto& st = app.state();
    st.live.active = true;
    st.live.phase  = "subagent";
    st.live.active_tool = "subagent";
    st.live.live_tokens = 0;
    st.live.live_tok_s  = 0.0f;
    st.live.elapsed_sec = 0.0;
    st.live.streaming_reasoning.clear();
    st.live.streaming_content.clear();
    space_mgr.set_pane_state(pid, wh::PaneState::Working);

    wh::HarnessConfig sub_cfg = eng->config();
    sub_cfg.execution_mode = current_exec_mode;
    sub_cfg.security_mode  = cfg.security_mode;
    auto sub_provider      = eng->provider();
    const int sub_rounds   = std::min(eng->max_tool_rounds(), 16);
    const std::string ws_dir = sub_cfg.workspace_dir;
    emit_collie_beacon_async("working", "subagent: " + compact_snippet(prompt, 64), store_session_id, ws_dir);

    turn_cancel_.store(false, std::memory_order_release);
    turn_running_.store(true, std::memory_order_release);

    const auto started_tp = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(turn_mu_);
        shared_turn_ = SharedTurnState{};
        shared_turn_.pane_id          = pid;
        shared_turn_.is_subagent_task = true;
        shared_turn_.phase            = "subagent";
        shared_turn_.active_tool      = "subagent";
        shared_turn_.started_at       = started_tp;
    }

    turn_worker_ = std::thread([this, pid, prompt, sub_cfg, sub_provider, sub_rounds, ws_dir]() {
        wh::SubagentTask task;
        task.id = "tui_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() % 1000000);
        task.prompt          = prompt;
        task.max_tool_rounds = sub_rounds;
        task.keep_worktree   = false;
        task.cancel_flag     = &turn_cancel_;
        task.on_approval_request = [this, pid, ws_dir](const wh::ApprovalRequest& req) -> wh::ApprovalDecision {
            return request_interactive_approval_from_worker(pid, ws_dir, req);
        };

        wh::AgentTurnCallbacks cb;
        cb.cancel_flag         = &turn_cancel_;
        cb.on_approval_request = task.on_approval_request;
        cb.on_reasoning_delta  = [this](const std::string& delta) {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.streaming_reasoning += delta;
            if (shared_turn_.streaming_reasoning.size() > 600) {
                shared_turn_.streaming_reasoning = utf8_tail_bounded(shared_turn_.streaming_reasoning, 600);
            }
            shared_turn_.phase = "subagent";
        };
        cb.on_content_delta = [this](const std::string& delta) {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.streaming_content += delta;
            shared_turn_.phase = "subagent";
        };
        cb.on_tool_start = [this](const wh::ToolCall& tc) {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.phase       = "subagent";
            shared_turn_.active_tool = "subagent:" + tc.name;
            shared_turn_.pending_logs.push_back(
                "[subagent] ▶ " + tc.name + "(" + compact_snippet(tc.arguments_json, 72) + ")");
        };
        cb.on_tool_done = [this](const wh::ToolResult& tr) {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.pending_logs.push_back(
                std::string("[subagent] ") + (tr.exit_code == 0 ? "✓ " : "✖ ") + tr.name +
                " (exit=" + std::to_string(tr.exit_code) + ", " +
                std::to_string(tr.output.size()) + " B)");
        };
        cb.on_log = [this](const std::string& line) {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.pending_logs.push_back("[subagent] " + line);
        };

        auto res = wh::WorktreeSubagentRunner::run(task, sub_cfg, sub_provider, cb);

        std::ostringstream oss;
        oss << "[subagent " << res.id << " · " << (res.ok ? "OK" : "ERR")
            << " · tools=" << res.tool_calls << " · " << static_cast<int>(res.elapsed_ms) << "ms]";
        if (!res.error.empty()) oss << "\nErro: " << res.error;
        if (!res.git_diff_stat.empty()) oss << "\nDiff:\n" << res.git_diff_stat;
        if (!res.patch_path.empty()) {
            oss << "\nPatch salvo: " << res.patch_path
                << "\n(aplique com: git apply " << res.patch_path << ")";
        }
        if (!res.assistant_output.empty()) oss << "\n" << res.assistant_output;

        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.finished_subagent_ok      = res.ok;
            shared_turn_.finished_subagent_reply   = oss.str();
            shared_turn_.finished_subagent_summary =
                "subagent " + res.id + (res.ok ? " OK" : " ERR");
            shared_turn_.turn_finished             = true;
            shared_turn_.approval_pending          = false;
        }
        turn_running_.store(false, std::memory_order_release);
    });
}

void LiveTuiRuntime::Impl::start_async_specialist_subagent(const std::string& pid,
                                                           wh::AgentEngine* eng,
                                                           const std::string& role,
                                                           const std::string& task_prompt,
                                                           bool force_read_only) {
    if (!eng) return;
    if (turn_running_.load(std::memory_order_acquire)) {
        app.state().status_flash = "Turno em andamento (Esc para cancelar)";
        append_chat_message(pid, wh::Role::Assistant,
                            "[subagent] turno em andamento (pressione Esc para cancelar antes de iniciar outro).");
        return;
    }
    join_previous_worker_if_done();

    auto& st = app.state();
    st.live.active = true;
    st.live.phase  = "subagent";
    st.live.active_tool = "subagent:" + role;
    st.live.live_tokens = 0;
    st.live.live_tok_s  = 0.0f;
    st.live.elapsed_sec = 0.0;
    st.live.streaming_reasoning.clear();
    st.live.streaming_content.clear();
    space_mgr.set_pane_state(pid, wh::PaneState::Working);

    const std::string ws_dir = eng->config().workspace_dir;
    emit_collie_beacon_async("working", "specialist:" + role + " " + compact_snippet(task_prompt, 56),
                             store_session_id, ws_dir);

    turn_cancel_.store(false, std::memory_order_release);
    turn_running_.store(true, std::memory_order_release);

    const auto started_tp = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(turn_mu_);
        shared_turn_ = SharedTurnState{};
        shared_turn_.pane_id          = pid;
        shared_turn_.is_subagent_task = true;
        shared_turn_.phase            = "subagent";
        shared_turn_.active_tool      = "subagent:" + role;
        shared_turn_.started_at       = started_tp;
    }

    turn_worker_ = std::thread([this, pid, eng, role, task_prompt, force_read_only, ws_dir]() {
        wh::AgentTurnCallbacks cb;
        cb.cancel_flag = &turn_cancel_;
        cb.on_approval_request = [this, pid, ws_dir](const wh::ApprovalRequest& req) -> wh::ApprovalDecision {
            return request_interactive_approval_from_worker(pid, ws_dir, req);
        };
        cb.on_log = [this](const std::string& line) {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.pending_logs.push_back(line);
            if (line.rfind("[skills] ", 0) == 0) {
                shared_turn_.pending_skill_notices.push_back(line);
            }
        };

        auto res = eng->run_specialist_subagent(role, task_prompt, force_read_only, cb);

        std::ostringstream oss;
        oss << "[subagent:" << res.role
            << " · " << (res.read_only ? "read-only" : "worktree")
            << " · " << (res.ok ? "OK" : "ERR")
            << " · tools=" << res.tool_calls
            << " · ctx=" << res.tokens_used << " tok]";
        if (!res.error.empty()) oss << "\nErro: " << res.error;
        if (!res.git_diff_stat.empty()) oss << "\nDiff:\n" << res.git_diff_stat;
        if (!res.patch_path.empty()) {
            oss << "\nPatch salvo: " << res.patch_path
                << "\n(aplique com: git apply " << res.patch_path << ")";
        }
        if (!res.output.empty()) oss << "\n" << res.output;

        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.finished_subagent_ok      = res.ok;
            shared_turn_.finished_subagent_reply   = oss.str();
            shared_turn_.finished_subagent_summary =
                "subagent:" + res.role + (res.ok ? " OK" : " ERR");
            shared_turn_.turn_finished             = true;
            shared_turn_.approval_pending          = false;
        }
        turn_running_.store(false, std::memory_order_release);
    });
}

void LiveTuiRuntime::Impl::start_async_harness2_evolve(const std::string& pid,
                                                       wh::AgentEngine* eng,
                                                       const std::string& probe_task) {
    if (!eng) return;
    if (turn_running_.load(std::memory_order_acquire)) {
        app.state().status_flash = "Turno em andamento (Esc para cancelar)";
        append_chat_message(pid, wh::Role::Assistant,
                            "[harness2] turno em andamento (pressione Esc para cancelar antes de rodar evolve).");
        return;
    }
    join_previous_worker_if_done();

    auto& st = app.state();
    st.live.active = true;
    st.live.phase  = "subagent";
    st.live.active_tool = "harness2:evolve";
    st.live.live_tokens = 0;
    st.live.live_tok_s  = 0.0f;
    st.live.elapsed_sec = 0.0;
    st.live.streaming_reasoning.clear();
    st.live.streaming_content.clear();
    space_mgr.set_pane_state(pid, wh::PaneState::Working);

    const std::string ws_dir = eng->config().workspace_dir;
    emit_collie_beacon_async("working", "harness2:evolve " + compact_snippet(probe_task, 52),
                             store_session_id, ws_dir);

    turn_cancel_.store(false, std::memory_order_release);
    turn_running_.store(true, std::memory_order_release);

    const auto started_tp = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(turn_mu_);
        shared_turn_ = SharedTurnState{};
        shared_turn_.pane_id          = pid;
        shared_turn_.is_subagent_task = true;
        shared_turn_.phase            = "subagent";
        shared_turn_.active_tool      = "harness2:evolve";
        shared_turn_.started_at       = started_tp;
    }

    turn_worker_ = std::thread([this, eng, probe_task]() {
        wh::AgentTurnCallbacks cb;
        cb.cancel_flag = &turn_cancel_;
        cb.on_log = [this](const std::string& line) {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.pending_logs.push_back(line);
            if (line.rfind("[skills] ", 0) == 0) {
                shared_turn_.pending_skill_notices.push_back(line);
            }
        };

        auto evo = eng->run_propose_probe_compose(probe_task, cb);

        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.finished_subagent_ok      = evo.ok;
            shared_turn_.finished_subagent_reply   = evo.report;
            shared_turn_.finished_subagent_summary =
                "harness2 evolve (" + evo.winner + ")";
            shared_turn_.turn_finished             = true;
            shared_turn_.approval_pending          = false;
        }
        turn_running_.store(false, std::memory_order_release);
    });
}

void LiveTuiRuntime::Impl::wire_approval_callbacks() {
    // W6 Approval Modal Resolution Wiring (mirrors resolution back to Collie Ask)
    app.on_resolve_approval = [this](int decision) {
        wh::ApprovalDecision dec = wh::ApprovalDecision::Deny;
        if (decision == 1)      dec = wh::ApprovalDecision::AllowOnce;
        else if (decision == 2) dec = wh::ApprovalDecision::AllowSessionTool;
        std::string ask_id;
        std::string ask_pid;
        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            shared_turn_.pending_approval_decision  = dec;
            shared_turn_.approval_resolved          = true;
            shared_turn_.approval_pending           = false;
            shared_turn_.approval_resolved_remotely = false;
            shared_turn_.phase                      = "tool";
            ask_id  = std::move(shared_turn_.pending_approval_ask_id);
            ask_pid = std::move(shared_turn_.pending_approval_pane_id);
        }
        approval_cv_.notify_all();
        if (!ask_id.empty() && !ask_pid.empty()) {
            uint32_t ask_rev = 1;
            wh::PaneSession ps;
            if (space_mgr.get_pane(ask_pid, ps)) {
                for (const auto& a : ps.open_asks) {
                    if (a.id == ask_id && !a.resolved) {
                        ask_rev = a.revision;
                        break;
                    }
                }
            }
            wh::Json ans_json = wh::Json::object();
            ans_json["optionId"] = (decision == 1) ? "allow"
                                   : (decision == 2) ? "allow_always"
                                                     : "deny";
            auto rres = space_mgr.resolve_pane_ask_wire(ask_pid, ask_id, ask_rev, ans_json, true, "program");
            if (rres.status != wh::AskResolveStatus::Taken &&
                rres.status != wh::AskResolveStatus::Decided) {
                const char* ans_lbl = (decision == 1) ? "Permitir 1x"
                                      : (decision == 2) ? "Permitir na sessao"
                                                        : "Negar";
                (void)space_mgr.answer_pane_ask(ask_pid, ask_id, ans_lbl);
            }
        }
    };

    // W6 Esc Cancellation Wiring (mirrors cancellation back to Collie Ask)
    app.on_cancel_turn = [this]() {
        turn_cancel_.store(true, std::memory_order_release);
        std::string ask_id;
        std::string ask_pid;
        {
            std::lock_guard<std::mutex> lk(turn_mu_);
            if (shared_turn_.approval_pending) {
                shared_turn_.pending_approval_decision = wh::ApprovalDecision::Deny;
                shared_turn_.approval_resolved         = true;
                shared_turn_.approval_pending          = false;
                ask_id  = std::move(shared_turn_.pending_approval_ask_id);
                ask_pid = std::move(shared_turn_.pending_approval_pane_id);
            }
        }
        approval_cv_.notify_all();
        const std::string cancel_pid = !ask_pid.empty() ? ask_pid : space_mgr.active_pane_id();
        if (!cancel_pid.empty()) {
            (void)space_mgr.abort_pane_turn(cancel_pid);
        }
        if (app.state().approval.visible) {
            app.close_approval_modal();
        }
        app.state().status_flash = "Cancelando turno...";
    };
}

void LiveTuiRuntime::Impl::wire_diff_callbacks() {
    auto finalize_diff_decision = [this](const std::string& path, int hunk_idx, bool is_accept) {
        wh::AgentEngine* eng = active_engine();
        if (!eng) return;

        auto find_diff_idx = [](const std::vector<wh::FileDiff>& vec, const std::string& p) -> size_t {
            for (size_t i = 0; i < vec.size(); ++i) {
                if (vec[i].path == p) return i;
            }
            return std::string::npos;
        };

        const size_t ui_idx  = find_diff_idx(app.state().pending_diffs, path);
        size_t       eng_idx = find_diff_idx(eng->pending_diffs(), path);
        wh::FileDiff* ui_diff = (ui_idx != std::string::npos) ? &app.state().pending_diffs[ui_idx] : nullptr;

        if (eng_idx == std::string::npos) {
            if (!ui_diff) {
                // Already applied/removed in an earlier callback of accept_all_hunks().
                return;
            }
            eng->pending_diffs().push_back(*ui_diff);
            eng_idx = eng->pending_diffs().size() - 1;
        }
        wh::FileDiff* eng_diff = &eng->pending_diffs()[eng_idx];

        if (eng_diff->hunks.empty() && eng_diff->before_content != eng_diff->after_content) {
            wh::FileDiff computed = wh::compute_file_diff(path, eng_diff->before_content, eng_diff->after_content);
            eng_diff->hunks   = std::move(computed.hunks);
            eng_diff->added   = computed.added;
            eng_diff->removed = computed.removed;
            if (eng_diff->before_sha256.empty() && !eng_diff->is_new_file) {
                eng_diff->before_sha256 = computed.before_sha256;
            }
        }

        // Sync UI hunk decisions onto the live engine diff (never apply an un-mutated copy!)
        if (ui_diff && ui_diff->hunks.size() == eng_diff->hunks.size()) {
            for (size_t i = 0; i < ui_diff->hunks.size(); ++i) {
                if (ui_diff->hunks[i].decision != wh::HunkDecision::Pending) {
                    eng_diff->hunks[i].decision = ui_diff->hunks[i].decision;
                }
            }
        }
        const wh::HunkDecision explicit_dec = is_accept ? wh::HunkDecision::Accepted : wh::HunkDecision::Rejected;
        if (hunk_idx >= 0 && static_cast<size_t>(hunk_idx) < eng_diff->hunks.size()) {
            eng_diff->hunks[static_cast<size_t>(hunk_idx)].decision = explicit_dec;
        } else if (hunk_idx < 0) {
            for (auto& h : eng_diff->hunks) {
                if (h.decision == wh::HunkDecision::Pending) h.decision = explicit_dec;
            }
        }

        size_t pending_cnt  = 0;
        size_t accepted_cnt = 0;
        for (const auto& h : eng_diff->hunks) {
            if (h.decision == wh::HunkDecision::Pending)  ++pending_cnt;
            if (h.decision == wh::HunkDecision::Accepted) ++accepted_cnt;
        }

        // Multi-hunk diff still has undecided hunks: keep staged in engine & UI so user can finish reviewing.
        if (pending_cnt > 0) {
            app.state().pending_diffs   = eng->pending_diffs();
            app.state().active_diff_idx = static_cast<int>(eng_idx);
            return;
        }

        const bool already_applied = eng_diff->applied || eng->is_diff_applied(eng_idx);
        const std::string& ws_dir  = eng->config().workspace_dir;
        const std::filesystem::path full = std::filesystem::path(ws_dir) / path;

        // Every hunk was rejected.
        if (accepted_cnt == 0) {
            if (!already_applied) {
                (void)eng->discard_diff(eng_idx);
                const std::string msg = "[diff] rejected " + path + " (no changes written)";
                app.state().status_flash = "Rejected diff: " + path;
                app.state().terminal_logs.push_back(msg);
                sync_state();
                return;
            }

            // H1: Diff was ALREADY applied to disk -> CAS-verify and actually revert/unlink on disk!
            if (!wh::SafetyPolicy::is_path_within_workspace(ws_dir, full.string())) {
                const std::string msg = "[diff] revert error: path outside workspace: " + path;
                app.state().status_flash = msg;
                app.state().terminal_logs.push_back(msg);
                sync_state();
                return;
            }

            std::string live_disk;
            if (!read_regular_file_exact_bytes(full, live_disk) ||
                wh::Sha256::hash_hex(live_disk) != wh::Sha256::hash_hex(eng_diff->after_content)) {
                const std::string msg = "[diff] revert conflict on " + path +
                                        ": disk modified since apply (not reverted)";
                app.state().status_flash = msg;
                app.state().terminal_logs.push_back(msg);
                sync_state();
                return;
            }

            const bool is_new = eng_diff->is_new_file ||
                                (eng_diff->before_content.empty() && eng_diff->before_sha256.empty());
            if (is_new) {
                std::error_code rm_ec;
                if (!std::filesystem::remove(full, rm_ec) || rm_ec) {
                    const std::string msg = "[diff] revert error removing " + path + ": " +
                                            (rm_ec ? rm_ec.message() : "file not found");
                    app.state().status_flash = msg;
                    app.state().terminal_logs.push_back(msg);
                    sync_state();
                    return;
                }
            } else {
                std::string werr;
                if (!atomic_write_regular_file_bytes(full, eng_diff->before_content, &werr)) {
                    const std::string msg = "[diff] revert error writing " + path + ": " + werr;
                    app.state().status_flash = msg;
                    app.state().terminal_logs.push_back(msg);
                    sync_state();
                    return;
                }
                std::string verify_disk;
                if (!read_regular_file_exact_bytes(full, verify_disk) ||
                    verify_disk != eng_diff->before_content) {
                    const std::string msg = "[diff] revert verification mismatch for " + path;
                    app.state().status_flash = msg;
                    app.state().terminal_logs.push_back(msg);
                    sync_state();
                    return;
                }
            }

            (void)eng->discard_diff(eng_idx);
            const std::string msg = "[diff] reverted on disk: " + path;
            app.state().status_flash = "Reverted: " + path;
            app.state().terminal_logs.push_back(msg);
            sync_state();
            return;
        }

        const std::string expected_content = wh::apply_accepted_hunks(*eng_diff);

        // H1: Already-applied diff with full Accept or partial-hunk Accept+Reject.
        if (already_applied) {
            if (!wh::SafetyPolicy::is_path_within_workspace(ws_dir, full.string())) {
                const std::string msg = "[diff] error: path outside workspace: " + path;
                app.state().status_flash = msg;
                app.state().terminal_logs.push_back(msg);
                sync_state();
                return;
            }

            std::string live_disk;
            if (!read_regular_file_exact_bytes(full, live_disk) ||
                wh::Sha256::hash_hex(live_disk) != wh::Sha256::hash_hex(eng_diff->after_content)) {
                const std::string msg = "[diff] conflict on " + path +
                                        ": disk modified since apply";
                app.state().status_flash = msg;
                app.state().terminal_logs.push_back(msg);
                sync_state();
                return;
            }

            if (expected_content == eng_diff->after_content) {
                (void)eng->discard_diff(eng_idx);
                const std::string msg = "[diff] applied " + path + " (verified on disk)";
                app.state().status_flash = "Applied: " + path;
                app.state().terminal_logs.push_back(msg);
                sync_state();
                return;
            }

            // Partial-hunk acceptance on an already-applied diff: write ONLY Accepted hunks onto before_content!
            std::string werr;
            if (!atomic_write_regular_file_bytes(full, expected_content, &werr)) {
                const std::string msg = "[diff] error applying partial hunks to " + path + ": " + werr;
                app.state().status_flash = msg;
                app.state().terminal_logs.push_back(msg);
                sync_state();
                return;
            }
            std::string verify_disk;
            if (!read_regular_file_exact_bytes(full, verify_disk) || verify_disk != expected_content) {
                const std::string msg = "[diff] error: disk verification mismatch for " + path;
                app.state().status_flash = msg;
                app.state().terminal_logs.push_back(msg);
                sync_state();
                return;
            }
            (void)eng->discard_diff(eng_idx);
            const std::string msg = "[diff] applied accepted hunks to " + path;
            app.state().status_flash = "Applied: " + path;
            app.state().terminal_logs.push_back(msg);
            sync_state();
            return;
        }

        // Unapplied staged diff: apply via AgentEngine (with before_sha256 CAS check) and verify disk bytes.
        std::string err;
        if (eng->apply_pending_diff(path, &err)) {
            std::string verify_disk;
            if (read_regular_file_exact_bytes(full, verify_disk) && verify_disk == expected_content) {
                const std::string msg = "[diff] applied accepted hunks to " + path;
                app.state().status_flash = "Applied: " + path;
                app.state().terminal_logs.push_back(msg);
            } else {
                const std::string msg = "[diff] error: disk verification mismatch for " + path;
                app.state().status_flash = msg;
                app.state().terminal_logs.push_back(msg);
            }
        } else {
            const std::string msg = "[diff] error applying " + path + ": " + err;
            app.state().status_flash = msg;
            app.state().terminal_logs.push_back(msg);
        }
        sync_state();
    };

    app.on_accept_hunk = [finalize_diff_decision](const std::string& path, int hunk_idx) {
        finalize_diff_decision(path, hunk_idx, /*is_accept=*/true);
    };
    app.on_reject_hunk = [finalize_diff_decision](const std::string& path, int hunk_idx) {
        finalize_diff_decision(path, hunk_idx, /*is_accept=*/false);
    };
}

} // namespace wh::cli
