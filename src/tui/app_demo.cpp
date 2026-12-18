#include "tui/app.hpp"

namespace wh::tui {

void TuiApp::populate_demo_state() {
    state_ = WorkbenchState{};
    state_.repo_name   = "warpgrid";
    state_.branch      = "feat/frente-a-pau-no-cuda";
    state_.model_label = "Qwen3-8B-Q4_K_M (Vulkan)";
    state_.smol_label  = "smol:1.7B";
    state_.theme       = get_theme("dark+");
    state_.focused_pane = 1;

    state_.layout = LayoutConfig{};
    state_.layout.cockpit_dock = CockpitDock::LeftBottom;
    state_.sync_from_layout();

    // 3 Spaces matching multi-project Herdr-style tree
    SpaceView sp_wg;
    sp_wg.id        = "warpgrid";
    sp_wg.name      = "warpgrid";
    sp_wg.repo_path = "/home/pin/projects/warpgrid";
    sp_wg.branch    = "feat/frente-a-pau-no-cuda";
    sp_wg.expanded  = true;
    sp_wg.modified  = 3;
    sp_wg.added     = 1;
    sp_wg.panes     = {
        {"wg-p1", "warpgrid", "p1", "Q5_K Vulkan",  "warpgrid", "Qwen3-8B-Q4_K_M (Vulkan)",
         "feat/frente-a-pau-no-cuda", PaneState::Working, 0, 31200, 71.0f},
        {"wg-p2", "warpgrid", "p2", "MLA DeepSeek", "warpgrid", "DeepSeek-R1-8B",
         "feat/mla-kv", PaneState::Done, 0, 9400, 38.0f}
    };

    SpaceView sp_wh;
    sp_wh.id        = "warp-harness";
    sp_wh.name      = "warp-harness";
    sp_wh.repo_path = "/home/pin/projects/warp-harness";
    sp_wh.branch    = "main";
    sp_wh.expanded  = true;
    sp_wh.modified  = 2;
    sp_wh.added     = 1;
    sp_wh.panes     = {
        {"wh-p1", "warp-harness", "p1", "TUI v2 Dock", "warp-harness", "Qwen3-8B-Q4_K_M",
         "main", PaneState::Working, 0, 5600, 44.0f},
        {"wh-p2", "warp-harness", "p2", "Collie Wire", "warp-harness", "Qwen3-4B",
         "main", PaneState::Idle, 0, 2000, 19.0f}
    };

    SpaceView sp_lam;
    sp_lam.id        = "letsappmeet";
    sp_lam.name      = "letsappmeet";
    sp_lam.repo_path = "/home/pin/projects/letsappmeet";
    sp_lam.branch    = "fix/db-tls";
    sp_lam.expanded  = false;
    sp_lam.modified  = 1;
    sp_lam.added     = 0;
    sp_lam.panes     = {
        {"lam-p1", "letsappmeet", "p1", "DB-TLS-01", "codex", "Qwen3-8B-Q4_K_M",
         "fix/db-tls", PaneState::Waiting, 1, 0, 52.0f}
    };

    state_.spaces = {sp_wg, sp_wh, sp_lam};
    state_.active_pane_id    = "wg-p1";
    state_.secondary_pane_id = "wh-p1";
    state_.selected_space_row = 1; // wg-p1
    state_.sidebar_subtab    = 0;

    state_.files = {
        {"src/",                           "src/",               true,  0, ' '},
        {"src/generic_model.hpp",          "generic_model.hpp",  false, 1, 'M'},
        {"src/gguf_loader.hpp",            "gguf_loader.hpp",    false, 1, 'M'},
        {"src/vulkan/",                    "vulkan/",            true,  1, ' '},
        {"src/vulkan/vk_gguf_backend.hpp", "vk_gguf_backend",    false, 2, 'M'},
        {"src/vulkan/spv_q5k.hpp",         "spv_q5k.hpp",        false, 2, 'A'},
        {"scratch.log",                    "scratch.log",        false, 1, '?'},
        {"include/tui/widgets.hpp",        "widgets.hpp",        false, 1, ' '},
        {"Makefile",                       "Makefile",           false, 0, ' '}
    };
    state_.selected_file_idx = 4;

    state_.steps = {
        {"s1", "Ler SPEC-01",         StepStatus::Done},
        {"s2", "Kernel Q5_K SPIR-V",  StepStatus::InProgress},
        {"s3", "Paridade CPU/Vulkan", StepStatus::Pending}
    };

    state_.checkpoints = {
        // oldest -> newest, same order as the ledger
        {13, "baseline (14m)",  "7c20d41a9e55", "8b31e02", 1733399280000LL},
        {14, "pre-q5k (2m)",    "a9f1c2e4b018", "8b31e02", 1733400000000LL}
    };

    Message m1;
    m1.role = Role::User;
    m1.content = "Implementar Q5_K SPIR-V em vulkan_kernels.hpp e validar paridade numerica.";
    m1.turn_index = 1;

    Message m2;
    m2.role = Role::Assistant;
    m2.content = "Adicionei emit_q5k_shader() em vulkan_kernels.hpp alinhado a subgrupos de 32 lanes. "
                 "Revise o hunk abaixo e pressione [a] para aceitar ou [r] para rejeitar.";
    m2.turn_index = 1;

    Message m3;
    m3.role = Role::Tool;
    m3.pruned = true;
    m3.artifact_id = "a83f1c902b1d";
    m3.content = "ctest --output-on-failure | exit=0 | 4820 tok -> .harness/artifacts/a83f1c902b1d.txt";
    m3.turn_index = 1;

    state_.messages = {m1, m2, m3};

    // Secondary pane messages for instant SplitVertical showcase
    state_.secondary_pane_title = "warp-harness · p1 TUI v2 Dock";
    Message sm1;
    sm1.role = Role::User;
    sm1.content = "Verificar render <1ms com Cockpit ancorado em LeftBottom e 3 Spaces.";
    Message sm2;
    sm2.role = Role::Assistant;
    sm2.content = "Layout LeftBottom ativo: 0 overlaps, Collie socket pronto, PSI 0.0% OK.";
    state_.secondary_messages = {sm1, sm2};

    state_.pending_diffs.clear();
    state_.pending_diffs.push_back(make_demo_diff());
    state_.active_diff_idx = 0;
    state_.active_hunk_idx = 0;

    state_.terminal_logs = {
        "$ make NO_CUDA=1 test_vulkan",
        "[PASS] test_q5k_parity (max_err=2.1e-5, cos=0.99999)",
        "[PASS] test_radix_prefix_cache (hit=96.4%, blocks=412/2048)"
    };

    auto& c = state_.cockpit;
    c.ctx_used_tokens      = 23265;
    c.ctx_hard_limit       = 65536;
    c.ctx_effective_limit  = 32768;
    c.ctx_pct              = 62.0f;
    c.effective_ctx_pct    = 71.0f;
    c.total_input_tokens   = 48200;
    c.total_reread_tokens  = 1700;
    c.total_cached_tokens  = 46500;
    c.total_output_tokens  = 4120;
    c.cache_hit_pct        = 96.4f;
    c.burn_tok_per_min     = 1400.0f;
    c.burn_sparkline       = {400.f, 700.f, 1100.f, 1850.f, 1500.f, 1200.f, 850.f, 1150.f, 900.f, 600.f};
    c.warpgrid_connected   = true;
    c.backend_name         = "Vulkan";
    c.model_name           = "Qwen3-8B-Q4_K_M";
    c.active_slot_id       = 0;
    c.kv_blocks_used       = 412;
    c.kv_blocks_total      = 2048;
    c.ssd_cache_enabled    = true;
    c.decode_tok_s         = 52.4f;
    c.prefill_tok_s        = 488.0f;
    c.zone                 = Zone::Yellow;
    c.frozen_prefix_tokens = 2048;
    c.frozen_prefix_blocks = 32;
    c.prefix_mutations     = 0;
    c.last_mutation_block  = -1;
    c.artifacts_pruned     = 3;
    c.handoff_count        = 1;
    c.mcp_servers_ok       = 2;

    // AgentCenter metrics, Linux MachineHealth & Collie status
    c.verdict              = CockpitVerdict::Compactar;
    c.payback_turns        = 4.2f;
    c.weighted_burn        = 48200;
    c.spend_30m_weighted   = 48200;
    c.reread_share_pct     = 12.4f;
    c.loop_max_streak      = 0;
    c.loop_repeated_max    = 1;

    constexpr uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
    c.machine.available        = true;
    c.machine.mem_total_bytes  = 32ULL * kGiB;
    c.machine.mem_avail_bytes  = static_cast<uint64_t>(17.8 * static_cast<double>(kGiB)); // 14.2/32.0 GB used
    c.machine.mem_used_pct     = 44.375f;
    c.machine.load_1m          = 1.42f;
    c.machine.load_5m          = 1.18f;
    c.machine.psi_mem_some10   = 0.0f;
    c.machine.psi_mem_full10   = 0.0f;
    c.machine.psi_io_some10    = 0.0f;
    c.machine.pressure_level   = 0; // OK

    c.collie_listening     = true;
    c.collie_phone_active  = true;
    c.collie_socket_path   = "~/.local/state/warp-harness/collie.sock";
    c.active_profile_id    = "claude-trabalho";
    c.active_profile_label = "Claude Work";
    c.handoff_age_min      = 42.0;
    c.handoff_due          = false;
    c.platform_name        = "Linux";

    // v2.3 Multi-Account Profiles (Default + Pessoal + Trabalho + Nuvem + Local)
    state_.default_profile_id = "claude-trabalho";
    state_.available_profiles = {
        {"claude-trabalho", "Claude Work",        "Trabalho", ProfileKind::ClaudeCli,  "claude-opus-4-6",
         "", "", "", "~/.claude-work", "", "", {}, 200000, 128000, true,  "Conectado (CLI logada)"},
        {"claude-pessoal",  "Claude Pessoal",     "Pessoal",  ProfileKind::ClaudeCli,  "claude-sonnet-4-6",
         "", "", "", "~/.claude",      "", "", {}, 200000, 128000, true,  "Conectado (CLI logada)"},
        {"codex-pessoal",   "GPT Codex Pessoal",  "Pessoal",  ProfileKind::CodexCli,   "gpt-5.4",
         "", "", "", "~/.codex",       "", "", {}, 272000, 128000, true,  "Conectado (Codex CLI)"},
        {"gemini-pessoal",  "Gemini Pessoal",     "Pessoal",  ProfileKind::AgyCli,     "gemini-4-neon",
         "", "", "", "~/.gemini",      "", "", {}, 1000000, 200000, true, "Conectado (AGY CLI)"},
        {"openrouter",      "OpenRouter",         "Nuvem",    ProfileKind::OpenRouter, "deepseek/deepseek-v3.2",
         "https://openrouter.ai/api/v1", "", "OPENROUTER_API_KEY", "", "", "", {}, 128000, 65536, false,
         "Defina OPENROUTER_API_KEY"},
        {"deepinfra",       "DeepInfra",          "Nuvem",    ProfileKind::DeepInfra,  "Qwen/Qwen3-Coder-480B",
         "https://api.deepinfra.com/v1/openai", "", "DEEPINFRA_API_KEY", "", "", "", {}, 128000, 65536, false,
         "Defina DEEPINFRA_API_KEY"},
        {"warpgrid-local",  "WarpGrid Local",     "Local",    ProfileKind::WarpGrid,   "Qwen3-8B-Q4_K_M",
         "http://127.0.0.1:8080", "", "", "", "", "", {}, 65536, 32768, true, "Servidor local ativo (Vulkan)"}
    };

    // v2.3 MCP & Platform Integrations (4th sidebar sub-tab: MCP)
    state_.integrations = {
        {"collie",         "Collie Remote",   "remote", "live",              "~/.local/state/warp-harness/collie.sock", true, true,  "ativa"},
        {"warpgrid",       "WarpGrid Engine", "engine", "live",              "http://127.0.0.1:8080",                   true, true,  "ativa"},
        {"mcp:context7",   "MCP context7",    "mcp",    "~/.claude",         "npx @upstash/context7-mcp",               true, true,  "ativa"},
        {"mcp:playwright", "MCP playwright",  "mcp",    "~/.claude",         "npx @playwright/mcp",                     true, true,  "pronta"},
        {"mcp:trio",       "MCP trio",        "mcp",    "warp-harness.toml", "trio-mcp",                                true, false, "pronta"}
    };

    // v2.3 On-Demand Insights (rendered ONLY when user clicks ◂ or presses F5 — closed by default!)
    state_.layout.agentcenter_open = false;
    state_.insights = {
        {"handoff_due",  "medium", 72, "warpgrid/p1 em 71% EFF (payback 4.2t)", {"71%", "4.2t"}},
        {"reread_high",  "low",    41, "Reread 12.4% em 30m (48.2K tok)",       {"12.4%", "48.2K"}},
        {"pane_waiting", "medium", 65, "letsappmeet/p1 aguardando [WAIT]",      {"letsappmeet"}}
    };

    // A2 Demo Project Candidates & AgenFK Board Cards
    state_.project_candidates = {
        {"agenfkplus",   "/home/pin/projects/agenfkplus",   "agenfk", "proj-agenfkplus"},
        {"warpgrid",     "/home/pin/projects/warpgrid",     "dir",    ""},
        {"warp-harness", "/home/pin/projects/warp-harness", "dir",    ""}
    };
    state_.agenfk_project_name = "warpgrid";
    state_.agenfk_project_id   = "proj-warpgrid";
    state_.agenfk_cards = {
        {"a1b2c3d4-0001", "a1b2c3", "TASK",  "Kernel Q5_K SPIR-V parity", "IN_PROGRESS", "feat/frente-a-pau-no-cuda"},
        {"d4e5f6a7-0002", "d4e5f6", "STORY", "Radix prefix cache SSD",    "TODO",        "feat/radix-ssd"}
    };

    // v2.8-v3.0 Demo Model Picker Catalog & Sovereign Memory entries
    state_.model_picker_items = {
        {"claude-trabalho", "Claude CLI",  "claude-opus-4-6",              "CLI",    true,  200000},
        {"codex-pessoal",   "Codex CLI",   "gpt-5.4",                      "CLI",    true,  272000},
        {"gemini-pessoal",  "Gemini CLI",  "gemini-4-neon",                "CLI",    true,  1000000},
        {"openrouter",      "OpenRouter",  "deepseek/deepseek-v3.2",       "TEXT",   false, 128000},
        {"openrouter",      "OpenRouter",  "google/gemini-2.5-pro",        "VISION", false, 1000000},
        {"openrouter",      "OpenRouter",  "black-forest-labs/flux.2-pro", "IMG",    false, 0},
        {"openrouter",      "OpenRouter",  "google/veo-3",                 "VID",    false, 0},
        {"deepinfra",       "DeepInfra",   "Qwen/Qwen3-Coder-480B",        "TEXT",   false, 128000},
        {"dgx-spark",       "DGX Spark",   "nvidia/llama-3.3-70b-fp4",     "TEXT",   true,  131072},
        {"warpgrid-local",  "WarpGrid",    "Qwen3-8B-Q4_K_M",              "TEXT",   true,  65536}
    };

    state_.memory_items = {
        {"mem-001", "GLOBAL", "preference", "Sem deps externas em C++20",
         "Preferir C++20 puro sem dependencias externas e 0 warnings com -Wall -Wextra.",
         true, "claude-opus-4-6"},
        {"mem-002", "PROJ",   "decision",   "Subgrupos 32 lanes no Q5_K SPIR-V",
         "Alinhar emit_q5k_shader() a subgrupos de 32 lanes para paridade CPU/Vulkan.",
         false, "Qwen3-8B-Q4_K_M"}
    };
    state_.memory_global_count  = 1;
    state_.memory_project_count = 1;
}

FileDiff TuiApp::make_demo_diff() {
    FileDiff d;
    d.path    = "src/vulkan/vulkan_kernels.hpp";
    d.added   = 48;
    d.removed = 4;

    DiffHunk h1;
    h1.old_start = 312;
    h1.old_count = 6;
    h1.new_start = 312;
    h1.new_count = 18;
    h1.header    = "@@ -312,6 +312,18 @@ emit_gguf_gemm";
    h1.lines     = {
        "   if (type == Q4_K) return emit_q4k_shader(b);",
        "-  if (type == Q5_K) return false;",
        "+  if (type == Q5_K) return emit_q5k_shader(b);",
        "+  if (type == Q6_K) return emit_q6k_shader(b);",
        "   return emit_fallback_f16(b);"
    };
    h1.decision = HunkDecision::Pending;

    DiffHunk h2;
    h2.old_start = 408;
    h2.old_count = 4;
    h2.new_start = 420;
    h2.new_count = 8;
    h2.header    = "@@ -408,4 +420,8 @@ register_spirv_pipelines";
    h2.lines     = {
        "   reg(Q4_K, spv_q4k_gemv);",
        "-  // TODO: Q5_K",
        "+  reg(Q5_K, spv_q5k_gemv);",
        "   return true;"
    };
    h2.decision = HunkDecision::Pending;

    d.hunks = {h1, h2};
    return d;
}

} // namespace wh::tui
