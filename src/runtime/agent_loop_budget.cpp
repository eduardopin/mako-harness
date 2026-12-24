#include "agent_loop_internal.hpp"
#include "harness/lsp_client.hpp"
#include "harness/mcp_runtime.hpp"
#include "harness/worktree_subagent.hpp"

#include <algorithm>
#include <chrono>
#include <sstream>
#include <utility>

namespace wh {

using namespace agent_detail;

namespace agent_detail {

std::string truncate_bounded(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    return s.substr(0, max_bytes) + "\n... [truncado em " + std::to_string(max_bytes) + " B]";
}

bool is_live_local_warpgrid(const HarnessConfig& cfg, const std::shared_ptr<LlmProvider>& prov) {
    if (!prov || dynamic_cast<const MockProvider*>(prov.get()) != nullptr) return false;
    return cfg.provider == "warpgrid" ||
           cfg.endpoint.find("127.0.0.1") != std::string::npos ||
           cfg.endpoint.find("localhost") != std::string::npos;
}

} // namespace agent_detail

namespace {

struct SubagentDepthGuard {
    SubagentDepthGuard() { ++g_mako_subagent_depth; }
    ~SubagentDepthGuard() { --g_mako_subagent_depth; }
};

std::string vision_capability_key(const HarnessConfig& c) {
    return c.endpoint + "\n" + c.model_name;
}

} // namespace

AgentEngine::AgentEngine(HarnessConfig cfg, std::shared_ptr<LlmProvider> provider)
    : cfg_(std::move(cfg)),
      cockpit_(cfg_),
      guardian_(cfg_.block_alignment, cfg_.strict_freeze),
      compactor_(cfg_.workspace_dir, cfg_.harness_dir),
      policy_(cfg_),
      hooks_(cfg_),
      tools_(cfg_),
      provider_(std::move(provider)),
      default_max_tool_rounds_(std::max(1, cfg_.max_tool_rounds)),
      execution_mode_(cfg_.execution_mode) {
    cfg_.max_tool_rounds = default_max_tool_rounds_;
    if (!provider_) {
        if (cfg_.provider == "mock") {
            provider_ = std::make_shared<MockProvider>();
        } else {
            provider_ = std::make_shared<OpenAICompatProvider>();
        }
    }
    if (!cfg_.gguf_path.empty()) {
        (void)tokenizer_.load_gguf_vocab(cfg_.gguf_path);
    }
    (void)ledger_.open(cfg_.workspace_dir, cfg_.harness_dir);
    (void)memory_.open(cfg_.workspace_dir);
    harness2_.configure(cfg_.workspace_dir, home_directory());
    // Sprint P1: attach lazy MCP stdio runtime manager (0 child processes until explicitly invoked)
    {
        auto mcp_mgr = std::make_shared<McpRuntimeManager>();
        (void)mcp_mgr->discover_servers(cfg_.workspace_dir);
        tools_.attach_mcp_manager(std::move(mcp_mgr));
    }
    // Sprint P2: attach lazy on-demand LSP stdio manager (0 child processes at startup)
    {
        auto lsp_mgr = std::make_shared<LspManager>(cfg_.workspace_dir);
        tools_.attach_lsp_manager(std::move(lsp_mgr));
    }
    cockpit_.set_platform_name(platform_kind_name(detect_platform()));
    // MachineHealth /proc & PSI polling stays OFF by default (0% background CPU until user opens AgentCenter Mini).
    freeze_default_prefix();
}

void AgentEngine::freeze_static_prefix(const std::string& system_prompt) {
    system_prompt_ = system_prompt;
    // Fix B1 (Deferred Tool Index): freeze ONLY a compact deterministic sorted 1-line tool index
    // in Zone 1 instead of duplicating full JSON tool schemas that are sent via native req["tools"]
    // or loaded on-demand via tool_search (saves 1.5K-4K+ tokens per session with zero duplication).
    const bool slim_local = is_live_local_warpgrid(cfg_, provider_);
    auto compact_idx = tools_.get_compact_tool_index(/*include_extended=*/!slim_local);
    if (!slim_local) {
        compact_idx.emplace_back("memory_forget", "Soft-delete an obsolete memory entry by ID");
        compact_idx.emplace_back("memory_recall", "Search sovereign memory store for prior facts/decisions");
        compact_idx.emplace_back("memory_store", "Persist a verified fact, rule, or decision in memory");
        compact_idx.emplace_back("memory_supersede", "Replace an existing memory entry with updated truth");
    }

    auto fr = guardian_.freeze_static_prefix_indexed(system_prompt_, compact_idx, tokenizer_);
    frozen_prefix_ = fr.aligned_prefix;
    cockpit_.record_prefix_state(
        fr.token_count, fr.num_blocks,
        guardian_.mutation_count(), guardian_.last_mutation_block(), guardian_.last_mutation_reason());
    refresh_context_count();
}

TokenBudgetPlan AgentEngine::apply_model_token_budget(uint32_t user_hard_override, uint32_t user_eff_override) {
    auto plan = compute_optimal_token_budget(cfg_.model_name, user_hard_override, user_eff_override);
    cfg_.ctx_hard_limit             = plan.hard_ctx;
    cfg_.ctx_effective_limit        = plan.effective_ctx;
    cfg_.prune_threshold_tokens     = plan.prune_threshold;
    cfg_.auto_handoff_effective_pct = plan.auto_handoff_pct;
    cockpit_.set_limits(cfg_.ctx_hard_limit, cfg_.ctx_effective_limit);
    return plan;
}

void AgentEngine::set_workspace_dir(const std::string& new_dir) {
    const std::string dir = new_dir.empty() ? std::string(".") : new_dir;
    cfg_.workspace_dir = dir;
    tools_.set_workspace_dir(dir);
    if (auto* lsp = tools_.lsp_manager()) {
        lsp->set_workspace_dir(dir);
    }
    policy_.set_workspace_dir(dir);
    hooks_.set_cwd(dir);
    compactor_.configure(dir, cfg_.harness_dir);
    (void)ledger_.open(dir, cfg_.harness_dir);
    (void)memory_.open(dir);
    harness2_.configure(dir, home_directory());
    skills_ = discover_skills(dir, home_directory());
    tools_.set_discovered_skills(skills_);
}

void AgentEngine::poll_warpgrid_status(bool collect_machine_metrics, warpgrid::WarpGridSnapshot* snapshot) {
    if (collect_machine_metrics) {
        cockpit_.update_machine_health(sample_machine_health());
        auto hage = handoff_index_.lookup(cfg_.workspace_dir);
        cockpit_.set_handoff_age(hage.age_min, is_handoff_due(cockpit_.snapshot(), hage));
    }
    if (snapshot) snapshot->online = false;
    if (!provider_) return;
    std::string status_json;
    if (provider_->poll_status(cfg_, status_json) && !status_json.empty()) {
        // Normalize both flat v1 and nested WarpGrid SPEC-15A /status payloads so live_tok_per_sec
        // is preferred over historical decode_tok_per_sec and flat keys also populate CockpitSnapshot.
        Json root;
        if (Json::try_parse(status_json, root) && root.is_object()) {
            // Sync real server max_seq_len in BOTH directions (up or down) whenever user changes context!
            if (root.has("max_seq_len") && root.get("max_seq_len").is_number()) {
                const uint32_t srv_max = static_cast<uint32_t>(std::max<int64_t>(0, root.get("max_seq_len").as_int(0)));
                if (srv_max >= 2048u && cfg_.ctx_hard_limit != srv_max) {
                    cfg_.ctx_hard_limit = srv_max;
                    const uint32_t eff_cap = std::max<uint32_t>(2048u, (srv_max * 3u) / 4u);
                    cfg_.ctx_effective_limit = eff_cap;
                    cockpit_.set_limits(cfg_.ctx_hard_limit, cfg_.ctx_effective_limit);
                }
            }
            if (!root.has("kv_cache") || !root.get("kv_cache").is_object()) {
                if (root.has("kv_blocks_used") || root.has("kv_blocks_total")) {
                    Json kv = Json::object();
                    if (root.has("kv_blocks_used"))  kv["blocks_used"]  = root.get("kv_blocks_used");
                    if (root.has("kv_blocks_total")) kv["blocks_total"] = root.get("kv_blocks_total");
                    root["kv_cache"] = std::move(kv);
                }
            }
            if (root.has("latency") && root.get("latency").is_object()) {
                Json lat = root.get("latency");
                if (lat.has("live_tok_per_sec") && lat.get("live_tok_per_sec").is_number() &&
                    lat.get("live_tok_per_sec").as_num(0.0) > 0.0) {
                    lat["decode_tok_per_sec"] = lat.get("live_tok_per_sec");
                    root["latency"] = std::move(lat);
                }
            } else if (root.has("decode_tps") || root.has("decode_tok_s")) {
                Json lat = Json::object();
                if (root.has("decode_tps"))        lat["decode_tok_per_sec"] = root.get("decode_tps");
                else if (root.has("decode_tok_s")) lat["decode_tok_per_sec"] = root.get("decode_tok_s");
                root["latency"] = std::move(lat);
            }
            if (!root.has("backend") && root.has("runtime_profile") && root.get("runtime_profile").is_object()) {
                const Json& rp = root.get("runtime_profile");
                if (rp.has("weight_format") && rp.get("weight_format").is_string()) {
                    root["backend"] = rp.get("weight_format").as_str();
                }
            }
            if (snapshot) (void)warpgrid::parse_warpgrid_snapshot(root, *snapshot);
            cockpit_.update_from_warpgrid_status(root.dump());
            // Mirror tightened HiCache safe ceiling back into cfg_.ctx_effective_limit
            const auto hsnap = cockpit_.snapshot();
            if (hsnap.hicache_safe_token_limit >= 2048u &&
                (cfg_.ctx_effective_limit == 0 || hsnap.hicache_safe_token_limit < cfg_.ctx_effective_limit)) {
                cfg_.ctx_effective_limit = hsnap.hicache_safe_token_limit;
            }
            // WarpGrid reports vision_enabled=false when the loaded checkpoint has no vision encoder.
            const int vis = parse_status_vision_enabled(root);
            if (vis >= 0) set_vision_input_disabled(vis == 0);
        } else {
            cockpit_.update_from_warpgrid_status(status_json);
        }
    }
    cockpit_.set_mcp_ok(static_cast<uint32_t>(tools_.mcp_server_count()));
}

bool AgentEngine::vision_input_known_disabled() const {
    return !vision_disabled_key_.empty() && vision_disabled_key_ == vision_capability_key(cfg_);
}

void AgentEngine::set_vision_input_disabled(bool disabled) {
    vision_disabled_key_ = disabled ? vision_capability_key(cfg_) : std::string();
}

size_t AgentEngine::sanitize_history_vision_media() {
    size_t total = 0;
    for (auto& m : history_) {
        if (m.role != Role::User) continue;
        size_t n = 0;
        std::string clean = strip_vision_media_from_text(m.content, &n);
        if (n == 0) continue;
        m.content     = std::move(clean);
        m.token_count = tokenizer_.count_message_tokens(m);
        total += n;
    }
    if (total > 0) refresh_context_count();
    return total;
}

bool AgentEngine::is_diff_applied(size_t idx) const {
    return idx < pending_diffs_.size() && pending_diffs_[idx].applied;
}

bool AgentEngine::is_diff_accepted(size_t idx) const {
    if (idx >= pending_diffs_.size()) return false;
    if (is_diff_applied(idx)) return true;
    const auto& hunks = pending_diffs_[idx].hunks;
    if (hunks.empty()) return false;
    for (const auto& h : hunks) {
        if (h.decision != HunkDecision::Accepted) return false;
    }
    return true;
}

bool AgentEngine::accept_diff(size_t idx, std::string* err_out) {
    if (idx >= pending_diffs_.size()) {
        if (err_out) *err_out = "diff index out of range";
        return false;
    }

    FileDiff& diff = pending_diffs_[idx];
    if (diff.applied) {
        // Idempotent no-op: already written to disk; mark accepted without clobbering newer edits.
        for (auto& h : diff.hunks) {
            if (h.decision == HunkDecision::Pending) {
                h.decision = HunkDecision::Accepted;
            }
        }
        return true;
    }

    // Save prior decisions in case apply_diff fails (e.g. TOCTOU conflict).
    std::vector<HunkDecision> prev_decisions;
    prev_decisions.reserve(diff.hunks.size());
    for (auto& h : diff.hunks) {
        prev_decisions.push_back(h.decision);
        if (h.decision == HunkDecision::Pending) {
            h.decision = HunkDecision::Accepted;
        }
    }

    if (!tools_.apply_diff(diff, err_out)) {
        for (size_t i = 0; i < prev_decisions.size(); ++i) {
            diff.hunks[i].decision = prev_decisions[i];
        }
        return false;
    }

    diff.applied = true;
    int start_l = diff.hunks.empty() ? 1 : diff.hunks.front().new_start;
    int end_l   = diff.hunks.empty() ? 1 : (diff.hunks.back().new_start + diff.hunks.back().new_count);
    ledger_.record_edited_file(diff.path, start_l, end_l, "accepted diff");
    return true;
}

size_t AgentEngine::accept_all_diffs(std::string* err_out) {
    size_t applied_count = 0;
    std::string combined_err;
    for (size_t i = 0; i < pending_diffs_.size(); ++i) {
        if (pending_diffs_[i].applied) {
            // Already on disk: ensure hunks reflect accepted without touching disk.
            for (auto& h : pending_diffs_[i].hunks) {
                if (h.decision == HunkDecision::Pending) h.decision = HunkDecision::Accepted;
            }
            continue;
        }
        // Skip diffs where every hunk was explicitly rejected.
        bool any_non_rejected = pending_diffs_[i].hunks.empty();
        for (const auto& h : pending_diffs_[i].hunks) {
            if (h.decision != HunkDecision::Rejected) {
                any_non_rejected = true;
                break;
            }
        }
        if (!any_non_rejected) continue;

        std::string single_err;
        if (accept_diff(i, &single_err)) {
            ++applied_count;
        } else if (!single_err.empty()) {
            if (!combined_err.empty()) combined_err += "; ";
            combined_err += single_err;
        }
    }
    if (err_out && !combined_err.empty()) {
        *err_out = combined_err;
    }
    return applied_count;
}

bool AgentEngine::reject_diff(size_t idx, std::string* err_out) {
    if (idx >= pending_diffs_.size()) {
        if (err_out) *err_out = "diff index out of range";
        return false;
    }
    if (pending_diffs_[idx].applied) {
        if (err_out) {
            *err_out = "diff already applied to disk (use restore_checkpoint to revert): " +
                       pending_diffs_[idx].path;
        }
        return false;
    }
    for (auto& h : pending_diffs_[idx].hunks) {
        h.decision = HunkDecision::Rejected;
    }
    return true;
}

bool AgentEngine::discard_diff(size_t idx) {
    if (idx >= pending_diffs_.size()) return false;
    pending_diffs_.erase(pending_diffs_.begin() + static_cast<std::ptrdiff_t>(idx));
    return true;
}

void AgentEngine::restore_history(const std::vector<Message>& prior_msgs) {
    // Keep Zone 1 System prefix intact, clear any stale post-system turns, then append restored turns.
    std::vector<Message> preserved_sys;
    for (const auto& m : history_) {
        if (m.role == Role::System) {
            preserved_sys.push_back(m);
        } else {
            break;
        }
    }
    history_ = std::move(preserved_sys);
    uint32_t max_turn = 0;
    for (const auto& src : prior_msgs) {
        if (src.role == Role::System) continue;
        Message m = src;
        if (m.timestamp_ms == 0) m.timestamp_ms = now_ms();
        if (m.token_count == 0) m.token_count = tokenizer_.count_message_tokens(m);
        if (m.turn_index > max_turn) max_turn = m.turn_index;
        history_.push_back(std::move(m));
    }
    if (max_turn >= turn_index_) turn_index_ = max_turn;
    refresh_context_count();
}

bool AgentEngine::apply_pending_diff(const std::string& path, std::string* err_out) {
    for (size_t i = 0; i < pending_diffs_.size(); ++i) {
        if (pending_diffs_[i].path != path) continue;

        if (pending_diffs_[i].applied) {
            // Already written to disk (e.g. preview_edits=false): idempotent no-op without clobbering.
            pending_diffs_.erase(pending_diffs_.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }

        auto& diff = pending_diffs_[i];
        bool any_decided = false;
        for (const auto& h : diff.hunks) {
            if (h.decision != HunkDecision::Pending) {
                any_decided = true;
                break;
            }
        }
        std::vector<HunkDecision> prev_decisions;
        if (!any_decided) {
            // Caller invoked apply_pending_diff without pre-marking individual hunks on
            // AgentEngine's live diff (e.g. TUI copy): accept all pending hunks so we write
            // after_content instead of silently overwriting with before_content!
            prev_decisions.reserve(diff.hunks.size());
            for (auto& h : diff.hunks) {
                prev_decisions.push_back(h.decision);
                h.decision = HunkDecision::Accepted;
            }
        }

        if (!tools_.apply_diff(diff, err_out)) {
            if (!prev_decisions.empty()) {
                for (size_t k = 0; k < prev_decisions.size(); ++k) {
                    diff.hunks[k].decision = prev_decisions[k];
                }
            }
            return false;
        }

        diff.applied = true;
        int start_l = diff.hunks.empty() ? 1 : diff.hunks.front().new_start;
        int end_l   = diff.hunks.empty() ? 1 : (diff.hunks.back().new_start + diff.hunks.back().new_count);
        ledger_.record_edited_file(path, start_l, end_l, "accepted hunk diff");
        pending_diffs_.erase(pending_diffs_.begin() + static_cast<std::ptrdiff_t>(i));
        return true;
    }
    if (err_out) *err_out = "no pending diff for " + path;
    return false;
}

HandoffPacket AgentEngine::trigger_handoff(const TurnCallbacks& cb, bool due_to_hicache) {
    auto count_fn = [this](const std::string& s) { return tokenizer_.count_tokens(s); };
    auto smol_fn  = [this, &cb](const std::string& prompt) -> std::string {
        if (!provider_ || cb.budget) return ""; // no unmetered auxiliary requests in goal mode
        std::string err;
        return provider_->complete_smol(prompt, cfg_, err);
    };
    HandoffPacket pkt;
    (void)memory_.consolidate_from_ledger(ledger_, cfg_.model_name);
    auto note = compactor_.perform_seamless_compaction(
        history_, ledger_, guardian_.frozen_token_count(), count_fn, smol_fn, 4, &pkt, cfg_);
    if (pkt.prev_ctx_tokens > pkt.new_ctx_tokens) {
        cockpit_.record_compaction_savings(static_cast<uint64_t>(pkt.prev_ctx_tokens - pkt.new_ctx_tokens));
    }
    cockpit_.record_handoff(due_to_hicache);
    (void)hooks_.run_on_handoff(pkt);
    refresh_context_count();
    if (cb.on_log && !note.banner_text.empty()) cb.on_log(note.banner_text);
    if (cb.on_auto_handoff) cb.on_auto_handoff(pkt);
    if (cb.on_cockpit_update) cb.on_cockpit_update(cockpit_.snapshot());
    return pkt;
}

PickupResult AgentEngine::auto_pickup_latest_handoff(bool inject_into_history) {
    auto count_fn = [this](const std::string& s) { return tokenizer_.count_tokens(s); };
    PickupResult pk = ThreeTierCompactor::auto_pickup_latest(cfg_.workspace_dir, ledger_, count_fn);
    if (pk.found && inject_into_history && !pk.pickup_message.empty()) {
        Message pm;
        pm.role         = Role::User;
        pm.content      = pk.pickup_message;
        pm.turn_index   = turn_index_;
        pm.timestamp_ms = now_ms();
        pm.token_count  = tokenizer_.count_message_tokens(pm);
        history_.push_back(std::move(pm));
        refresh_context_count();
    }
    return pk;
}

int64_t AgentEngine::now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void AgentEngine::freeze_default_prefix() {
    const bool slim_local = is_live_local_warpgrid(cfg_, provider_);
    std::string sys =
        "You are mako, an ultra-light deterministic C++20 coding agent and token-saving harness. "
        "Edit surgically, cite real file paths, respect safety hooks, and keep outputs concise.";
    // Lean Zone 1 prefix budgeting: fast local TTFT AND expressive Frontier Cloud token savings!
    auto proj = load_project_instructions(
        cfg_.workspace_dir, slim_local ? std::string{} : home_directory(),
        slim_local ? 1536u : 4096u);
    if (!proj.combined_text.empty()) {
        sys += "\n\n" + proj.combined_text;
    }
    skills_ = discover_skills(cfg_.workspace_dir, home_directory());
    tools_.set_discovered_skills(skills_);
    if (!skills_.empty()) {
        if (slim_local) {
            sys += "\n\nSkills/Plugins (" + std::to_string(skills_.size()) + " loaded: " +
                   format_skills_source_summary(skills_) +
                   "): relevant skills auto-activate per prompt; call `load_skill(name=\"...\")` or `/skill <name>` anytime.";
        } else {
            sys += "\n\n" + render_skills_index_prompt(skills_, 16u);
        }
    }
    const std::string stable_mem = memory_.build_stable_memory_block(slim_local ? 400u : 1600u);
    if (!stable_mem.empty()) {
        sys += "\n\n" + stable_mem;
    }
    const std::string h2_overlay = harness2_.build_frozen_overlay(slim_local ? 1200u : 2000u);
    if (!h2_overlay.empty()) {
        sys += "\n\n" + h2_overlay;
    }
    freeze_static_prefix(sys);
}

AgentEngine::SubagentRunSummary AgentEngine::run_specialist_subagent(const std::string& role_or_id,
                                                                     const std::string& task,
                                                                     bool force_read_only,
                                                                     const TurnCallbacks& cb) {
    SubagentRunSummary summary;
    if (task.empty()) {
        summary.ok = false;
        summary.role = role_or_id.empty() ? "research" : role_or_id;
        summary.error = "empty subagent task";
        return summary;
    }
    if (g_mako_subagent_depth >= 1) {
        summary.ok = false;
        summary.role = role_or_id.empty() ? "research" : role_or_id;
        summary.error = "nested subagent recursion blocked (max depth = 1)";
        return summary;
    }
    SubagentDepthGuard depth_guard;

    SpecialistSubagentSpec spec;
    if (!harness2_.find_subagent(role_or_id, spec)) {
        if (!harness2_.find_subagent("research", spec)) {
            spec.id = role_or_id.empty() ? "research" : role_or_id;
            spec.role = "Specialist (" + spec.id + ")";
            spec.system_prompt = "You are a focused specialist subagent. Inspect targeted files, cite paths/lines, and answer concisely.";
            spec.read_only = true;
            spec.max_rounds = 8;
        } else if (!role_or_id.empty()) {
            spec.role = "Specialist (" + role_or_id + ")";
        }
    }

    const bool is_git_repo = ledger_.capture_git_state().is_git_repo;
    const bool effective_ro =
        force_read_only || spec.read_only || (execution_mode_ == AgentExecutionMode::Plan) || !is_git_repo;

    summary.role = spec.id;
    summary.read_only = effective_ro;

    if (cb.on_log) {
        cb.on_log("[subagent:" + spec.id + "] iniciando sessao isolada (" +
                  std::string(effective_ro ? "read-only/Plan" : "git-worktree") +
                  " · fonte=" + spec.source + ")");
    }

    if (effective_ro) {
        HarnessConfig child_cfg = cfg_;
        child_cfg.execution_mode = AgentExecutionMode::Plan;
        child_cfg.max_tool_rounds = std::clamp(spec.max_rounds, 2, 12);

        AgentEngine child(child_cfg, provider_);
        const bool share_parent_prefix = is_live_local_warpgrid(cfg_, provider_) && !system_prompt_.empty();
        std::string scoped_task = task;
        if (share_parent_prefix) {
            // Share byte-identical Zone-1 frozen prefix with parent session so WarpGrid RadixPrefixCache
            // hits ~100% of Zone 1 (cuts sub-agent cold TTFT from ~20s down to ~1-2s!).
            child.freeze_static_prefix(system_prompt_);
            scoped_task =
                "[SPECIALIST SUB-SESSION: " + spec.id + " — " + spec.role + "]\n" +
                spec.system_prompt +
                "\nRegras da sub-sessao: contexto isolado read-only, resposta objetiva e curta (nao escreva codigo longo no pensamento).\n\n" +
                task;
        } else {
            std::string child_sys =
                "You are MAKO specialist subagent [" + spec.id + " — " + spec.role + "].\n" +
                spec.system_prompt +
                "\nConstraints: Read-only isolated sub-session. Never repeat full files. Cite exact workspace paths and line numbers. Keep final report concise and actionable.";
            const std::string overlay = harness2_.build_frozen_overlay(800u);
            if (!overlay.empty()) {
                child_sys += "\n\n" + overlay;
            }
            child.freeze_static_prefix(child_sys);
        }

        TurnCallbacks child_cb;
        child_cb.cancel_flag = cb.cancel_flag;
        child_cb.on_approval_request = cb.on_approval_request;
        child_cb.on_live_tokens = [&](const LiveTokenStats& st) {
            if (!cb.on_live_tokens) return;
            LiveTokenStats fwd = st;
            fwd.phase = "agente:" + spec.id;
            cb.on_live_tokens(fwd);
        };
        child_cb.on_log = [&](const std::string& line) {
            if (cb.on_log) cb.on_log("[sub:" + spec.id + "] " + line);
        };
        child_cb.on_tool_start = [&](const ToolCall& tc) {
            if (cb.on_log) cb.on_log("[sub:" + spec.id + "] ▶ " + tc.name);
        };

        auto tres = child.run_turn(scoped_task, child_cb, child_cfg.max_tool_rounds, false);
        summary.ok = tres.ok;
        summary.output = truncate_bounded(tres.assistant_text, 4000u);
        summary.tool_calls = tres.tool_calls_executed;
        summary.tokens_used = tres.cockpit.ctx_used_tokens;
        summary.error = tres.error;
        return summary;
    }

    // Write-enabled specialist: isolated git worktree via WorktreeSubagentRunner
    SubagentTask st;
    st.id = spec.id + "_" + std::to_string(now_ms() % 1000000);
    st.prompt = "[SPECIALIST ROLE: " + spec.role + " (" + spec.id + ")]\n" +
                spec.system_prompt + "\n\n[TASK]\n" + task;
    st.max_tool_rounds = std::clamp(spec.max_rounds, 4, 16);
    st.keep_worktree = false;
    st.cancel_flag = cb.cancel_flag;
    st.on_approval_request = cb.on_approval_request;

    HarnessConfig sub_cfg = cfg_;
    sub_cfg.execution_mode = execution_mode_;
    auto wres = WorktreeSubagentRunner::run(st, sub_cfg, provider_, cb);
    summary.ok = wres.ok;
    summary.output = truncate_bounded(wres.assistant_output, 4000u);
    summary.patch_path = wres.patch_path;
    summary.git_diff_stat = wres.git_diff_stat;
    summary.tool_calls = static_cast<uint32_t>(std::max(0, wres.tool_calls));
    summary.error = wres.error;
    return summary;
}

AgentEngine::Harness2EvolutionResult AgentEngine::run_propose_probe_compose(const std::string& task,
                                                                            const TurnCallbacks& cb) {
    Harness2EvolutionResult evo;
    if (task.empty()) {
        evo.ok = false;
        evo.report = "Uso: /harness2 evolve <tarefa-sonda>";
        return evo;
    }

    // Ensure workspace has a Harness² scaffold so EXPERIENCE.md exists
    if (!harness2_.inspect_status().has_experience) {
        (void)harness2_.init_scaffold("auto", false, nullptr);
    }

    if (cb.on_log) cb.on_log("[harness2:evolve] Fase 1/3 PROPOSE -> gerando variante contrastiva...");

    auto run_probe = [&](const std::string& label, const std::string& extra_guidance) -> SubagentRunSummary {
        SubagentDepthGuard depth_guard;
        HarnessConfig pcfg = cfg_;
        pcfg.execution_mode = AgentExecutionMode::Plan;
        pcfg.max_tool_rounds = 6;

        AgentEngine probe(pcfg, provider_);
        std::string sys =
            "You are MAKO Harness² Probe (" + label + ").\n"
            "Analyze the task rigorously in read-only mode. Cite exact file paths, concrete invariants, and verification commands.\n" +
            extra_guidance;
        const std::string overlay = harness2_.build_frozen_overlay(1000u);
        if (!overlay.empty()) sys += "\n\n" + overlay;
        probe.freeze_static_prefix(sys);

        TurnCallbacks pcb;
        pcb.cancel_flag = cb.cancel_flag;
        pcb.on_log = [&](const std::string& line) {
            if (cb.on_log) cb.on_log("[probe:" + label + "] " + line);
        };
        auto tres = probe.run_turn(task, pcb, pcfg.max_tool_rounds, false);
        SubagentRunSummary out;
        out.ok = tres.ok;
        out.role = label;
        out.read_only = true;
        out.output = truncate_bounded(tres.assistant_text, 2400u);
        out.tool_calls = tres.tool_calls_executed;
        out.tokens_used = tres.cockpit.ctx_used_tokens;
        out.error = tres.error;
        return out;
    };

    if (cb.on_log) cb.on_log("[harness2:evolve] Fase 2/3 PROBE A (baseline) vs PROBE B (Harness² sharpened)...");
    auto probe_a = run_probe("baseline",
                             "Use default exploration order and provide a concise answer.");
    auto probe_b = run_probe("proposed-h2",
                             "HARNESS² PROPOSED OVERLAY:\n"
                             "1. Search/grep exact symbol first before reading file slices (never dump whole files).\n"
                             "2. State explicit invariants, failure modes, and exact verification commands.\n"
                             "3. End with 1 reusable situational lesson if a trap or edge case is discovered.");

    evo.baseline_tools  = probe_a.tool_calls;
    evo.proposed_tools  = probe_b.tool_calls;
    evo.baseline_tokens = probe_a.tokens_used;
    evo.proposed_tokens = probe_b.tokens_used;

    // Contrastive scoring without ground-truth labels (Harness² core principle):
    // Prefer successful probe with concrete evidence density & lower tool/token waste.
    auto score_probe = [](const SubagentRunSummary& p) -> int {
        if (!p.ok) return -1000;
        int sc = 100;
        if (!p.output.empty()) sc += std::min<int>(60, static_cast<int>(p.output.size() / 40));
        if (p.output.find('/') != std::string::npos || p.output.find('.') != std::string::npos) sc += 25;
        if (p.tool_calls > 0 && p.tool_calls <= 4) sc += 20;
        sc -= static_cast<int>(p.tool_calls * 4);
        sc -= static_cast<int>(p.tokens_used / 500);
        return sc;
    };
    const int score_a = score_probe(probe_a);
    const int score_b = score_probe(probe_b);
    const bool b_wins = (score_b >= score_a);
    evo.winner = b_wins ? "proposed-h2" : "baseline";
    evo.ok = probe_a.ok || probe_b.ok;

    if (cb.on_log) cb.on_log("[harness2:evolve] Fase 3/3 COMPOSE -> destilando contraste em EXPERIENCE.md...");

    std::string situation = "Harness2 probe (" + harness2_.inspect_status().domain + "): " +
                            truncate_bounded(task, 96u);
    // Flatten newlines for single-line EXPERIENCE.md table entry
    for (char& c : situation) {
        if (c == '\n' || c == '\r' || c == '|') c = ' ';
    }
    std::string lesson = b_wins
        ? "Targeted symbol-first probing + explicit invariant/verification checklist outperformed baseline (score " +
          std::to_string(score_b) + " vs " + std::to_string(score_a) + ")."
        : "Baseline low-overhead guidance outperformed heavy overlay on this task class (score " +
          std::to_string(score_a) + " vs " + std::to_string(score_b) + "); keep prompts minimal.";
    std::string evidence = "probe_a(ok=" + std::string(probe_a.ok ? "1" : "0") +
                           ",tools=" + std::to_string(probe_a.tool_calls) +
                           ",tok=" + std::to_string(probe_a.tokens_used) +
                           ") vs probe_b(ok=" + std::string(probe_b.ok ? "1" : "0") +
                           ",tools=" + std::to_string(probe_b.tool_calls) +
                           ",tok=" + std::to_string(probe_b.tokens_used) + ")";

    if (evo.ok) {
        (void)harness2_.record_lesson(situation, lesson, evidence, nullptr);
        evo.recorded_lesson = lesson;
    }

    std::ostringstream oss;
    oss << "Harness² Propose -> Probe -> Compose [" << evo.winner << " venceu]\n"
        << "  • Probe A (baseline):    ok=" << (probe_a.ok ? "SIM" : "NAO")
        << " · tools=" << probe_a.tool_calls << " · ctx=" << probe_a.tokens_used << " tok · score=" << score_a << "\n"
        << "  • Probe B (proposed-h2): ok=" << (probe_b.ok ? "SIM" : "NAO")
        << " · tools=" << probe_b.tool_calls << " · ctx=" << probe_b.tokens_used << " tok · score=" << score_b << "\n";
    if (!evo.recorded_lesson.empty()) {
        oss << "  • Licao gravada em .mako/harness/EXPERIENCE.md:\n    " << evo.recorded_lesson << "\n";
    }
    const auto& best = b_wins ? probe_b : probe_a;
    if (!best.output.empty()) {
        oss << "\n--- Sintese do vencedor (" << evo.winner << ") ---\n" << best.output;
    } else if (!best.error.empty()) {
        oss << "\nErro: " << best.error;
    }
    evo.report = oss.str();
    return evo;
}

void AgentEngine::refresh_context_count() {
    uint32_t total = guardian_.frozen_token_count();
    for (const auto& m : history_) {
        total += (m.token_count > 0) ? m.token_count : tokenizer_.count_message_tokens(m);
    }
    cockpit_.record_context_tokens(total);
}

} // namespace wh
