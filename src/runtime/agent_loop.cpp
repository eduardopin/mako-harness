#include "agent_loop_internal.hpp"
#include "harness/loop_guard.hpp"
#include "harness/diagnostics.hpp"
#include "harness/provider_failover.hpp"
#include "harness/speculative_reads.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <iterator>
#include <utility>

namespace wh {

using namespace agent_detail;

namespace {

bool prompt_likely_needs_harness2_tools(const std::string& prompt) {
    if (prompt.empty()) return false;
    std::string low;
    low.reserve(prompt.size());
    for (char c : prompt) low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    static constexpr const char* kH2Hints[] = {
        "subagent", "sub-agent", "subagente", "especialista", "specialist",
        "deleg", "paralel", "parallel", "research", "architect", "verifier",
        "studio3d", "studio 3d", "letsmarketing", "warpgrid", "squad", "agenfk",
        "harness2", "experience.md", "record_lesson", "licao", "lição", "lesson",
        "jogo", "game", "sistema", "aplicativo", "plataforma", "dashboard", "multi-arquivo"
    };
    for (const char* kw : kH2Hints) {
        if (low.find(kw) != std::string::npos) return true;
    }
    return !Harness2Manager::build_deterministic_decomposition_plan(prompt, true).empty();
}

bool prompt_likely_needs_tools(const std::string& prompt) {
    if (prompt.empty()) return false;
    if (prompt.find('/') != std::string::npos || prompt.find('\\') != std::string::npos) return true;
    std::string low;
    low.reserve(prompt.size());
    for (char c : prompt) low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    static constexpr const char* kHints[] = {
        "arquivo", "file", "pasta", "dir", "codigo", "code", "git", "branch", "commit", "diff",
        "build", "compil", "make", "test", "bug", "erro", "error", "corrig", "fix", "edit",
        "crie", "criar", "create", "gere", "gerar", "generate", "faca", "faça", "monte", "construa", "desenvolv",
        "escrev", "write", "leia", "ler", "read", "abre", "abrir", "open",
        "rode", "rodar", "exec", "run ", "cmd", "shell", "bash", "grep", "busc", "search", "find",
        "liste", "listar", "list ", "ls ", "analis", "audit", "refator", "implement", "inspec",
        "jogo", "game", "html", "svg", "canvas", "webgl", "three", "3d", "app", "site", "pagina", "script", "programa",
        "godot", "blender", "glb", "shader", "personagem", "cutscene", "cinema", "video",
        "siga", "continue", "prossiga", "retome", "entreg", "finalize", "conclu", "objetivo", "goal",
        "skill", "mcp", "tool", "plugin", "lsp", "memoria", "memory", "lembr", "projeto", "repo",
        ".cpp", ".hpp", ".py", ".ts", ".js", ".json", ".toml", ".md", ".sh", ".rs", ".go"
    };
    for (const char* kw : kHints) {
        if (low.find(kw) != std::string::npos) return true;
    }
    return false;
}

bool history_has_vision_refs(const std::vector<Message>& history) {
    for (const auto& m : history) {
        if (m.role != Role::User) continue;
        for (const auto& r : extract_media_refs_from_text(m.content)) {
            if (r.kind == "image" || r.kind == "video") return true;
        }
    }
    return false;
}

} // namespace

const char* turn_stop_reason_name(TurnStopReason reason) noexcept {
    switch (reason) {
        case TurnStopReason::Completed:       return "Completed";
        case TurnStopReason::MaxToolRounds:   return "MaxToolRounds";
        case TurnStopReason::LoopGuardWrapup: return "LoopGuardWrapup";
        case TurnStopReason::Cancelled:       return "Cancelled";
        case TurnStopReason::BudgetExceeded:  return "BudgetExceeded";
        case TurnStopReason::Error:           return "Error";
    }
    return "Error";
}

struct AgentEngine::TurnSupervision {
    AgentEngine& engine;
    CockpitSnapshot previous;
    supervisor::SupervisorTurnEvent event;
    size_t final_text_start = 0;

    supervisor::SupervisorDecision evaluate(const CockpitSnapshot& snap, int round = -1) {
        event.turn_index = engine.turn_index_;
        event.has_mid_turn = round >= 0;
        event.round_index = round >= 0 ? static_cast<uint32_t>(round) : 0;
        const auto ref_start = (engine.turn_start_.time_since_epoch().count() > 0)
                                   ? engine.turn_start_
                                   : engine.supervisor_start_;
        event.elapsed_wall_sec = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - ref_start).count();
        event.input_tokens = snap.total_reread_tokens - previous.total_reread_tokens;
        event.cache_read_tokens = snap.total_cached_tokens - previous.total_cached_tokens;
        event.output_tokens = snap.total_output_tokens - previous.total_output_tokens;
        event.cumulative_cost_usd = snap.session_cost_usd;
        event.just_compacted = snap.handoff_count != previous.handoff_count;
        event.has_warpgrid = event.warpgrid.online;
        auto decision = engine.supervisor_funnel_.evaluate(event);

        // Keep evidence across batches. Never replay calls, reasoning, usage or a stale KV sample
        // on the next batch or on an early exit before another provider response.
        if (event.has_mid_turn) {
            previous = snap;
            event.tool_calls.clear();
            event.thinking_text.clear();
            event.warpgrid = {};
        }
        return decision;
    }

    // Returns true only for a hard stop. Other interventions allow a corrected tool request.
    bool finish_batch(int round, const TurnCallbacks& cb, TurnResult& res, std::string& output) {
        const auto decision = evaluate(engine.cockpit_.snapshot(), round);
        using Action = supervisor::DecisionAction;
        using Layer = supervisor::SupervisorLayer;
        const bool blocked = decision.action == Action::HardStop;
        const bool intervene = decision.action == Action::Intervene || blocked;
        if (decision.action == Action::Warn || intervene) {
            const auto& alert = res.mid_turn_supervisor_alerts.emplace_back(
                "[supervisor][mid-turn] round=" + std::to_string(event.round_index) + " " +
                supervisor::action_name(decision.action) + " " + decision.signal_code + " " + decision.reason);
            if (cb.on_log) cb.on_log(alert);
        }
        const auto layer = decision.triggered_layer;
        if (intervene && (layer == Layer::L1 || layer == Layer::L2 || layer == Layer::L4)) {
            output += "\n[MAKO:SUPERVISOR] " + decision.signal_code + ". ";
            output += blocked ? "Pare as ferramentas e resuma o que foi verificado."
                              : "Nao repita a chamada. Mude de estrategia ou conclua com as evidencias atuais.";
        }
        return blocked;
    }
};

AgentEngine::TurnResult AgentEngine::run_turn(const std::string& user_prompt,
                                              const TurnCallbacks& cb,
                                              int max_tool_rounds,
                                              bool preview_edits) {
    std::error_code ec;
    const auto root = std::filesystem::weakly_canonical(cfg_.workspace_dir.empty() ? "." : cfg_.workspace_dir, ec);
    const std::string workspace = ec ? cfg_.workspace_dir : root.string();
    const std::string session_id = cfg_.resume_session_id.empty()
        ? "workspace-" + Sha256::hash_hex(workspace, 16) : cfg_.resume_session_id;
    const auto& ctx = supervisor_funnel_.context();
    if (ctx.session_id != session_id || ctx.workspace_root != workspace) {
        supervisor::SessionContextMeta meta;
        meta.session_id = meta.trajectory_id = session_id;
        meta.workspace_root = workspace;
        meta.allowed_scope_paths.push_back(workspace);
        meta.objective_text = user_prompt;
        supervisor_funnel_.begin_session(std::move(meta));
        supervisor_start_ = std::chrono::steady_clock::now();
    }
    // Always measure active turn wall-time from the start of THIS turn so idle hours
    // between user messages never falsely trip l1.wall_time_cap on the first tool call.
    turn_start_ = std::chrono::steady_clock::now();

    // One exit for supervision, including cancellation, provider errors and forced wrap-ups.
    TurnSupervision supervision{*this, cockpit_.snapshot(), {}};
    auto res = run_tool_rounds(user_prompt, cb, max_tool_rounds, preview_edits, supervision);
    if (!res.ok && res.stop_reason != TurnStopReason::BudgetExceeded) {
        res.stop_reason = cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed)
                            ? TurnStopReason::Cancelled : TurnStopReason::Error;
    }
    auto& ev = supervision.event;
    // The public transcript includes tool preambles. Only assess the answer after the last batch.
    ev.assistant_text = res.assistant_text.substr(std::min(supervision.final_text_start, res.assistant_text.size()));
    if (res.ok && ev.assistant_text.size() >= 80) ev.delta_progress = 0.6;
    res.last_test_passed_after_edit = ev.evidence.last_test_after_last_edit && ev.evidence.last_test_exit_code == 0;
    res.supervisor_verdict = supervision.evaluate(res.cockpit);
    const auto& dec = res.supervisor_verdict;
    const auto& l5 = dec.layers[4];
    if (dec.is_alert() || l5.triggered) {
        res.supervisor_alert = "[⚠ Supervisor " + std::string(supervisor::layer_name(dec.triggered_layer)) +
                               "] " + dec.reason;
        // L7 selects only the highest score. Preserve an independent L5 mismatch as well.
        if (l5.triggered && dec.triggered_layer != l5.layer) res.supervisor_alert += " | " + l5.reason;
        if (cb.on_log) cb.on_log("[supervisor] " + std::string(supervisor::action_name(dec.action)) +
                                 " " + dec.signal_code + " " + res.supervisor_alert);
    } else if (!res.mid_turn_supervisor_alerts.empty()) {
        res.supervisor_alert = res.mid_turn_supervisor_alerts.back();
    }
    return res;
}

