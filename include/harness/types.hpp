#pragma once
// Shared core data contracts for warp-harness (libharness + warp-tui + pocket-slm).
// Pure C++20, zero UI / POSIX TTY dependencies.

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace wh {

enum class Zone : uint8_t {
    Green  = 0, // effective_ctx_pct < 60%
    Yellow = 1, // 60% <= effective_ctx_pct < 75%
    Orange = 2, // 75% <= effective_ctx_pct < 90% (auto-handoff threshold)
    Red    = 3  // effective_ctx_pct >= 90%
};

inline const char* zone_name(Zone z) {
    switch (z) {
        case Zone::Green:  return "GREEN";
        case Zone::Yellow: return "YELLOW";
        case Zone::Orange: return "ORANGE";
        case Zone::Red:    return "RED";
    }
    return "UNKNOWN";
}

enum class Role : uint8_t {
    System    = 0,
    User      = 1,
    Assistant = 2,
    Tool      = 3
};

inline const char* role_name(Role r) {
    switch (r) {
        case Role::System:    return "system";
        case Role::User:      return "user";
        case Role::Assistant: return "assistant";
        case Role::Tool:      return "tool";
    }
    return "user";
}

struct ToolCall {
    std::string id;
    std::string name;
    std::string arguments_json;
    std::string thought_signature = {}; // Gemini 3.5+ thoughtSignature preserved across multi-turn tool calls
};

struct ToolResult {
    std::string call_id;
    std::string name;
    std::string command_hint;
    std::string output;
    int         exit_code = 0;
    uint32_t    token_count = 0;
    bool        pruned = false;
    std::string artifact_id;
};

struct Message {
    Role        role = Role::User;
    std::string content;
    std::string reasoning;
    std::string tool_call_id;
    std::string tool_name;
    std::vector<ToolCall> tool_calls;
    uint32_t    token_count = 0;
    uint32_t    turn_index = 0;
    int64_t     timestamp_ms = 0;
    bool        pruned = false;
    std::string artifact_id;
    // Set once, then immutable: text the model sees after `content` on every request (per-turn skills,
    // blueprint, tool protocol). Kept apart so the UI shows only what the user typed.
    std::string wire_suffix = {};
    std::string tool_summary = {}; // UI-only: command/target of the call behind a Role::Tool message
};

enum class CockpitVerdict : uint8_t {
    Ok        = 0,
    Compactar = 1, // >= 50% window or moderate reread pressure
    Handoff   = 2, // >= handoff threshold or reread_share payback reached
    Loop      = 3  // >= 3 repeated identical tool calls (AgentCenter C23)
};

inline const char* verdict_name(CockpitVerdict v) {
    switch (v) {
        case CockpitVerdict::Ok:        return "OK";
        case CockpitVerdict::Compactar: return "COMPACTAR";
        case CockpitVerdict::Handoff:   return "HANDOFF";
        case CockpitVerdict::Loop:      return "LOOP!";
    }
    return "OK";
}

enum class PaneState : uint8_t {
    Idle    = 0,
    Working = 1,
    Waiting = 2, // open ask / pending diff approval
    Blocked = 3,
    Done    = 4
};

inline const char* pane_state_name(PaneState s) {
    switch (s) {
        case PaneState::Idle:    return "idle";
        case PaneState::Working: return "working";
        case PaneState::Waiting: return "waiting";
        case PaneState::Blocked: return "blocked";
        case PaneState::Done:    return "done";
    }
    return "idle";
}

enum class CockpitDock : uint8_t {
    LeftBottom = 0, // Default: bottom-left sidebar corner (below Spaces & Panes)
    Right      = 1,
    Bottom     = 2,
    Hidden     = 3
};

inline const char* cockpit_dock_name(CockpitDock d) {
    switch (d) {
        case CockpitDock::LeftBottom: return "left-bottom";
        case CockpitDock::Right:      return "right";
        case CockpitDock::Bottom:     return "bottom";
        case CockpitDock::Hidden:     return "hidden";
    }
    return "left-bottom";
}

enum class PaneSplitMode : uint8_t {
    Single        = 0,
    SplitVertical = 1
};

struct MachineHealth {
    bool     available        = false;
    uint64_t mem_total_bytes  = 0;
    uint64_t mem_avail_bytes  = 0;
    uint64_t swap_total_bytes = 0;
    uint64_t swap_free_bytes  = 0;
    float    mem_used_pct     = 0.0f;
    float    swap_used_pct    = 0.0f;
    float    load_1m          = 0.0f;
    float    load_5m          = 0.0f;
    float    psi_mem_some10   = 0.0f; // /proc/pressure/memory some avg10 (%)
    float    psi_mem_full10   = 0.0f; // /proc/pressure/memory full avg10 (%)
    float    psi_io_some10    = 0.0f; // /proc/pressure/io some avg10 (%)
    uint8_t  pressure_level   = 0;    // 0=OK, 1=WARN, 2=STALL
};

struct LayoutConfig {
    CockpitDock   cockpit_dock          = CockpitDock::LeftBottom; // Default: bottom-left sidebar
    PaneSplitMode pane_split            = PaneSplitMode::Single;
    bool          show_left_sidebar     = true;
    bool          show_explorer_tab     = true;
    bool          show_terminal         = true;
    bool          agentcenter_open      = false; // Right AgentCenter Mini drawer: CLOSED by default (0 background CPU!)
    bool          compact_mode          = false; // Force narrow/Herdr linear single-column compact layout even at >= 80 cols
    int           left_width            = 34;
    int           right_width           = 30;
    int           bottom_height         = 5;
    int           cockpit_height        = 7;  // compact live strip inside left-bottom dock (F5 for full AgentCenter)
    int           spaces_height         = 9;  // resizable Spaces vs Files split inside left sidebar
};

struct CockpitSnapshot {
    // Physical vs effective context window (SLM quality sweet spot)
    uint32_t ctx_used_tokens      = 0;
    uint32_t ctx_hard_limit       = 65536;
    uint32_t ctx_effective_limit  = 32768;
    float    ctx_pct              = 0.0f;
    float    effective_ctx_pct    = 0.0f;

    // Real processing cost telemetry
    uint64_t total_input_tokens   = 0;
    uint64_t total_reread_tokens  = 0; // prefill tokens paid without cache hit
    uint64_t total_cached_tokens  = 0;
    uint64_t total_output_tokens  = 0;
    float    cache_hit_pct        = 0.0f;
    bool     usage_measured       = false; // true once a server reported usage; until then cache_hit_pct is not a measurement
    float    burn_tok_per_min     = 0.0f;
    std::vector<float> burn_sparkline; // recent buckets for TUI sparkline

    // Live WarpGrid server telemetry (via GET /status)
    bool     warpgrid_connected   = false;
    std::string backend_name;
    std::string model_name;
    int32_t  active_slot_id       = 0;
    uint32_t kv_blocks_used       = 0;
    uint32_t kv_blocks_total      = 0;
    bool     ssd_cache_enabled    = false;
    float    decode_tok_s         = 0.0f;
    float    prefill_tok_s        = 0.0f;

    // Compaction & Prefix Cache Guardian state
    Zone     zone                 = Zone::Green;
    uint32_t frozen_prefix_tokens = 0;
    uint32_t frozen_prefix_blocks = 0;
    uint32_t prefix_mutations     = 0;
    int32_t  last_mutation_block  = -1;
    std::string last_mutation_reason;
    uint32_t artifacts_pruned     = 0;
    uint32_t handoff_count        = 0;
    uint32_t mcp_servers_ok       = 0;

    // AgentCenter-inspired economics, loop detection, 30m spend & Linux machine health
    uint64_t       weighted_burn        = 0;     // inp + 1.25*cache_write + 0.1*cache_read + 5.0*out
    uint64_t       spend_30m_weighted   = 0;     // 30-minute rolling weighted spend
    float          reread_share_pct     = 0.0f;  // 100 * (0.1*cache_read) / weighted_burn
    float          payback_turns        = -1.0f; // <0 when ctx <= ctx_base; else turns until handoff pays off
    CockpitVerdict verdict              = CockpitVerdict::Ok;
    uint32_t       loop_max_streak      = 0;     // consecutive identical tool calls
    uint32_t       loop_repeated_max    = 0;     // max repeats in recent tool window (alert >= 3)
    MachineHealth  machine;

    // Collie durable-wire remote access status
    bool           collie_listening     = false;
    bool           collie_phone_active  = false;
    std::string    collie_socket_path;

    // Live WarpGrid extended telemetry, dashboard URL & workspace/mode metadata
    std::string    dashboard_url;
    uint64_t       vram_used_mib        = 0;
    float          kv_usage_pct         = 0.0f;
    float          gpu_temp_c           = 0.0f;
    float          ttft_ms_p50          = 0.0f;
    std::string    approval_mode        = "MANUAL";
    std::string    cwd;
    std::string    git_branch;
    std::string    git_remote;

    // WarpGrid SPEC-23 HiCache (Hierarchical KV Cache) telemetry & guardrails
    uint32_t       hicache_block_size         = 64;   // WarpGrid kKvBlockSize = 64 tok/block
    uint32_t       hicache_max_slots          = 1;
    uint32_t       hicache_token_capacity     = 0;    // kv_blocks_total * 64
    uint32_t       hicache_slot_token_budget  = 0;    // (kv_blocks_total / max(1, max_slots)) * 64
    uint32_t       hicache_safe_token_limit   = 0;    // floor(hicache_slot_token_budget * hicache_handoff_pct / 100)
    uint32_t       hicache_tokens_used        = 0;    // kv_blocks_used * 64
    float          hicache_usage_pct          = 0.0f; // 0..100 (% of HiCache KV pool occupied)
    uint32_t       hicache_prefix_snapshots   = 0;    // boundary snapshots (e.g. 16 on Qwen4 DeltaNet)
    uint32_t       hicache_kv_total_mib       = 0;    // allocated KV MiB (VRAM or Tier-2 RAM)
    uint32_t       hicache_kv_bytes_per_token = 0;    // e.g. 10400 B/tok FP8
    float          hicache_kv_compression     = 0.0f; // e.g. 1.97x vs BF16
    std::string    hicache_kv_format;                 // e.g. "FP8_E4M3" | "BF16"
    std::string    hicache_tier;                      // "T1-VRAM" | "T1-UMA" | "T2-RAM" | "T3-NVMe"
    uint8_t        hicache_pressure           = 0;    // 0=OK, 1=COMPACT (>=70%), 2=HANDOFF (>=80%)
    uint32_t       hicache_handoffs           = 0;    // auto-handoffs triggered by HiCache guard

    // Expressive token & USD savings (both WarpGrid HiCache & Frontier Cloud prompt cache + compaction)
    uint64_t       tokens_saved_cache         = 0;    // effective input tokens saved via prompt/KV cache hit
    uint64_t       tokens_saved_compaction    = 0;    // tokens avoided via N0 microcompact / offload / N2 handoff
    double         usd_saved_total            = 0.0;  // estimated USD saved vs uncached/uncompacted baseline

    // v2.2 Multi-Account Profile, Handoff Age & Cross-OS metadata
    std::string    active_profile_id;
    std::string    active_profile_label;
    std::string    active_account_hint;   // e.g. "openrouter", "local"
    std::string    provider_kind_label;   // e.g. "API Direta", "OAuth Direto", "Local"
    uint8_t        billing_mode         = 0; // 0=LocalFree, 1=Subscription/OAuth, 2=PayPerTokenApi
    double         session_cost_usd     = 0.0;
    double         last_turn_cost_usd   = 0.0;
    double         input_price_per_m    = 0.0;
    double         output_price_per_m   = 0.0;
    double         handoff_age_min      = -1.0; // <0 when no handoff exists yet
    bool           handoff_due          = false;
    std::string    platform_name;        // Linux | WSL2 | macOS | Windows
};

enum class BillingMode : uint8_t {
    LocalFree      = 0, // WarpGrid local GPU/RAM or Mock ($0)
    Subscription   = 1, // OAuth / fixed plan subscription ($0 per-token marginal)
    PayPerTokenApi = 2  // Direct paid API key (real USD tracked per turn)
};

inline const char* billing_mode_name(BillingMode b) {
    switch (b) {
        case BillingMode::LocalFree:      return "Local ($0)";
        case BillingMode::Subscription:   return "Plano/OAuth";
        case BillingMode::PayPerTokenApi: return "API Paga ($)";
    }
    return "Local ($0)";
}

enum class ProfileKind : uint8_t {
    WarpGrid       = 0,
    OpenAICompat   = 1,
    GoogleAIStudio = 2,
    ClaudeCli      = 3,
    AgyCli         = 4,
    CodexCli       = 5,
    Mock           = 6,
    OpenRouter     = 7,
    DeepInfra      = 8
};

inline const char* profile_kind_name(ProfileKind k) {
    switch (k) {
        case ProfileKind::WarpGrid:       return "warpgrid";
        case ProfileKind::OpenAICompat:   return "openai";
        case ProfileKind::GoogleAIStudio: return "google-aistudio";
        case ProfileKind::ClaudeCli:      return "claude-cli";
        case ProfileKind::AgyCli:         return "agy-cli";
        case ProfileKind::CodexCli:       return "codex-cli";
        case ProfileKind::Mock:           return "mock";
        case ProfileKind::OpenRouter:     return "openrouter";
        case ProfileKind::DeepInfra:      return "deepinfra";
    }
    return "warpgrid";
}

inline ProfileKind parse_profile_kind(const std::string& s) {
    if (s == "openai" || s == "openai-compat")             return ProfileKind::OpenAICompat;
    if (s == "google-aistudio" || s == "aistudio" || s == "gemini-api") return ProfileKind::GoogleAIStudio;
    if (s == "claude-cli" || s == "claude" || s == "claude-code")       return ProfileKind::ClaudeCli;
    if (s == "agy-cli" || s == "agy" || s == "antigravity")             return ProfileKind::AgyCli;
    if (s == "codex-cli" || s == "codex" || s == "gpt-cli")             return ProfileKind::CodexCli;
    if (s == "openrouter" || s == "open-router")           return ProfileKind::OpenRouter;
    if (s == "deepinfra" || s == "deep-infra")             return ProfileKind::DeepInfra;
    if (s == "mock")                                       return ProfileKind::Mock;
    return ProfileKind::WarpGrid;
}

struct AccountProfile {
    std::string id;                    // e.g. "google-pessoal", "claude-trabalho", "openrouter"
    std::string label;                 // human badge e.g. "Claude Trabalho", "OpenRouter"
    std::string category = "Default";  // Default | Pessoal | Trabalho | Nuvem | Local
    ProfileKind kind = ProfileKind::WarpGrid;
    std::string model;                 // e.g. "gemini-4-neon", "deepseek-ai/DeepSeek-V3"
    std::string endpoint;              // HTTP endpoint for warpgrid/openai/google-aistudio/openrouter/deepinfra
    std::string api_key;               // inline key (optional; prefer api_key_env!)
    std::string api_key_env;           // env var holding API key (e.g. "OPENROUTER_API_KEY")
    std::string config_dir;            // isolated profile dir (CLAUDE_CONFIG_DIR / CODEX_HOME / XDG_CONFIG_HOME)
    std::string binary_path;           // optional override for claude / agy / codex executable
    std::string extra_args;            // optional whitespace-separated extra CLI args
    std::map<std::string, std::string> env_overrides; // additional isolated env vars
    uint32_t    ctx_hard_limit      = 0; // 0 = auto from ModelCatalog or HarnessConfig default
    uint32_t    ctx_effective_limit = 0; // 0 = auto from ModelCatalog or HarnessConfig default
    bool        detected_ready      = false; // populated by deterministic auto-discovery
    std::string status_hint;           // e.g. "Conectado (CLI logada)" or "Defina OPENROUTER_API_KEY"
};

struct IntegrationEntry {
    std::string id;                    // e.g. "mcp:context7", "collie", "warpgrid"
    std::string name;                  // human display name
    std::string kind;                  // "mcp" | "remote" | "engine" | "vcs"
    std::string source;                // "warp-harness.toml" | "~/.claude" | "live"
    std::string command_or_target;     // command or socket/URL
    bool        enabled   = true;
    bool        connected = false;
    std::string status_text;           // "ativa", "pronta", "offline"
};

struct SpaceProfileBinding {
    std::string name;                  // Space display name
    std::string path;                  // repo directory path
    std::string profile_id;            // bound AccountProfile::id
    std::string branch;                // optional hint
    bool        expanded = true;
};

enum class PlatformKind : uint8_t {
    Linux    = 0,
    LinuxWSL = 1,
    MacOS    = 2,
    Windows  = 3
};

inline const char* platform_kind_name(PlatformKind p) {
    switch (p) {
        case PlatformKind::Linux:    return "Linux";
        case PlatformKind::LinuxWSL: return "WSL2";
        case PlatformKind::MacOS:    return "macOS";
        case PlatformKind::Windows:  return "Windows";
    }
    return "Linux";
}

struct InsightFinding {
    std::string              id;       // tool_loop | memory_95 | handoff_due | reread_high | prefix_break | age_8h
    std::string              severity; // high | medium | low
    uint32_t                 score = 0;
    std::string              text;     // deterministic rule text
    std::vector<std::string> must;     // mandatory key fact tokens required if SLM rewords
};

struct BriefingResult {
    std::string text;
    std::string source = "rules"; // "rules" | "model"
    std::string rejected_reason;  // empty when accepted or rule-only
    std::vector<InsightFinding> findings;
};

enum class PickupStage : uint8_t {
    HandoffRunning      = 0,
    HandoffPersisted    = 1,
    Clearing            = 2,
    NewSessionConfirmed = 3,
    PickupSent          = 4,
    PickupLoaded        = 5
};

inline const char* pickup_stage_name(PickupStage st) {
    switch (st) {
        case PickupStage::HandoffRunning:      return "handoff_running";
        case PickupStage::HandoffPersisted:    return "handoff_persisted";
        case PickupStage::Clearing:            return "clearing";
        case PickupStage::NewSessionConfirmed: return "new_session_confirmed";
        case PickupStage::PickupSent:          return "pickup_sent";
        case PickupStage::PickupLoaded:        return "pickup_loaded";
    }
    return "handoff_running";
}

struct PickupProgress {
    std::string operation_id;
    PickupStage stage = PickupStage::HandoffRunning;
    bool        ok = true;
    std::string code;           // "ok" | "handoff-failed" | "clear-failed" | "pickup-failed"
    std::string old_session_id;
    std::string old_session_file;
    std::string handoff_path;
    std::string new_session_id;
};

enum class StepStatus : uint8_t {
    Pending    = 0,
    InProgress = 1,
    Done       = 2,
    Failed     = 3,
    Skipped    = 4
};

inline const char* step_status_str(StepStatus s) {
    switch (s) {
        case StepStatus::Pending:    return "pending";
        case StepStatus::InProgress: return "in_progress";
        case StepStatus::Done:       return "done";
        case StepStatus::Failed:     return "failed";
        case StepStatus::Skipped:    return "skipped";
    }
    return "pending";
}

struct PlanStep {
    std::string id;
    std::string title;
    StepStatus  status = StepStatus::Pending;
};

struct GitState {
    std::string branch;
    std::string head_sha;
    std::vector<std::string> modified_files;
    std::vector<std::string> added_files;
    std::vector<std::string> untracked_files;
    std::string diff_sha256;
    bool        is_git_repo = false;
};

struct Checkpoint {
    uint32_t    id = 0;
    std::string label;
    std::string tree_sha; // git write-tree SHA (zero pollution of git commit history)
    std::string head_sha;
    int64_t     timestamp_ms = 0;
};

struct TestRunRecord {
    std::string command;
    int         exit_code = 0;
    std::string summary;
    int64_t     timestamp_ms = 0;
};

struct EditedFileRecord {
    std::string path;
    int         start_line = 0;
    int         end_line   = 0;
    std::string reason;
    int64_t     timestamp_ms = 0;
};

struct HandoffPacket {
    uint32_t    seq = 0;
    int64_t     timestamp_ms = 0;
    uint32_t    prev_ctx_tokens = 0;
    uint32_t    new_ctx_tokens = 0;
    GitState    git;
    std::vector<PlanStep>         plan_steps;
    std::vector<TestRunRecord>    recent_tests;
    std::vector<EditedFileRecord> edited_files;
    std::vector<std::string>      decisions;
    std::vector<std::string>      artifact_refs;
    std::string smol_summary;     // concise reasoning + next steps from smol model/slot
    std::string file_path;        // .harness/handoffs/h-<seq>.json
};

enum class HunkDecision : uint8_t {
    Pending  = 0,
    Accepted = 1,
    Rejected = 2
};

struct DiffHunk {
    int         old_start = 1;
    int         old_count = 0;
    int         new_start = 1;
    int         new_count = 0;
    std::string header;
    std::vector<std::string> lines; // prefixed with ' ', '-', '+'
    HunkDecision decision = HunkDecision::Pending;
};

struct FileDiff {
    std::string path;
    int         added   = 0;
    int         removed = 0;
    std::vector<DiffHunk> hunks;
    std::string before_content;
    std::string after_content;
    std::string before_sha256;
    bool        applied     = false;
    bool        is_new_file = false;
};

struct UsageStats {
    uint32_t prompt_tokens     = 0;
    uint32_t cached_tokens     = 0;
    uint32_t completion_tokens = 0;
    float    decode_tok_s      = 0.0f;
    float    prefill_tok_s     = 0.0f;
    bool     measured          = true;  // false: the server sent no usage, token counts are estimates
    std::optional<double> billed_usd = std::nullopt; // only an explicit provider charge, including zero
    std::string provider_endpoint; // effective endpoint when failover served this round
    bool        failover_used     = false;
};

struct ProviderChunk {
    std::string content_delta;
    std::string reasoning_delta;
    std::vector<ToolCall> tool_calls;
    std::string finish_reason;
    bool        has_usage = false;
    UsageStats  usage;
    bool        warpgrid_loop_detected = false;
    std::string warpgrid_loop_detail;
    bool        done = false;
};

enum class SafetyMode : uint8_t {
    ReadOnly     = 0,
    AskWrites    = 1,
    AutoWorktree = 2
};

enum class SecurityMode : uint8_t {
    Standard   = 0,
    Restricted = 1, // --restricted
    SafeMode   = 2  // --safe-mode
};

inline const char* security_mode_name(SecurityMode m) {
    switch (m) {
        case SecurityMode::Standard:   return "standard";
        case SecurityMode::Restricted: return "restricted";
        case SecurityMode::SafeMode:   return "safe-mode";
    }
    return "standard";
}

enum class AgentExecutionMode : uint8_t {
    Plan   = 0, // Read-only planning: mutating/exec tools prompt interactive approval (or block if headless)
    Manual = 1, // Interactive approval for every mutating/exec tool unless approved for session
    Auto   = 2  // Auto-approves safe workspace edits; prompts on dangerous shell / external / SafeMode / defer
};

inline const char* execution_mode_name(AgentExecutionMode m) {
    switch (m) {
        case AgentExecutionMode::Plan:   return "PLAN";
        case AgentExecutionMode::Manual: return "MANUAL";
        case AgentExecutionMode::Auto:   return "AUTO";
    }
    return "MANUAL";
}

enum class ApprovalDecision : uint8_t {
    Deny             = 0,
    AllowOnce        = 1,
    AllowSessionTool = 2
};

struct ApprovalRequest {
    std::string tool_name;
    std::string target;        // path or command summary
    std::string arguments_json;
    std::string reason;
    std::string mode_label;    // "PLAN" | "MANUAL" | "AUTO" | "SAFE-MODE"
    std::string tool_call_id;  // optional upstream LLM tool call ID
};

struct LiveTokenStats {
    std::string phase;         // "prefill" | "thinking" | "generating" | "tool"
    std::string active_tool;
    uint64_t    reasoning_tokens = 0;
    uint64_t    output_tokens    = 0;
    uint64_t    total_tokens     = 0;
    int64_t     elapsed_ms       = 0;
    float       tok_per_sec      = 0.0f;
};

// Thread-local cooperative stream cancellation scope shared by AgentEngine & LlmProvider.
class StreamCancelScope {
    std::atomic<bool>* prev_ = nullptr;
    static std::atomic<bool>*& slot() noexcept {
        thread_local std::atomic<bool>* current = nullptr;
        return current;
    }

public:
    explicit StreamCancelScope(std::atomic<bool>* flag) noexcept {
        prev_  = slot();
        slot() = flag;
    }
    ~StreamCancelScope() noexcept {
        slot() = prev_;
    }
    StreamCancelScope(const StreamCancelScope&)            = delete;
    StreamCancelScope& operator=(const StreamCancelScope&) = delete;

    static bool is_cancelled() noexcept {
        auto* f = slot();
        return f != nullptr && f->load(std::memory_order_relaxed);
    }
};

struct PolicyRules {
    std::vector<std::string> path_deny, path_ask, command_deny, command_ask;
};

struct HarnessConfig {
    // [model]
    std::string provider            = "warpgrid"; // warpgrid | openai | mock
    std::string endpoint            = "http://127.0.0.1:8080";
    std::vector<std::string> fallback_endpoints;
    bool        allow_cloud_failover = false;
    bool        speculative_reads    = false;
    std::string api_key;
    std::string model_name          = "local-slm";
    std::string gguf_path;          // optional: load exact GGUF tokenizer
    std::string smol_model;         // optional: auxiliary smaller model for N2 handoff
    std::string smol_endpoint;      // defaults to endpoint
    uint32_t    ctx_hard_limit      = 65536;
    uint32_t    ctx_effective_limit = 32768;
    float       temperature         = 0.2f;
    uint32_t    max_output_tokens   = 8192;
    bool        ctx_hard_limit_explicit    = false;
    bool        max_output_tokens_explicit = false;
    int         max_tool_rounds            = 32;
    bool        auto_approve               = false;
    std::string resume_session_id;

    // [cache_guardian]
    uint32_t    block_alignment     = 64;   // aligned to WarpGrid RadixPrefixCache 64-tok blocks
    bool        strict_freeze       = true; // block frozen prefix mutations

    // [compaction]
    uint32_t    prune_threshold_tokens      = 1500;
    uint32_t    prune_keep_recent_turns     = 2;
    float       auto_handoff_effective_pct  = 75.0f; // trigger N2 silent handoff at 75%
    float       hicache_compact_pct         = 70.0f; // trigger N0 microcompact when WarpGrid HiCache >= 70%
    float       hicache_handoff_pct         = 80.0f; // mandatory N2 auto-handoff BEFORE WarpGrid HiCache >= 80%

    PolicyRules policy; // [policy], additive restrictions only

    // [safety]
    SafetyMode         safety_mode           = SafetyMode::AskWrites;
    SecurityMode       security_mode         = SecurityMode::Standard;
    AgentExecutionMode execution_mode        = AgentExecutionMode::Manual;
    bool               sandbox_enabled       = true;
    bool               config_from_repo      = false;
    bool         git_worktree_isolation      = false;
    std::vector<std::string> allowed_read_roots = {"."};
    std::string pre_tool_hook;
    std::string post_tool_hook;
    std::string pre_commit_hook;
    std::string on_handoff_hook;

    // [ui] & [layout]
    std::string  theme               = "dark+"; // dark+ | monokai | solarized | high-contrast
    LayoutConfig layout;
    std::string  workspace_dir       = ".";
    std::string  harness_dir         = ".harness";

    // [collie] durable-wire remote access
    bool         collie_enabled      = false;
    std::string  collie_socket_path; // e.g. ~/.local/state/warp-harness/collie.sock
    std::string  collie_http_bind;   // optional loopback HTTP test bind (host:port)
    std::string  collie_bearer_token;

    // [profiles.<id>] & [spaces.<name>] multi-account per-project bindings
    std::string                       default_profile_id;
    std::vector<AccountProfile>       profiles;
    std::vector<SpaceProfileBinding>  space_bindings;

    // Runtime-only (never read from / written to TOML): set by AgentEngine when the active
    // endpoint+model is known to lack a vision encoder (WarpGrid /status vision_enabled=false or a
    // prior HTTP 400 vision rejection). Providers then send user content as text only.
    bool vision_input_disabled = false;
};

} // namespace wh