AgentEngine::TurnResult AgentEngine::run_tool_rounds(const std::string& user_prompt,
                                                     const TurnCallbacks& cb,
                                                     int max_tool_rounds,
                                                     bool preview_edits,
                                                     TurnSupervision& supervision) {
    TurnResult res;
    const auto chat_provider = FailoverProvider::configured(provider_, cfg_);
    res.provider_endpoint_used = cfg_.endpoint;
    auto& event = supervision.event;
    auto charge_request = [&] {
        if (!cb.budget) return true;
        auto stop = cb.budget->charge ? cb.budget->charge(res.round_usage.back(), res.error)
                                      : TurnStopReason::Completed;
        if (stop == TurnStopReason::Completed && std::chrono::steady_clock::now() >= cb.budget->deadline) {
            res.error = "wall_exceeded";
            stop = TurnStopReason::BudgetExceeded;
        }
        if (stop == TurnStopReason::Completed) return true;
        res.ok = false;
        res.stop_reason = stop;
        res.cockpit = cockpit_.snapshot();
        return false;
    };
    ++turn_index_;

    // Append user message to append-only history (Zone 2).
    Message um;
    um.role         = Role::User;
    um.content      = user_prompt;
    um.turn_index   = turn_index_;
    um.timestamp_ms = now_ms();
    um.token_count  = tokenizer_.count_message_tokens(um);
    history_.push_back(std::move(um));
    refresh_context_count();

    auto count_fn = [this](const std::string& s) { return tokenizer_.count_tokens(s); };
    const bool slim_local_turn = is_live_local_warpgrid(cfg_, provider_);
    if (slim_local_turn) {
        // Refresh live WarpGrid HiCache telemetry BEFORE deciding compaction/handoff
        poll_warpgrid_status(false, &event.warpgrid);
    }
    // Pre-flight vision guard: the active checkpoint is known to be text-only, so image attachments
    // become a short text notice in history (never sent as image_url, never re-sent later).
    if (vision_input_known_disabled()) {
        const size_t omitted = sanitize_history_vision_media();
        if (omitted > 0 && cb.on_log) {
            cb.on_log("[vision] Modelo ativo sem encoder de visao (vision_enabled=false): " +
                      std::to_string(omitted) +
                      " imagem(ns) omitida(s) do envio; o texto do pedido segue normalmente.");
        }
    }
    const std::string turn_recall_block = memory_.build_dynamic_recall_block(
        RecallQuery{user_prompt, {}, "", true, true, false, 5}, 1800);
    const std::string turn_experience_block = harness2_.build_situational_experience_block(
        user_prompt, 3u, slim_local_turn ? 600u : 1200u);

    // Deterministic sticky session cache key (WarpGrid RadixPrefixCache + OpenAI/OpenRouter prompt_cache_key)
    std::string session_cache_key;
    {
        Sha256 h;
        h.update("mako-v4-session-cache\n");
        h.update(cfg_.model_name);
        h.update("\n");
        h.update(frozen_prefix_);
        session_cache_key = "mako-" + Sha256::hex(h.finalize(), 24);
    }

    const int configured_rounds =
        (cfg_.max_tool_rounds > 0) ? cfg_.max_tool_rounds : default_max_tool_rounds_;
    const int effective_max_rounds =
        (max_tool_rounds < 0) ? std::max(1, configured_rounds) : std::max(0, max_tool_rounds);
    int tool_batches_executed = 0;
    int trunc_recoveries = 0;
    int loop_recoveries = 0;
    int overflow_recoveries = 0;
    int vision_recoveries = 0;
    static constexpr int kMaxVisionRecoveries   = 1;
    static constexpr int kMaxTruncRecoveries    = 2;
    static constexpr int kMaxLoopRecoveries     = 2;
    static constexpr int kMaxOverflowRecoveries = 2;
    static constexpr int kMaxToolForceRetries   = 2;
    int tool_force_retries = 0;
    uint32_t round_max_output = (cfg_.max_output_tokens > 0) ? cfg_.max_output_tokens : 8192u;
    float round_temp_override = -1.0f;
    float round_dry_override = -1.0f;
    int   round_think_budget_override = 0;
    int   round_reserve_answer_override = 0;
    std::string trunc_recovery_nudge;
    bool force_tools_next_round = false;
    bool force_tool_choice_required = false;
    bool prev_round_emitted_text = false;
    char last_emitted_char = '\0';
    std::string accumulated_assistant_text;

    // Deterministic Zero-Token Skill Auto-Loader (only on top-level turns — never pollute focused sub-agents!)
    std::vector<std::string> auto_activated_skills;
    const std::string turn_auto_skills_block =
        (g_mako_subagent_depth == 0)
            ? build_auto_loaded_skills_block(
                  skills_, user_prompt,
                  /*max_skills=*/2u,
                  /*max_bytes_per_skill=*/slim_local_turn ? 2400u : 3200u,
                  &auto_activated_skills)
            : std::string{};
    if (!auto_activated_skills.empty() && cb.on_log) {
        std::string names;
        for (size_t i = 0; i < auto_activated_skills.size(); ++i) {
            if (i > 0) names += ", ";
            names += auto_activated_skills[i];
        }
        cb.on_log("[skills] auto-ativadas " + std::to_string(auto_activated_skills.size()) +
                  " skill(s) (de " + std::to_string(skills_.size()) + " carregadas): " + names);
    }

    // Automatic Squad Multi-Agent Orchestration (Arquiteto -> Builder -> Verificador)
    // Activates on complex multi-file missions in live sessions (never inside nested subagents or MockProvider unit tests).
    const bool is_mock_turn =
        (cfg_.provider == "mock") || (dynamic_cast<const MockProvider*>(provider_.get()) != nullptr);
    const std::string initial_decomp_plan =
        Harness2Manager::build_deterministic_decomposition_plan(user_prompt, slim_local_turn);
    const bool explicit_squad =
        (user_prompt.rfind("/squad", 0) == 0 || user_prompt.rfind("[SQUAD]", 0) == 0);
    const bool is_active_goal_turn =
        (user_prompt.rfind("[MAKO:ACTIVE_GOAL", 0) == 0);
    const bool squad_mission_active =
        !cb.budget && // auxiliary requests do not report per-request usage
        !is_active_goal_turn &&
        (!slim_local_turn || explicit_squad) &&
        (g_mako_subagent_depth == 0) &&
        !is_mock_turn &&
        (execution_mode_ != AgentExecutionMode::Plan) &&
        (effective_max_rounds >= 6) &&
        (!initial_decomp_plan.empty() || explicit_squad);

    std::string squad_architect_blueprint;
    if (squad_mission_active && !(cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed))) {
        const uint32_t ctx_k = ((cfg_.ctx_hard_limit > 0) ? cfg_.ctx_hard_limit : 131072u) / 1024u;
        if (cb.on_log) {
            cb.on_log("[squad] Missao Squad ativada (ctx " + std::to_string(ctx_k) +
                      "K) — dividindo em 3 sub-sessoes: Arquiteto -> Builder -> Verificador");
            cb.on_log("[agente:architect] Sub-sessao isolada iniciada: desenhando modulos, arquivos e contratos...");
        }
        ledger_.set_plan_steps({
            PlanStep{"squad-1", "Arquiteto: desenhar arquitetura e contratos", StepStatus::InProgress},
            PlanStep{"squad-2", "Builder: implementar modulos no workspace", StepStatus::Pending},
            PlanStep{"squad-3", "Verificador: auditar arquivos e sintaxe", StepStatus::Pending},
        });
        const std::string arch_prompt =
            "Voce e o Arquiteto da Missao Squad. NAO escreva codigo completo ainda. "
            "Em no maximo 12 linhas objetivas, defina:\n"
            "1) Pasta destino e lista exata de arquivos a criar (4 a 6 arquivos modulares)\n"
            "2) Responsabilidade e contrato (funcoes/globais exportadas) de cada arquivo\n"
            "3) Ordem de criacao e checagem final.\n\nPedido do usuario:\n" + user_prompt;
        auto arch_res = run_specialist_subagent("architect", arch_prompt, /*force_read_only=*/true, cb);
        if (arch_res.ok && !arch_res.output.empty()) {
            squad_architect_blueprint = truncate_bounded(arch_res.output, 1600u);
            if (cb.on_log) {
                cb.on_log("[agente:architect] Blueprint aprovado em sub-sessao isolada (" +
                          std::to_string(squad_architect_blueprint.size()) + " B) · +25 XP");
            }
        } else if (cb.on_log) {
            cb.on_log("[agente:architect] Seguindo direto para o Builder com decomposicao deterministica.");
        }
        ledger_.set_plan_steps({
            PlanStep{"squad-1", "Arquiteto: desenhar arquitetura e contratos", StepStatus::Done},
            PlanStep{"squad-2", "Builder: implementar modulos no workspace", StepStatus::InProgress},
            PlanStep{"squad-3", "Verificador: auditar arquivos e sintaxe", StepStatus::Pending},
        });
        if (cb.on_log) {
            cb.on_log("[agente:builder] Iniciando construcao dos modulos no workspace...");
        }
    }

    auto is_warpgrid_loop_note = [](const std::string& txt) -> bool {
        size_t s = 0;
        while (s < txt.size() && std::isspace(static_cast<unsigned char>(txt[s]))) ++s;
        std::string low;
        low.reserve(std::min<size_t>(txt.size() - s, 80u));
        for (size_t i = s; i < txt.size() && low.size() < 80u; ++i) {
            low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(txt[i]))));
        }
        return low.rfind("[warpgrid] stopped a repetition loop", 0) == 0 ||
               low.rfind("[warpgrid] stopped repetition loop", 0) == 0 ||
               low.rfind("[warpgrid] loop detected", 0) == 0;
    };

    auto is_context_overflow_error = [](const std::string& e) -> bool {
        std::string low = e;
        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return low.find("context") != std::string::npos ||
               low.find("max_seq_len") != std::string::npos ||
               low.find("too many tokens") != std::string::npos ||
               low.find("prompt is too long") != std::string::npos ||
               low.find("sequence length") != std::string::npos ||
               low.find("n_ctx") != std::string::npos ||
               low.find("kv cache") != std::string::npos;
    };

    // Build turn-stable context suffix ONCE before round 0 (skills + architect blueprint + decomposition + protocol)
    // and keep it byte-identical across ALL tool rounds (0..N) of this turn so WarpGrid RadixPrefixCache hits
    // ~95%+ on round 0 -> round 1 -> ... -> round N (instead of busting cache when an ephemeral round-0 tail vanishes!).
    std::string turn_stable_tail;
    {
        auto gs = ledger_.capture_git_state();
        if (gs.is_git_repo) {
            turn_stable_tail = "[live_git branch=" + gs.branch + " head=" + gs.head_sha +
                               " mod=" + std::to_string(gs.modified_files.size()) + "]";
        }
        if (!turn_recall_block.empty()) {
            if (!turn_stable_tail.empty()) turn_stable_tail += "\n\n";
            turn_stable_tail += turn_recall_block;
        }
        if (!turn_experience_block.empty()) {
            if (!turn_stable_tail.empty()) turn_stable_tail += "\n\n";
            turn_stable_tail += turn_experience_block;
        }
        if (!turn_auto_skills_block.empty()) {
            if (!turn_stable_tail.empty()) turn_stable_tail += "\n\n";
            turn_stable_tail += turn_auto_skills_block;
        }
        if (!squad_architect_blueprint.empty()) {
            if (!turn_stable_tail.empty()) turn_stable_tail += "\n\n";
            turn_stable_tail += "[SQUAD:ARCHITECT_BLUEPRINT]\n"
                                "Siga exatamente este blueprint definido pela sub-sessao Arquiteto (crie todos os arquivos listados com write_file):\n" +
                                squad_architect_blueprint;
        }
        if (!initial_decomp_plan.empty() && g_mako_subagent_depth == 0) {
            if (!turn_stable_tail.empty()) turn_stable_tail += "\n\n";
            turn_stable_tail += initial_decomp_plan;
        }
        if (slim_local_turn && g_mako_subagent_depth == 0 &&
            prompt_requires_tool_action(user_prompt, execution_mode_)) {
            if (!turn_stable_tail.empty()) turn_stable_tail += "\n\n";
            turn_stable_tail +=
                "[HARNESS:TOOL_PROTOCOL]\n"
                "Use tools reais (write_file, edit_file, read_file, run_command, grep_search, list_files, load_skill, invoke_subagent) "
                "para executar a tarefa no workspace. NAO cole codigo no chat no lugar de chamar write_file/edit_file. "
                "Pense de forma ultra-concisa (max 4 linhas) e chame write_file imediatamente — NUNCA rascunhe codigo inteiro dentro do pensamento. "
                "Se necessario, voce tambem pode emitir: <tool_call>{\"name\":\"write_file\",\"arguments\":{\"path\":\"...\",\"content\":\"...\"}}</tool_call>";
        }
    }
    // Keep the tail on the message itself: the guardian re-appends it on every later turn, so this
    // user message's wire bytes never change and the warm prefix after it survives turn 2..N.
    if (!turn_stable_tail.empty() && !history_.empty() && history_.back().role == Role::User) {
        history_.back().wire_suffix = std::move(turn_stable_tail);
        history_.back().token_count = tokenizer_.count_message_tokens(history_.back());
        refresh_context_count();
    }
    LoopGuard loop_guard;
    bool force_final_wrapup = false; // sticky: once set, the rest of the turn runs without tools
    // Server-reported context plus what was appended since. 0 = not known yet. A compaction rewrites the
    // cockpit value, so ctx_is_from_server() turns false until the next usage report.
    uint32_t server_ctx_tokens = 0;
    auto ctx_is_from_server = [&]() {
        return server_ctx_tokens > 0 && cockpit_.snapshot().ctx_used_tokens == server_ctx_tokens;
    };

    for (int round = 0; round <= effective_max_rounds; ++round) {
        const uint32_t hard_ctx_limit = (cfg_.ctx_hard_limit > 0) ? cfg_.ctx_hard_limit : 65536u;

        // Fix B2 + Append-Only Prefix Cache Preservation:
        // NEVER mutate the middle of history_ on every tool round — mutating even 1 old message
        // busts WarpGrid's RadixPrefixCache and forces a full 15K+ token re-prefill on every single turn!
        // Only prune in a SINGLE batch when real context/HiCache pressure hits (>= 65% effective or HiCache >= 70%).
        const auto pre_snap = cockpit_.snapshot();
        const bool hicache_compact_due = cockpit_.should_hicache_compact(cfg_.hicache_compact_pct);
        const bool pressure =
            (pre_snap.effective_ctx_pct >= 65.0f) ||
            (hard_ctx_limit > 8192u && pre_snap.ctx_used_tokens + 12288u >= hard_ctx_limit) ||
            hicache_compact_due;
        ThreeTierCompactor::MicrocompactDecision mc_dec;
        auto pr = compactor_.run_payback_gated_microcompact(
            history_, turn_index_, cfg_, count_fn, 4.0, pressure, &mc_dec);
        if (pr.pruned_count > 0) {
            cockpit_.record_pruned(pr.pruned_count);
            cockpit_.record_compaction_savings(pr.tokens_saved);
            refresh_context_count();
            if (cb.on_log) {
                cb.on_log("[N0-microcompact] externalized " + std::to_string(pr.pruned_count) +
                          " tool output(s), saved ~" + std::to_string(pr.tokens_saved) +
                          " tok (" + mc_dec.reason + ")");
            }
        }

        // Batch-only intra-turn pruning ONLY under real pressure (keeps history_ strictly append-only
        // with ~95%+ RadixPrefixCache hit rate during normal multi-round tool loops!).
        if (round >= 2 && pressure && history_.size() > 4u) {
            auto ipr = compactor_.prune_intra_turn_tool_outputs(history_, /*keep_recent_messages=*/4u, cfg_, count_fn);
            if (ipr.pruned_count > 0) {
                cockpit_.record_pruned(ipr.pruned_count);
                cockpit_.record_compaction_savings(ipr.tokens_saved);
                refresh_context_count();
                if (cb.on_log) {
                    cb.on_log("[N0-intraturn] batch-pruned " + std::to_string(ipr.pruned_count) +
                              " oversized tool output(s), saved ~" + std::to_string(ipr.tokens_saved) + " tok");
                }
            }
        }

        // Level 2 silent auto-handoff if effective_ctx_pct >= threshold (default 75%)
        // OR WarpGrid HiCache >= hicache_handoff_pct (default 80%) or safe slot token ceiling!
        const auto hc_snap = cockpit_.snapshot();
        const bool due_to_hicache =
            hc_snap.warpgrid_connected && hc_snap.kv_blocks_total > 0 &&
            (hc_snap.hicache_usage_pct >= cfg_.hicache_handoff_pct ||
             (hc_snap.hicache_safe_token_limit > 0 && hc_snap.ctx_used_tokens >= hc_snap.hicache_safe_token_limit));
        if (!history_.empty() &&
            cockpit_.should_auto_handoff(cfg_.auto_handoff_effective_pct, cfg_.hicache_handoff_pct)) {
            auto pkt = trigger_handoff(cb, due_to_hicache);
            res.handoff_triggered = true;
            event.post_compaction_summary = pkt.smol_summary;
            if (cb.on_log) {
                if (due_to_hicache) {
                    cb.on_log("[HiCache-N2] KV " + std::to_string(static_cast<int>(hc_snap.hicache_usage_pct + 0.5f)) +
                              "% (" + std::to_string(hc_snap.kv_blocks_used) + "/" +
                              std::to_string(hc_snap.kv_blocks_total) + " blk · " +
                              (hc_snap.hicache_tier.empty() ? "HiCache" : hc_snap.hicache_tier) +
                              ") — auto-handoff #" + std::to_string(pkt.seq) + " compactou " +
                              std::to_string(pkt.prev_ctx_tokens) + " -> " +
                              std::to_string(pkt.new_ctx_tokens) + " tok (Zone 1 preservada)");
                } else {
                    cb.on_log("[N2-handoff] #" + std::to_string(pkt.seq) + " compacted " +
                              std::to_string(pkt.prev_ctx_tokens) + " -> " +
                              std::to_string(pkt.new_ctx_tokens) + " tok (prefix preserved)");
                }
            }
        }

        // Build 3-zone guarded prompt (Zone 1 frozen 64-tok prefix | Zone 2 history | Zone 3 dynamic tail).
        // The guardian appends each message's immutable wire_suffix, so rounds and turns share one prefix.
        std::string dyn_tail;
        if (!trunc_recovery_nudge.empty() &&
            (history_.empty() || history_.back().role != Role::Tool)) {
            dyn_tail = trunc_recovery_nudge;
            trunc_recovery_nudge.clear();
        }
        const bool at_round_cap = !force_final_wrapup && tool_batches_executed > 0 && round == effective_max_rounds;
        const bool wrapup_round = force_final_wrapup || at_round_cap;
        if (wrapup_round) {
            res.stop_reason = force_final_wrapup ? TurnStopReason::LoopGuardWrapup : TurnStopReason::MaxToolRounds;
            dyn_tail = std::string("[MAKO:WRAP_UP] ") +
                       (at_round_cap ? "Limite de rodadas de tools atingido. "
                                     : "Inspecao repetitiva sem progresso: tools encerradas neste turno. ") +
                       "NAO chame mais tools. Responda agora, em texto curto: (1) o que foi concluido; "
                       "(2) o que falta e os proximos passos.";
        }
        PrefixCacheGuardian::VerifyResult vr;
        auto wire_msgs = guardian_.build_guarded_messages(frozen_prefix_, history_, dyn_tail, tokenizer_, &vr);
        cockpit_.record_prefix_state(
            guardian_.frozen_token_count(), guardian_.frozen_block_count(),
            guardian_.mutation_count(), guardian_.last_mutation_block(), guardian_.last_mutation_reason());

        // Compute schemas BEFORE pre-flight check so tool-schema token overhead is included in the ceiling!
        std::vector<std::pair<std::string, std::string>> schemas;
        const bool slim_local = is_live_local_warpgrid(cfg_, provider_);
        const bool is_mock_provider =
            (cfg_.provider == "mock") || (dynamic_cast<const MockProvider*>(provider_.get()) != nullptr);
        if (slim_local) {
            const bool need_h2 = prompt_likely_needs_harness2_tools(user_prompt);
            const bool need_tools = sticky_local_tools_active_ || (round > 0) || force_tools_next_round ||
                                    (history_.size() > 1u) ||
                                    need_h2 || prompt_likely_needs_tools(user_prompt) ||
                                    !Harness2Manager::build_deterministic_decomposition_plan(user_prompt, true).empty();
            if (need_tools) {
                // Pre-connect & promote explicitly mentioned (or game-factory) trusted local MCP
                // servers BEFORE round 0 builds schemas, keeping WarpGrid's RadixPrefixCache frozen
                // from token 0 instead of invalidating the entire prefix on round 1 after tool_search.
                if (round == 0 && !sticky_local_tools_active_) {
                    if (auto* mcp_mgr = tools_.mcp_manager()) {
                        std::string low_p = user_prompt;
                        for (char& ch : low_p) {
                            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                        }
                        for (const auto& srv : mcp_mgr->servers()) {
                            if (!srv.trusted) continue;
                            std::string low_n = srv.name;
                            for (char& ch : low_n) {
                                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                            }
                            const bool mentioned = (low_p.find(low_n) != std::string::npos);
                            const bool is_game_srv = (low_n == "mako-game-factory") &&
                                (low_p.find("jogo") != std::string::npos || low_p.find("game") != std::string::npos ||
                                 low_p.find("godot") != std::string::npos || low_p.find("glb") != std::string::npos ||
                                 low_p.find("cutscene") != std::string::npos || low_p.find("retro64") != std::string::npos ||
                                 low_p.find("3dstudio") != std::string::npos);
                            if (mentioned || is_game_srv) {
                                if (mcp_mgr->connect_server(srv.name, 4000)) {
                                    tools_.promote_mcp_server_tools(srv.name);
                                }
                            }
                        }
                    }
                }
                // Once tools activate in a local WarpGrid session, keep the exact same sorted schema
                // block across turns so WarpGrid's RadixPrefixCache stays frozen (minimizing TTFT!).
                sticky_local_tools_active_ = true;
                schemas = tools_.get_tool_schemas(/*include_extended=*/false);
                auto ext_schemas = tools_.get_tool_schemas(/*include_extended=*/true);
                auto maybe_add = [&](const char* tname) {
                    for (const auto& kv : schemas) {
                        if (kv.first == tname) return;
                    }
                    for (const auto& kv : ext_schemas) {
                        if (kv.first == tname) {
                            schemas.push_back(kv);
                            return;
                        }
                    }
                };
                maybe_add("write_file");
                maybe_add("load_skill");
                maybe_add("tool_search");
                maybe_add("read_artifact");
                // Expose up to 16 local/workspace MCP tools directly so local Qwen 35B can call
                // high-level domain tools (e.g. mako-game-factory) without wasting rounds on tool_search.
                size_t mcp_added = 0;
                for (const auto& kv : ext_schemas) {
                    if (mcp_added >= 16u) break;
                    if (kv.first.rfind("mcp_", 0) == 0 || kv.first.rfind("mcp__", 0) == 0) {
                        bool exists = false;
                        for (const auto& cur : schemas) {
                            if (cur.first == kv.first) { exists = true; break; }
                        }
                        if (!exists) {
                            schemas.push_back(kv);
                            ++mcp_added;
                        }
                    }
                }
                if (need_h2) {
                    // Do NOT expose invoke_subagent on single-slot local WarpGrid: it serializes on 1 slot,
                    // breaks prefix cache, and forces Plan-mode read-only prompts in non-git workspaces.
                    maybe_add("update_steps");
                    maybe_add("record_lesson");
                }
            }
        } else if (!is_mock_provider) {
            // Live Frontier Cloud economy (Claude / GPT / Gemini / OpenRouter / DeepInfra):
            // Keep deterministic sorted core+editing+load_skill schemas directly callable!
            auto all_ext = tools_.get_tool_schemas(/*include_extended=*/true);
            for (auto& kv : all_ext) {
                schemas.push_back(std::move(kv));
            }
        } else {
            schemas = tools_.get_tool_schemas(/*include_extended=*/true);
            auto mem_schemas = memory_.tool_schemas_json();
            schemas.insert(schemas.end(),
                           std::make_move_iterator(mem_schemas.begin()),
                           std::make_move_iterator(mem_schemas.end()));
        }

        if (cb.budget) std::erase_if(schemas, [](const auto& s) { return s.first == "invoke_subagent"; });
        if (wrapup_round) schemas.clear();

        uint32_t schema_tokens = 0;
        for (const auto& kv : schemas) {
            schema_tokens += tokenizer_.count_tokens(kv.second);
        }
        uint32_t est_prompt_tokens = tokenizer_.count_messages_tokens(wire_msgs) + schema_tokens;

        // Pre-flight hard context & WarpGrid HiCache guard:
        // NEVER let a prompt overflow either server max_seq_len OR WarpGrid HiCache slot capacity!
        const auto pf_snap = cockpit_.snapshot();
        uint32_t effective_ceiling = hard_ctx_limit;
        bool hicache_ceiling_active = false;
        if (pf_snap.warpgrid_connected && pf_snap.hicache_slot_token_budget >= 4096u &&
            pf_snap.hicache_slot_token_budget < effective_ceiling) {
            effective_ceiling = pf_snap.hicache_slot_token_budget;
            hicache_ceiling_active = true;
        }
        const bool exceeds_hicache_safe =
            pf_snap.warpgrid_connected && pf_snap.hicache_safe_token_limit >= 2048u &&
            est_prompt_tokens >= pf_snap.hicache_safe_token_limit;

        if (((effective_ceiling > 4096u && est_prompt_tokens + 4096u >= effective_ceiling) || exceeds_hicache_safe) &&
            !history_.empty()) {
            const bool hc_trigger = hicache_ceiling_active || exceeds_hicache_safe;
            auto pkt = trigger_handoff(cb, hc_trigger);
            res.handoff_triggered = true;
            event.post_compaction_summary = pkt.smol_summary;
            if (cb.on_log) {
                cb.on_log(std::string(hc_trigger ? "[HiCache-preflight] " : "[N2-preflight] ") +
                          "contexto proximo do teto (" + std::to_string(est_prompt_tokens) +
                          "/" + std::to_string(effective_ceiling) + " tok) -> handoff #" + std::to_string(pkt.seq));
            }
            wire_msgs = guardian_.build_guarded_messages(frozen_prefix_, history_, dyn_tail, tokenizer_, &vr);
            est_prompt_tokens = tokenizer_.count_messages_tokens(wire_msgs) + schema_tokens;

            // Escalation: if kept tail STILL puts us near effective_ceiling, force full clean auto-handoff (0 tail).
            if (est_prompt_tokens + 3072u >= effective_ceiling ||
                (pf_snap.warpgrid_connected && pf_snap.hicache_safe_token_limit >= 2048u &&
                 est_prompt_tokens >= pf_snap.hicache_safe_token_limit)) {
                auto full_pkt = compactor_.perform_auto_handoff(
                    history_, ledger_, guardian_.frozen_token_count(), count_fn, nullptr, cfg_);
                if (full_pkt.prev_ctx_tokens > full_pkt.new_ctx_tokens) {
                    cockpit_.record_compaction_savings(
                        static_cast<uint64_t>(full_pkt.prev_ctx_tokens - full_pkt.new_ctx_tokens));
                }
                cockpit_.record_handoff(hc_trigger);
                event.post_compaction_summary = full_pkt.smol_summary;
                (void)hooks_.run_on_handoff(full_pkt);
                refresh_context_count();
                if (cb.on_log) {
                    cb.on_log(std::string(hc_trigger ? "[HiCache-preflight-full] " : "[N2-preflight-full] ") +
                              "compactacao total #" + std::to_string(full_pkt.seq) +
                              " (" + std::to_string(full_pkt.prev_ctx_tokens) + " -> " +
                              std::to_string(full_pkt.new_ctx_tokens) + " tok)");
                }
                wire_msgs = guardian_.build_guarded_messages(frozen_prefix_, history_, dyn_tail, tokenizer_, &vr);
                est_prompt_tokens = tokenizer_.count_messages_tokens(wire_msgs) + schema_tokens;
            }
        }
        if (!ctx_is_from_server()) cockpit_.record_context_tokens(est_prompt_tokens);
        if (cb.on_cockpit_update) cb.on_cockpit_update(cockpit_.snapshot());

        // Dynamically clamp per-round max_output_tokens to fit safely inside remaining context & HiCache budget
        const uint32_t remaining_ctx =
            (effective_ceiling > est_prompt_tokens + 256u) ? (effective_ceiling - est_prompt_tokens - 256u) : 512u;
        HarnessConfig round_cfg = cfg_;
        round_cfg.vision_input_disabled = vision_input_known_disabled();
        round_cfg.max_output_tokens = std::min<uint32_t>(round_max_output, remaining_ctx);
        if (round_temp_override >= 0.0f) {
            round_cfg.temperature = round_temp_override;
        }

        std::string acc_content, acc_reasoning, err;
        std::vector<ToolCall> acc_calls;
        UsageStats last_usage;
        bool got_usage = false;

        // Paperclip budget governance check before sending request
        auto bdec = check_budget_governance(governance_, cockpit_.snapshot().weighted_burn);
        if (!bdec.allowed) {
            res.ok = false;
            res.error = bdec.reason;
            res.cockpit = cockpit_.snapshot();
            return res;
        }
        if (bdec.warning_only && cb.on_log && !bdec.reason.empty()) {
            cb.on_log("[governance] " + bdec.reason);
        }

        const int64_t span_start_ms = now_ms();
        // One span per LLM request, including the ones that fail, are cancelled or get retried.
        auto record_llm_span = [&](bool span_ok, uint32_t est_completion_tokens, const std::string& span_error) {
            if (!trace_exporter_.is_enabled()) return;
            const auto snap = cockpit_.snapshot();
            TraceSpan sp;
            sp.trace_id          = trace_id_.empty() ? (trace_id_ = generate_trace_id()) : trace_id_;
            sp.span_id           = generate_span_id();
            sp.name              = "mako.llm.turn";
            sp.model             = cfg_.model_name;
            sp.profile_id        = snap.active_profile_id;
            sp.start_ms          = span_start_ms;
            sp.end_ms            = now_ms();
            sp.prompt_tokens     = got_usage ? last_usage.prompt_tokens : est_prompt_tokens;
            sp.cached_tokens     = got_usage ? last_usage.cached_tokens : 0;
            sp.completion_tokens = got_usage ? last_usage.completion_tokens : est_completion_tokens;
            sp.verdict           = verdict_name(snap.verdict);
            sp.ok                = span_ok;
            sp.error             = span_error;
            if (!trace_exporter_.record_span(sp) && cb.on_log) {
                cb.on_log("[trace] warning: failed to write span to " + trace_exporter_.output_path());
            }
        };

        if (cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed)) {
            res.ok = false;
            res.error = "Cancelled by user";
            res.cockpit = cockpit_.snapshot();
            return res;
        }

        const auto stream_t0 = std::chrono::steady_clock::now();
        bool saw_first_token = false;
        std::chrono::steady_clock::time_point first_tok_t{};
        uint64_t live_reasoning_toks = 0;
        uint64_t live_output_toks    = 0;

        if (cb.on_live_tokens) {
            LiveTokenStats st;
            st.phase = "prefill";
            cb.on_live_tokens(st);
        }

        auto est_chunk_toks = [](const std::string& delta) -> uint64_t {
            if (delta.empty()) return 0;
            return std::max<uint64_t>(1u, static_cast<uint64_t>((delta.size() + 3) / 4));
        };

        bool ok = false;
        bool round_emitted_text = false;
        bool round_truncated = false;
        bool round_loop_stopped = false;
        SpeculativeReadPool reads(*this, cb);
        if (wrapup_round) reads.discard();
        std::string round_loop_detail;
        const bool can_retry_loop =
            (loop_recoveries < kMaxLoopRecoveries && round < effective_max_rounds);
        bool round_failover = false;
        std::string round_endpoint;
        {
            StreamCancelScope cancel_scope(cb.cancel_flag);
            CompletionOptions call_opts;
            if (cb.budget) call_opts.deadline = cb.budget->deadline;
            call_opts.on_log = cb.on_log;
            call_opts.on_failover = [&](const std::string& endpoint) {
                res.failover_used = true;
                res.provider_endpoint_used = endpoint;
                round_failover = true;
                round_endpoint = endpoint;
                last_usage = UsageStats{};
                got_usage = false;
            };
            if (reads.enabled()) {
                call_opts.on_tool_call_ready = [&](size_t index, const ToolCall& tc) {
                    reads.submit(index, tc);
                };
            }
            call_opts.cache_write           = true;
            call_opts.priority              = "interactive";
            call_opts.cache_key             = session_cache_key;
            call_opts.dry_multiplier        = round_dry_override;
            // Disciplined thinking budget on local WarpGrid tool-calling rounds:
            // 512 tok on round 0 (architecture/plan), 256 tok on follow-up tool rounds (round >= 1)
            // so the model doesn't burn 30-40s per file write in hidden <think> before calling write_file.
            int eff_round_think = round_think_budget_override;
            if (eff_round_think == 0 && slim_local && (!schemas.empty() || wrapup_round)) {
                eff_round_think = (round == 0) ? 512 : 256;
            }
            call_opts.thinking_budget       = eff_round_think;
            call_opts.reserve_answer_tokens = round_reserve_answer_override;
            if (force_tool_choice_required && !schemas.empty() && !slim_local) {
                call_opts.tool_choice = "required";
            }
            force_tool_choice_required = false;
            const bool expired = std::chrono::steady_clock::now() >= call_opts.deadline;
            if (expired || (cb.budget && cb.budget->before_request &&
                !cb.budget->before_request(est_prompt_tokens, round_cfg.max_output_tokens, res.error))) {
                if (expired) res.error = "wall_exceeded";
                res.ok = false;
                res.stop_reason = TurnStopReason::BudgetExceeded;
                res.cockpit = cockpit_.snapshot();
                return res;
            }
            ok = chat_provider->stream_chat_with_options(
                wire_msgs, schemas, round_cfg, call_opts,
                [&](const ProviderChunk& ch) {
                    if (cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed)) {
                        return;
                    }
                    if (ch.finish_reason == "length" ||
                        ch.finish_reason == "max_tokens" ||
                        ch.finish_reason == "MAX_TOKENS") {
                        round_truncated = true;
                    }
                    if (ch.warpgrid_loop_detected) {
                        round_loop_stopped = true;
                        if (!ch.warpgrid_loop_detail.empty()) {
                            round_loop_detail = ch.warpgrid_loop_detail;
                        }
                    }
                    bool emitted_delta = false;
                    std::string cur_phase;
                    if (!ch.reasoning_delta.empty()) {
                        acc_reasoning += ch.reasoning_delta;
                        live_reasoning_toks += est_chunk_toks(ch.reasoning_delta);
                        cur_phase = "thinking";
                        emitted_delta = true;
                        if (cb.on_reasoning_delta) cb.on_reasoning_delta(ch.reasoning_delta);
                    }
                    if (!ch.content_delta.empty()) {
                        const bool suppress_wg_loop_note =
                            can_retry_loop && acc_content.empty() && acc_calls.empty() &&
                            is_warpgrid_loop_note(ch.content_delta);
                        acc_content += ch.content_delta;
                        live_output_toks += est_chunk_toks(ch.content_delta);
                        cur_phase = "generating";
                        emitted_delta = true;
                        if (!suppress_wg_loop_note) {
                            if (!round_emitted_text) {
                                round_emitted_text = true;
                                if (prev_round_emitted_text &&
                                    last_emitted_char != '\n' &&
                                    ch.content_delta.front() != '\n') {
                                    if (cb.on_content_delta) cb.on_content_delta("\n");
                                }
                            }
                            last_emitted_char = ch.content_delta.back();
                            prev_round_emitted_text = true;
                            if (cb.on_content_delta) cb.on_content_delta(ch.content_delta);
                        }
                    }
                    if (emitted_delta && cb.on_live_tokens) {
                        const auto now_tp = std::chrono::steady_clock::now();
                        if (!saw_first_token) {
                            saw_first_token = true;
                            first_tok_t = now_tp;
                        }
                        const int64_t total_elapsed_ms =
                            std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - stream_t0).count();
                        const double decode_s =
                            std::max(0.05, std::chrono::duration<double>(now_tp - first_tok_t).count());
                        const uint64_t total_out = live_reasoning_toks + live_output_toks;
                        LiveTokenStats st;
                        st.phase            = cur_phase;
                        st.reasoning_tokens = live_reasoning_toks;
                        st.output_tokens    = live_output_toks;
                        st.total_tokens     = total_out;
                        st.elapsed_ms       = total_elapsed_ms;
                        st.tok_per_sec      = static_cast<float>(static_cast<double>(total_out) / decode_s);
                        cb.on_live_tokens(st);
                    }
                    if (round_truncated || round_loop_stopped) reads.discard();
                    for (const auto& tc : ch.tool_calls) {
                        if (tc.arguments_json.starts_with("__MAKO_TRUNCATED_TOOL_CALL__:")) reads.discard();
                        reads.submit(acc_calls.size(), tc);
                        acc_calls.push_back(tc);
                    }
                    if (ch.has_usage) {
                        // An explicit bill may arrive separately from the token counters.
                        const auto billed = ch.usage.billed_usd ? ch.usage.billed_usd : last_usage.billed_usd;
                        if (!got_usage || ch.usage.prompt_tokens || ch.usage.completion_tokens)
                            last_usage = ch.usage;
                        last_usage.billed_usd = billed;
                        got_usage = true;
                    }
                },
                err);
        }

        const bool cancelled = cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed);
        if (!ok || cancelled || acc_calls.empty()) reads.discard();
        if (!ok || cancelled) {
            // Count failed requests as rounds too, without inventing usage for them.
            if (!got_usage) last_usage.measured = false;
            last_usage.failover_used = round_failover;
            last_usage.provider_endpoint = round_endpoint;
            res.round_usage.push_back(last_usage);
            record_llm_span(false, tokenizer_.count_tokens(acc_reasoning + acc_content),
                            cancelled ? "Cancelled by user" : (err.empty() ? "provider request failed" : err));
            if (!charge_request()) return res;
        }
        if (!ok) {
            // Universal vision-rejection recovery (any backend, no /status needed): the server refused
            // image input. Strip image refs from EVERY user message in history so the session is never
            // bricked by re-sending the same image_url, remember the capability for this endpoint+model,
            // and retry this turn once as text only.
            if (is_vision_unsupported_error(err) && vision_recoveries < kMaxVisionRecoveries &&
                history_has_vision_refs(history_)) {
                ++vision_recoveries;
                set_vision_input_disabled(true);
                const size_t removed = sanitize_history_vision_media();
                if (cb.on_log) {
                    cb.on_log("[vision] O servidor recusou a imagem (" + err +
                              "): o modelo ativo nao tem encoder de visao. " + std::to_string(removed) +
                              " anexo(s) de imagem removido(s) do historico; reenviando o turno so com texto...");
                }
                // Replay the SAME round (same dyn_tail/tool decisions); bounded by kMaxVisionRecoveries.
                --round;
                continue;
            }
            // Emergency Context-Overflow Recovery: if provider rejected request due to context length,
            // force a clean N2 auto-handoff (0 kept tail) and retry seamlessly instead of aborting!
            if (is_context_overflow_error(err) &&
                overflow_recoveries < kMaxOverflowRecoveries &&
                round < effective_max_rounds && !history_.empty()) {
                ++overflow_recoveries;
                auto full_pkt = compactor_.perform_auto_handoff(
                    history_, ledger_, guardian_.frozen_token_count(), count_fn, nullptr, cfg_);
                cockpit_.record_handoff();
                event.post_compaction_summary = full_pkt.smol_summary;
                (void)hooks_.run_on_handoff(full_pkt);
                refresh_context_count();
                res.handoff_triggered = true;
                if (cb.on_log) {
                    cb.on_log("[N2-emergency] Erro de contexto do servidor (" + err +
                              ") — compactacao total #" + std::to_string(full_pkt.seq) + " (" +
                              std::to_string(full_pkt.prev_ctx_tokens) + " -> " +
                              std::to_string(full_pkt.new_ctx_tokens) + " tok) e retry (" +
                              std::to_string(overflow_recoveries) + "/" +
                              std::to_string(kMaxOverflowRecoveries) + ")...");
                }
                if (cb.on_auto_handoff) cb.on_auto_handoff(full_pkt);
                if (cb.on_cockpit_update) cb.on_cockpit_update(cockpit_.snapshot());
                continue;
            }
            res.ok = false;
            res.error = err.empty() ? "provider request failed" : err;
            res.cockpit = cockpit_.snapshot();
            return res;
        }
        if (cancelled) {
            res.ok = false;
            res.error = "Cancelled by user";
            res.cockpit = cockpit_.snapshot();
            return res;
        }

        // Canonicalize any weak-model alias names on native tool calls (e.g. "bash" -> "run_command", "create_file" -> "write_file").
        for (auto& tc : acc_calls) {
            tc.name = canonicalize_tool_name(tc.name);
        }

        // Multi-format Harness Tool-Call Fallback Extractor (empowers weak tool-calling models).
        if (acc_calls.empty() && !acc_content.empty()) {
            extract_xml_tool_calls(acc_content, acc_calls, turn_index_, round);
            if (!acc_calls.empty() && cb.on_log) {
                cb.on_log("[harness:tool-parser] resgatada(s) " + std::to_string(acc_calls.size()) +
                          " chamada(s) de tool em formato texto (" + acc_calls[0].name + ")");
            }
        }

        const bool synthetic_loop_note_only =
            (acc_calls.empty() && !acc_content.empty() && is_warpgrid_loop_note(acc_content));
        const bool loop_stop_failure =
            (acc_calls.empty() && (synthetic_loop_note_only || (round_loop_stopped && acc_content.empty())));
        const bool empty_truncated_failure =
            (!loop_stop_failure && acc_calls.empty() && round_truncated && acc_content.empty());
        const bool tool_enforcement_failure =
            (!loop_stop_failure && !empty_truncated_failure && !round_truncated &&
             !is_mock_provider && g_mako_subagent_depth == 0 &&
             acc_calls.empty() && tool_batches_executed == 0 &&
             tool_force_retries < kMaxToolForceRetries && round < effective_max_rounds &&
             (prompt_requires_tool_action(user_prompt, execution_mode_) ||
              assistant_claimed_action_without_tools(acc_content)));
        const bool reached_round_cap_before_batch =
            (!force_final_wrapup && !acc_calls.empty() && tool_batches_executed >= effective_max_rounds);
        // A wrap-up round must end in text: ignore stray tool calls and never return an empty answer.
        const bool wrapup_without_answer =
            (wrapup_round && !loop_stop_failure && !empty_truncated_failure &&
             (!acc_calls.empty() || acc_content.find_first_not_of(" \t\r\n") == std::string::npos));
        const bool stop_without_batch = reached_round_cap_before_batch || wrapup_without_answer;

        if (!acc_content.empty() && !loop_stop_failure && !tool_enforcement_failure) {
            if (!accumulated_assistant_text.empty() &&
                accumulated_assistant_text.back() != '\n' &&
                acc_content.front() != '\n') {
                accumulated_assistant_text.push_back('\n');
            }
            accumulated_assistant_text += acc_content;
        }

        uint32_t am_tokens = 0;
        if (stop_without_batch) {
            // H7: Do NOT execute an (N+1)-th tool batch and do NOT leave orphaned tool_calls in history_!
            const std::string limit_note =
                (reached_round_cap_before_batch || at_round_cap)
                    ? "[mako] Reached max tool rounds limit (" + std::to_string(effective_max_rounds) +
                          " rounds, " + std::to_string(res.tool_calls_executed) + " tool call(s) executed)."
                    : "[mako] Loop guard ended the turn: repeated calls without progress (" +
                          std::to_string(res.tool_calls_executed) + " tool call(s) executed).";
            if (cb.on_content_delta) {
                if (prev_round_emitted_text && last_emitted_char != '\n') {
                    cb.on_content_delta("\n");
                }
                cb.on_content_delta(limit_note);
            }
            if (cb.on_log) cb.on_log(limit_note);

            if (!accumulated_assistant_text.empty()) {
                if (accumulated_assistant_text.back() != '\n') accumulated_assistant_text.push_back('\n');
                accumulated_assistant_text += limit_note;
            } else {
                accumulated_assistant_text = limit_note;
            }

            Message am;
            am.role         = Role::Assistant;
            am.content      = acc_content.empty()
                                  ? limit_note
                                  : (acc_content + (acc_content.back() == '\n' ? "" : "\n") + limit_note);
            am.reasoning    = acc_reasoning;
            am.turn_index   = turn_index_;
            am.timestamp_ms = now_ms();
            am.token_count  = tokenizer_.count_message_tokens(am);
            am_tokens       = am.token_count;
            history_.push_back(std::move(am));
        } else if (!empty_truncated_failure && !loop_stop_failure && !tool_enforcement_failure) {
            Message am;
            am.role         = Role::Assistant;
            am.content      = acc_content;
            am.reasoning    = acc_reasoning;
            am.tool_calls   = acc_calls;
            am.turn_index   = turn_index_;
            am.timestamp_ms = now_ms();
            am.token_count  = tokenizer_.count_message_tokens(am);
            am_tokens       = am.token_count;
            history_.push_back(std::move(am));
        } else {
            am_tokens = tokenizer_.count_tokens(acc_reasoning);
        }

        // Completion usage already includes reasoning. Supply text to L3 without charging L1 twice.
        event.thinking_text += acc_reasoning;
        // A cost-only stream can carry a usage object with no token counters.
        if (cb.budget && got_usage && !last_usage.prompt_tokens && !last_usage.completion_tokens) {
            last_usage.prompt_tokens = est_prompt_tokens;
            last_usage.completion_tokens = am_tokens;
            last_usage.measured = false;
        }
        if (got_usage) {
            if (last_usage.prompt_tokens > 0) {
                tokenizer_.reconcile_usage(est_prompt_tokens, last_usage.prompt_tokens);
            }
            last_usage.failover_used = round_failover;
            last_usage.provider_endpoint = round_endpoint;
            res.round_usage.push_back(last_usage);
            cockpit_.record_turn_usage(last_usage, now_ms());
        } else {
            UsageStats synth;
            synth.prompt_tokens     = est_prompt_tokens;
            synth.cached_tokens     = 0; // the server reported nothing; a frozen prefix is not a cache hit
            synth.measured          = false;
            synth.completion_tokens = am_tokens;
            synth.failover_used     = round_failover;
            synth.provider_endpoint = round_endpoint;
            res.round_usage.push_back(synth);
            cockpit_.record_turn_usage(synth, now_ms());
        }
        // Settle each request before any retry, tool (including writes), or final answer.
        if (!charge_request()) return res;
        poll_warpgrid_status(false, &event.warpgrid);
        refresh_context_count();
        // The server's token count is authoritative in both directions (it also drops after compaction).
        if (got_usage && last_usage.prompt_tokens > 0) {
            server_ctx_tokens = last_usage.prompt_tokens + last_usage.completion_tokens;
            cockpit_.record_context_tokens(server_ctx_tokens);
        }
        const auto turn_snap = cockpit_.snapshot();
        record_llm_span(!empty_truncated_failure && !loop_stop_failure, am_tokens,
                        loop_stop_failure         ? "repetition loop stopped by the server"
                        : empty_truncated_failure ? "output truncated before any answer"
                                                  : "");
        if (cb.on_cockpit_update) cb.on_cockpit_update(turn_snap);

        if (loop_stop_failure) {
            if (!cfg_.workspace_dir.empty()) {
                harness2_.record_lesson(
                    "WarpGrid repetition loop on complex generation",
                    "Keep <think> concise, cap thinking_budget, use gentle code-safe DRY (allowed_length>=12) only on loop recovery, and split output into small modular files via write_file.",
                    round_loop_detail.empty() ? "auto-recovered in AgentLoop" : round_loop_detail);
            }
            if (loop_recoveries < kMaxLoopRecoveries && round < effective_max_rounds) {
                ++loop_recoveries;
                round_temp_override = std::clamp(
                    std::max(cfg_.temperature, 0.55f) + 0.15f * static_cast<float>(loop_recoveries),
                    0.65f, 0.90f);
                round_dry_override = 0.35f + 0.15f * static_cast<float>(loop_recoveries);
                round_think_budget_override = (loop_recoveries == 1) ? 1536 : 512;
                round_reserve_answer_override = 4096;
                force_tools_next_round = true;
                trunc_recovery_nudge =
                    "[mako] O servidor interrompeu um loop de repeticao antes da resposta final" +
                    (round_loop_detail.empty() ? std::string("") : (" (" + round_loop_detail + ")")) +
                    ". Mantenha o raciocinio (<think>) muito curto, evite repetir texto ou matrizes literais gigantes, "
                    "e execute agora um passo pequeno e modular (ex.: crie um arquivo por vez via write_file).";
                if (cb.on_log) {
                    cb.on_log("[mako] Loop de repeticao detectado pelo WarpGrid" +
                              (round_loop_detail.empty() ? std::string("") : (" (" + round_loop_detail + ")")) +
                              " — ajustando temp=" + std::to_string(round_temp_override).substr(0, 4) +
                              ", DRY=" + std::to_string(round_dry_override).substr(0, 4) +
                              ", think_budget=" + std::to_string(round_think_budget_override) +
                              " e retomando automaticamente (" + std::to_string(loop_recoveries) +
                              "/" + std::to_string(kMaxLoopRecoveries) + ")...");
                }
                continue;
            }
            if (!accumulated_assistant_text.empty()) {
                res.ok                  = true;
                res.full_assistant_text = accumulated_assistant_text;
                res.assistant_text      = accumulated_assistant_text;
                res.cockpit             = cockpit_.snapshot();
                return res;
            }
            res.ok                  = false;
            res.error               = "WarpGrid repetition loop persisted after " +
                                      std::to_string(loop_recoveries) + " automatic recovery attempt(s)" +
                                      (round_loop_detail.empty() ? std::string("") : (" (" + round_loop_detail + ")"));
            res.full_assistant_text = accumulated_assistant_text;
            res.assistant_text      = accumulated_assistant_text;
            res.cockpit             = cockpit_.snapshot();
            return res;
        }

        if (tool_enforcement_failure) {
            ++tool_force_retries;
            force_tools_next_round = true;
            sticky_local_tools_active_ = true;
            force_tool_choice_required = true;
            trunc_recovery_nudge =
                "[HARNESS:TOOL_REQUIRED] Voce respondeu apenas com texto sem chamar nenhuma tool real. "
                "NAO cole codigo no chat nem descreva o que faria — execute AGORA a primeira chamada de tool real "
                "(write_file, edit_file, read_file, run_command, grep_search, list_files ou load_skill). "
                "Se o tool calling nativo falhar, emita exatamente neste formato:\n"
                "<tool_call>{\"name\":\"write_file\",\"arguments\":{\"path\":\"...\",\"content\":\"...\"}}</tool_call>";
            if (cb.on_log) {
                cb.on_log("[harness:tool-enforce] modelo respondeu sem chamar tools numa tarefa de acao — forcando uso de tools (" +
                          std::to_string(tool_force_retries) + "/" + std::to_string(kMaxToolForceRetries) + ")...");
            }
            continue;
        }

        if (empty_truncated_failure) {
            const bool is_mock_prov = (dynamic_cast<const MockProvider*>(provider_.get()) != nullptr);
            if (!is_mock_prov && trunc_recoveries < kMaxTruncRecoveries && round < effective_max_rounds) {
                ++trunc_recoveries;
                const uint32_t next_max = std::min<uint32_t>(
                    std::max<uint32_t>(round_max_output * 2u, 16384u),
                    std::min<uint32_t>(32768u, remaining_ctx));
                round_max_output = std::max<uint32_t>(round_max_output, next_max);
                force_tools_next_round = true;
                trunc_recovery_nudge =
                    "[mako] Sua geracao anterior atingiu o limite de max_tokens (" +
                    std::to_string(round_cfg.max_output_tokens) +
                    " tok) antes de emitir a resposta final/tool call. "
                    "Mantenha o raciocinio (<think>) curto e entregue agora a resposta objetiva ou crie arquivos modulares menores via write_file.";
                if (cb.on_log) {
                    cb.on_log("[mako] Saida truncada em " + std::to_string(round_cfg.max_output_tokens) +
                              " tok — elevando teto para " + std::to_string(round_max_output) +
                              " tok e retomando automaticamente (" + std::to_string(trunc_recoveries) +
                              "/" + std::to_string(kMaxTruncRecoveries) + ")...");
                }
                continue;
            }
            if (!accumulated_assistant_text.empty()) {
                res.ok                  = true;
                res.full_assistant_text = accumulated_assistant_text;
                res.assistant_text      = accumulated_assistant_text;
                res.cockpit             = cockpit_.snapshot();
                return res;
            }
            res.ok                  = false;
            res.error               = "Model output truncated at max_tokens before completing response/tool call";
            res.full_assistant_text = accumulated_assistant_text;
            res.assistant_text      = accumulated_assistant_text;
            res.cockpit             = cockpit_.snapshot();
            return res;
        }

        if (stop_without_batch) {
            res.hit_max_rounds      = reached_round_cap_before_batch || at_round_cap;
            if (res.hit_max_rounds) res.stop_reason = TurnStopReason::MaxToolRounds;
            res.full_assistant_text = accumulated_assistant_text;
            res.assistant_text      = accumulated_assistant_text;
            res.cockpit             = cockpit_.snapshot();
            return res;
        }

        if (acc_calls.empty()) {
            // Seamless auto-continue if a long text/code response was cut mid-stream at max_tokens!
            if (round_truncated && !acc_content.empty() &&
                trunc_recoveries < kMaxTruncRecoveries && round < effective_max_rounds) {
                ++trunc_recoveries;
                const uint32_t next_max = std::min<uint32_t>(
                    std::max<uint32_t>(round_max_output * 2u, 16384u),
                    std::min<uint32_t>(32768u, remaining_ctx));
                round_max_output = std::max<uint32_t>(round_max_output, next_max);
                trunc_recovery_nudge =
                    "[mako] Sua resposta foi interrompida por max_tokens. Continue exatamente de onde parou, sem repetir o texto anterior.";
                if (cb.on_log) {
                    cb.on_log("[mako] Resposta atingiu max_tokens — continuando automaticamente (" +
                              std::to_string(trunc_recoveries) + "/" + std::to_string(kMaxTruncRecoveries) + ")...");
                }
                continue;
            }
            // Squad Phase 3: Independent Verifier sub-session when a complex multi-file mission wrote files
            if (squad_mission_active && res.tool_calls_executed > 0 &&
                !(cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed))) {
                ledger_.set_plan_steps({
                    PlanStep{"squad-1", "Arquiteto: desenhar arquitetura e contratos", StepStatus::Done},
                    PlanStep{"squad-2", "Builder: implementar modulos no workspace", StepStatus::Done},
                    PlanStep{"squad-3", "Verificador: auditar arquivos e sintaxe", StepStatus::InProgress},
                });
                if (cb.on_log) {
                    cb.on_log("[agente:verifier] Sub-sessao isolada iniciada: auditando arquivos entregues e integridade...");
                }
                std::string ver_prompt =
                    "Voce e o Verificador independente (estritamente read-only) da Missao Squad. "
                    "Use APENAS list_files e read_file (NAO chame run_command, write_file ou edit_file — sao bloqueadas nesta sessao read-only). "
                    "Confira em no maximo 2 rodadas se todos os arquivos pedidos foram criados e se nao ha erros obvios de sintaxe ou referencias quebradas. "
                    "Responda em no maximo 4 linhas curtas com: VEREDITO (APROVADO ou AJUSTE) + lista do que validou.\n\n"
                    "Pedido original:\n" + user_prompt;
                auto ver_res = run_specialist_subagent("verifier", ver_prompt, /*force_read_only=*/true, cb);
                ledger_.set_plan_steps({
                    PlanStep{"squad-1", "Arquiteto: desenhar arquitetura e contratos", StepStatus::Done},
                    PlanStep{"squad-2", "Builder: implementar modulos no workspace", StepStatus::Done},
                    PlanStep{"squad-3", "Verificador: auditar arquivos e sintaxe", ver_res.ok ? StepStatus::Done : StepStatus::Failed},
                });
                if (ver_res.ok && !ver_res.output.empty()) {
                    const std::string ver_block =
                        "\n\n---\n🛡️ **Auditoria Independente (Sub-sessão Verificador):**\n" +
                        truncate_bounded(ver_res.output, 800u);
                    if (cb.on_content_delta) cb.on_content_delta(ver_block);
                    accumulated_assistant_text += ver_block;
                    if (cb.on_log) {
                        cb.on_log("[agente:verifier] Auditoria independente concluida · +35 XP");
                    }
                }
            }
            res.full_assistant_text = accumulated_assistant_text;
            res.assistant_text = !accumulated_assistant_text.empty() ? accumulated_assistant_text : acc_content;
            res.cockpit = cockpit_.snapshot();
            return res;
        }

        if (round_truncated) {
            const uint32_t next_max = std::min<uint32_t>(
                std::max<uint32_t>(round_max_output * 2u, 16384u),
                std::min<uint32_t>(32768u, remaining_ctx));
            round_max_output = std::max<uint32_t>(round_max_output, next_max);
        }

        ++tool_batches_executed;
        const LoopGuard::RoundVerdict loop_verdict = loop_guard.observe_round(acc_calls);
        if (!loop_verdict.warning.empty() && cb.on_log) {
            cb.on_log("[loop-guard] " + std::to_string(loop_guard.consecutive_same_template()) +
                      " comando(s) com a mesma estrutura, " +
                      std::to_string(loop_guard.consecutive_readonly_rounds()) + " rodada(s) so de leitura" +
                      (loop_verdict.force_wrapup ? " — encerrando com resposta final" : ""));
        }
        if (loop_verdict.force_wrapup) force_final_wrapup = true;

        auto emit_live_tool_stats = [&](const std::string& tool_name) {
            if (!cb.on_live_tokens) return;
            const auto now_tp = std::chrono::steady_clock::now();
            LiveTokenStats st;
            st.phase            = "tool";
            st.active_tool      = tool_name;
            st.reasoning_tokens = live_reasoning_toks;
            st.output_tokens    = live_output_toks;
            st.total_tokens     = live_reasoning_toks + live_output_toks;
            st.elapsed_ms       = std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - stream_t0).count();
            if (saw_first_token) {
                const double decode_s =
                    std::max(0.05, std::chrono::duration<double>(now_tp - first_tok_t).count());
                st.tok_per_sec = static_cast<float>(static_cast<double>(st.total_tokens) / decode_s);
            }
            cb.on_live_tokens(st);
        };

        auto finalize_tool_result = [&](const ToolCall& tc,
                                        ToolResult& tr,
                                        const FileDiff& diff,
                                        bool has_diff) {
            record_supervisor_result(event, tc, tr, diff, preview_edits);
            const std::string noop_note = loop_guard.observe_result(tc, tr.output, tr.exit_code);
            const bool long_output = tr.output.size() > 2048;
            std::vector<DiagnosticEntry> diagnostics;
            if (tr.exit_code != 0 && !tr.pruned) diagnostics = extract_error_diagnostics(tr.output);
            if (tc.name == "run_command" || tc.name == "grep_search" || tc.name == "list_files") {
                // Context Mode / LeanREA evidence-first output compression (65-92% token savings on both WarpGrid & Frontier!)
                const size_t comp_thresh = (tc.name == "run_command") ? 3600u : 4200u;
                if (!tr.pruned && tr.output.size() > comp_thresh) {
                    const uint32_t pre_tok = tokenizer_.count_tokens(tr.output);
                    auto co = compress_tool_output(tr.output, 3600);
                    if (co.savings_pct >= 15.0f) {
                        const uint32_t post_tok = tokenizer_.count_tokens(co.text);
                        if (pre_tok > post_tok) {
                            cockpit_.record_compaction_savings(static_cast<uint64_t>(pre_tok - post_tok));
                        }
                        tr.output = co.text;
                    }
                }
            }

            // Fix B2 + H2 (Ingestion-time offload): compress/offload oversized raw tool outputs to
            // .mako/artifacts/<sha12>.txt BEFORE appending to Zone 2 history_ (append-only immutable!).
            // Exempt explicit read/inspection tools so content the model just read is NEVER hidden/recursively stubbed!
            const bool exempt_from_ingest_offload =
                (tc.name == "read_file" || tc.name == "read_file_hashline" ||
                 tc.name == "read_artifact" || tc.name == "tool_search" ||
                 tc.name == "load_skill");
            if (!tr.pruned && !exempt_from_ingest_offload) {
                const uint32_t pre_offload_toks = tokenizer_.count_tokens(tr.output);
                auto off = compactor_.offload_tool_output_on_ingest(tc.name, tr.output, cfg_, count_fn);
                if (off.offloaded) {
                    const uint32_t post_offload_toks = tokenizer_.count_tokens(off.content);
                    if (pre_offload_toks > post_offload_toks) {
                        cockpit_.record_compaction_savings(static_cast<uint64_t>(pre_offload_toks - post_offload_toks));
                    }
                    tr.output      = std::move(off.content);
                    tr.artifact_id = std::move(off.artifact_id);
                    tr.pruned      = true;
                    cockpit_.record_pruned(1);
                }
            } else if (!tr.artifact_id.empty()) {
                cockpit_.record_pruned(1);
            }
            // Extract before either compression pass, publish only after offload.
            if (!diagnostics.empty() && (long_output || tr.pruned || !tr.artifact_id.empty()))
                tr.output.insert(0, format_error_diagnostics_block(diagnostics));
            if (!noop_note.empty()) tr.output += "\n" + noop_note;
            // Parallel reads also finalize in request order. At the last result every tool has
            // been recorded, and the directive still fits before token counting and publication.
            if (event.tool_calls.size() == acc_calls.size()) {
                if (!loop_verdict.warning.empty()) tr.output += "\n" + loop_verdict.warning;
                event.assistant_text = acc_content;
                supervision.final_text_start = accumulated_assistant_text.size();
                if (supervision.finish_batch(round, cb, res, tr.output)) force_final_wrapup = true;
            }

            tr.token_count = tokenizer_.count_tokens(tr.output);
            if (cb.on_tool_done) cb.on_tool_done(tr);
            if (cb.on_log) {
                cb.on_log("[tool] " + tc.name + " exit=" + std::to_string(tr.exit_code) +
                          " (" + std::to_string(tr.token_count) + " tok)" +
                          (has_diff ? (" diff +" + std::to_string(diff.added) + " -" + std::to_string(diff.removed)) : ""));
            }

            Message tm;
            tm.role         = Role::Tool;
            tm.tool_call_id = tc.id;
            tm.tool_name    = tc.name;
            tm.tool_summary = summarize_tool_target(tc);
            tm.content      = tr.output;
            tm.pruned       = tr.pruned;
            tm.artifact_id  = tr.artifact_id;
            tm.turn_index   = turn_index_;
            tm.timestamp_ms = now_ms();
            tm.token_count  = tokenizer_.count_message_tokens(tm);
            const uint32_t added_tokens = tm.token_count;
            history_.push_back(std::move(tm));
            if (ctx_is_from_server()) {
                server_ctx_tokens += added_tokens;
                cockpit_.record_context_tokens(server_ctx_tokens);
            } else {
                refresh_context_count();
            }
        };

        if (!execute_tool_batch(acc_calls, cb, preview_edits, round_truncated, res, reads,
                                emit_live_tool_stats, finalize_tool_result)) {
            return res;
        }
        if (loop_guard.repeated_failure_wrapup()) {
            force_final_wrapup = true;
            if (cb.on_log) cb.on_log("[loop-guard] Falhas consecutivas — encerrando com resposta final");
        } else if (loop_guard.identical_wrapup()) {
            force_final_wrapup = true;
            if (cb.on_log) cb.on_log("[loop-guard] " + std::to_string(LoopGuard::kIdenticalForceStrikes) +
                                     " rodadas com chamadas e resultados identicos — encerrando com resposta final");
        }
    }

    // Round limit reached while model was still requesting tools: never return raw Role::Tool
    // stdout as if it were the assistant's final answer.
    const std::string limit_note =
        "[mako] Reached max tool rounds limit (" + std::to_string(effective_max_rounds) +
        " rounds, " + std::to_string(res.tool_calls_executed) + " tool call(s) executed).";
    if (cb.on_content_delta) {
        if (prev_round_emitted_text && last_emitted_char != '\n') {
            cb.on_content_delta("\n");
        }
        cb.on_content_delta(limit_note);
    }
    if (cb.on_log) cb.on_log(limit_note);

    if (!accumulated_assistant_text.empty()) {
        if (accumulated_assistant_text.back() != '\n') accumulated_assistant_text.push_back('\n');
        accumulated_assistant_text += limit_note;
    } else {
        accumulated_assistant_text = limit_note;
    }

    Message lim_msg;
    lim_msg.role         = Role::Assistant;
    lim_msg.content      = limit_note;
    lim_msg.turn_index   = turn_index_;
    lim_msg.timestamp_ms = now_ms();
    lim_msg.token_count  = tokenizer_.count_message_tokens(lim_msg);
    history_.push_back(std::move(lim_msg));
    refresh_context_count();

    res.hit_max_rounds      = true;
    res.stop_reason         = TurnStopReason::MaxToolRounds;
    res.full_assistant_text = accumulated_assistant_text;
    res.assistant_text      = accumulated_assistant_text;
    res.cockpit             = cockpit_.snapshot();
    return res;
}

} // namespace wh
