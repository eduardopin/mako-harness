// Comprehensive unit & integration tests for Workstream U1:
// Built-in Model Catalog, Smart Matcher, Token Budget Optimizer, /v1/models JSON Parser,
// Deterministic Zero-Token Auto-Discovery Engine, and MCP/Collie/WarpGrid/Git Integration Discovery.

#include "harness/auto_discover.hpp"
#include "harness/model_catalog.hpp"

#include <arpa/inet.h>
#include <chrono>
#include <cmath>
#include <iostream>
#include <map>
#include <netinet/in.h>
#include <set>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond)                                                                                   \
    do {                                                                                              \
        if (cond) {                                                                                   \
            ++g_passed;                                                                               \
        } else {                                                                                      \
            ++g_failed;                                                                               \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " (" << #cond << ")\n";          \
        }                                                                                             \
    } while (0)

const wh::AccountProfile* find_profile(const std::vector<wh::AccountProfile>& list, const std::string& id) {
    for (const auto& p : list) {
        if (p.id == id) return &p;
    }
    return nullptr;
}

const wh::IntegrationEntry* find_integration(const std::vector<wh::IntegrationEntry>& list, const std::string& id) {
    for (const auto& e : list) {
        if (e.id == id) return &e;
    }
    return nullptr;
}

void test_builtin_catalog_integrity() {
    std::cout << "[TEST] Built-in model catalog integrity (>= 30 models, valid fields, no duplicates)...\n";

    const auto& cat = wh::builtin_model_catalog();
    CHECK(cat.size() >= 30);

    std::set<std::string> ids;
    std::set<std::string> families;
    std::set<std::string> providers;

    for (const auto& m : cat) {
        CHECK(!m.id.empty());
        CHECK(ids.insert(m.id).second);
        CHECK(!m.family.empty());
        CHECK(!m.provider_hint.empty());
        CHECK(m.context_window >= 8192);
        CHECK(m.effective_sweet_spot > 0);
        CHECK(m.effective_sweet_spot <= m.context_window);
        CHECK(m.cache_read_multiplier > 0.0f && m.cache_read_multiplier <= 1.0f);
        CHECK(m.compact_trigger_pct >= 60.0f && m.compact_trigger_pct <= 85.0f);
        CHECK(m.supported_commands.size() >= 8);
        families.insert(m.family);
        providers.insert(m.provider_hint);
    }

    CHECK(families.count("claude") == 1);
    CHECK(families.count("gemini") == 1);
    CHECK(families.count("gpt") == 1);
    CHECK(families.count("deepseek") == 1);
    CHECK(families.count("qwen") == 1);
    CHECK(families.count("llama") == 1);
    CHECK(families.count("kimi") == 1);
    CHECK(families.count("glm") == 1);
    CHECK(families.count("mistral") == 1);
    CHECK(families.count("gemma") == 1);
    CHECK(families.count("phi") == 1);

    CHECK(providers.count("anthropic") == 1);
    CHECK(providers.count("google") == 1);
    CHECK(providers.count("openai") == 1);
    CHECK(providers.count("openrouter") == 1);
    CHECK(providers.count("deepinfra") == 1);
    CHECK(providers.count("local") == 1);
}

void test_lookup_model_spec() {
    std::cout << "[TEST] Smart lookup_model_spec across Anthropic, Google, OpenAI, OpenRouter, DeepInfra, GGUF, fallback...\n";

    // Anthropic
    {
        auto m = wh::lookup_model_spec("anthropic/claude-opus-4-6");
        CHECK(m.id == "anthropic/claude-opus-4-6");
        CHECK(m.family == "claude");
        CHECK(m.provider_hint == "anthropic");
        CHECK(m.context_window == 200000u);
        CHECK(m.supports_thinking);
        CHECK(std::fabs(m.cache_read_multiplier - 0.10f) < 0.001f);

        auto m2 = wh::lookup_model_spec("claude-sonnet-4-6");
        CHECK(m2.id == "anthropic/claude-sonnet-4-6");
        CHECK(m2.family == "claude");

        auto m3 = wh::lookup_model_spec("anthropic/claude-opus-4.6");
        CHECK(m3.id == "anthropic/claude-opus-4-6");

        auto m4 = wh::lookup_model_spec("claude-haiku-4-5-20260115");
        CHECK(m4.id == "anthropic/claude-haiku-4-5");
    }

    // Google (including gemini-4-neon)
    {
        auto m = wh::lookup_model_spec("gemini-4-neon");
        CHECK(m.id == "google/gemini-4-neon");
        CHECK(m.family == "gemini");
        CHECK(m.provider_hint == "google");
        CHECK(m.context_window == 1048576u);
        CHECK(m.effective_sweet_spot == 131072u);
        CHECK(std::fabs(m.cache_read_multiplier - 0.25f) < 0.001f);
        CHECK(m.supports_thinking);

        auto m2 = wh::lookup_model_spec("google/gemini-2.5-pro");
        CHECK(m2.id == "google/gemini-2.5-pro");
        CHECK(m2.family == "gemini");

        auto m3 = wh::lookup_model_spec("gemini-2.5-flash");
        CHECK(m3.id == "google/gemini-2.5-flash");
    }

    // OpenAI
    {
        auto m = wh::lookup_model_spec("openai/gpt-5.4");
        CHECK(m.id == "openai/gpt-5.4");
        CHECK(m.family == "gpt");
        CHECK(m.provider_hint == "openai");

        auto m2 = wh::lookup_model_spec("gpt-5.6");
        CHECK(m2.id == "openai/gpt-5.6");

        auto m3 = wh::lookup_model_spec("o3");
        CHECK(m3.id == "openai/o3");
        CHECK(m3.supports_thinking);

        auto m4 = wh::lookup_model_spec("o4-mini");
        CHECK(m4.id == "openai/o4-mini");

        auto m5 = wh::lookup_model_spec("gpt-4.1");
        CHECK(m5.id == "openai/gpt-4.1");
        CHECK(m5.context_window == 1047576u);
    }

    // OpenRouter prefixes & tags
    {
        auto ds = wh::lookup_model_spec("deepseek/deepseek-v3");
        CHECK(ds.id == "deepseek-ai/DeepSeek-V3");
        CHECK(ds.family == "deepseek");

        auto dsr1 = wh::lookup_model_spec("deepseek/deepseek-r1:free");
        CHECK(dsr1.id == "deepseek-ai/DeepSeek-R1");
        CHECK(dsr1.supports_thinking);

        auto qc = wh::lookup_model_spec("qwen/qwen3-coder");
        CHECK(qc.id == "Qwen/Qwen3-Coder-480B-A35B-Instruct");
        CHECK(qc.family == "qwen");

        auto kimi = wh::lookup_model_spec("moonshotai/kimi-k2");
        CHECK(kimi.id == "moonshotai/Kimi-K2-Instruct");
        CHECK(kimi.family == "kimi");

        auto glm = wh::lookup_model_spec("z-ai/glm-4.5");
        CHECK(glm.id == "zai-org/GLM-4.5");
        CHECK(glm.family == "glm");
    }

    // DeepInfra prefixes
    {
        auto dsv32 = wh::lookup_model_spec("deepseek-ai/DeepSeek-V3.2");
        CHECK(dsv32.id == "deepseek-ai/DeepSeek-V3.2");
        CHECK(dsv32.family == "deepseek");
        CHECK(dsv32.context_window == 163840u);

        auto dsv41 = wh::lookup_model_spec("deepseek-ai/DeepSeek-V4.1");
        CHECK(dsv41.id == "deepseek-ai/DeepSeek-V4.1");
        CHECK(dsv41.family == "deepseek");

        auto mav = wh::lookup_model_spec("meta-llama/Llama-4-Maverick");
        CHECK(mav.id == "meta-llama/Llama-4-Maverick-17B-128E-Instruct");
        CHECK(mav.family == "llama");
        CHECK(mav.context_window == 1048576u);

        auto scout = wh::lookup_model_spec("meta-llama/Llama-4-Scout");
        CHECK(scout.id == "meta-llama/Llama-4-Scout-17B-16E-Instruct");
        CHECK(scout.family == "llama");

        auto l33 = wh::lookup_model_spec("meta-llama/Llama-3.3-70B-Instruct");
        CHECK(l33.id == "meta-llama/Llama-3.3-70B-Instruct");
    }

    // Local GGUF filenames & Ollama tags
    {
        auto g1 = wh::lookup_model_spec("DeepSeek-R1-Distill-Llama-8B-Q4_K_M.gguf");
        CHECK(g1.id == "deepseek-ai/DeepSeek-R1-Distill-Llama-8B");
        CHECK(g1.family == "deepseek");
        CHECK(g1.effective_sweet_spot <= 24576u);

        auto g2 = wh::lookup_model_spec("/models/local/Qwen3-8B-Q4_K_M.gguf");
        CHECK(g2.id == "Qwen/Qwen3-8B");
        CHECK(g2.family == "qwen");
        CHECK(g2.effective_sweet_spot <= 24576u);

        auto g3 = wh::lookup_model_spec("Qwen3-8B-Q4_K_M");
        CHECK(g3.id == "Qwen/Qwen3-8B");

        auto g4 = wh::lookup_model_spec("qwen3:14b");
        CHECK(g4.id == "Qwen/Qwen3-14B");

        auto g5 = wh::lookup_model_spec("gemma3:27b");
        CHECK(g5.id == "google/gemma-3-27b-it");
        CHECK(g5.family == "gemma");

        auto g6 = wh::lookup_model_spec("phi4:latest");
        CHECK(g6.id == "microsoft/phi-4");
        CHECK(g6.family == "phi");

        auto g7 = wh::lookup_model_spec("deepseek-r1-distill-8b");
        CHECK(g7.id == "deepseek-ai/DeepSeek-R1-Distill-Llama-8B");

        auto g8 = wh::lookup_model_spec("devstral");
        CHECK(g8.id == "mistralai/Devstral-Small-2505");
        CHECK(g8.family == "mistral");
    }

    // Unknown & fallback handling (and verify "foo3" does NOT falsely match "o3"!)
    {
        auto u1 = wh::lookup_model_spec("acme/mystery-model");
        CHECK(u1.id == "acme/mystery-model");
        CHECK(u1.family == "generic");
        CHECK(u1.context_window > 0);
        CHECK(u1.effective_sweet_spot <= u1.context_window);

        auto u2 = wh::lookup_model_spec("foo3-custom-7b-Q4_K_M.gguf");
        CHECK(u2.family == "generic");
        CHECK(u2.provider_hint == "local");
        CHECK(u2.effective_sweet_spot <= 24576u);

        auto u3 = wh::lookup_model_spec("anthropic/claude-next-exp");
        CHECK(u3.family == "claude");
        CHECK(u3.provider_hint == "anthropic");
        CHECK(u3.context_window == 200000u);
    }
}

void test_compute_optimal_token_budget() {
    std::cout << "[TEST] compute_optimal_token_budget (SLMs vs frontier models + user overrides)...\n";

    // Local 8B SLM -> tight sweet spot & aggressive pruning
    {
        auto plan = wh::compute_optimal_token_budget("Qwen3-8B-Q4_K_M.gguf");
        CHECK(plan.hard_ctx == 65536u);
        CHECK(plan.effective_ctx <= 24576u);
        CHECK(plan.prune_threshold <= 900u);
        CHECK(plan.auto_handoff_pct <= 70.0f);
        CHECK(plan.target_post_compact_tokens >= 2048u);
        CHECK(plan.target_post_compact_tokens < plan.effective_ctx / 2u);
        CHECK(!plan.rationale.empty());
    }

    // Frontier 200K model -> cost-saving effective sweet spot (< hard_ctx)
    {
        auto plan = wh::compute_optimal_token_budget("anthropic/claude-opus-4-6");
        CHECK(plan.hard_ctx == 200000u);
        CHECK(plan.effective_ctx < plan.hard_ctx);
        CHECK(plan.effective_ctx == 96000u);
        CHECK(plan.prune_threshold == 1800u);
        CHECK(std::fabs(plan.auto_handoff_pct - 75.0f) < 0.01f);
        CHECK(plan.rationale.find("sweet spot") != std::string::npos);
    }

    // Frontier 1M model -> prevents context rot & huge reread spend
    {
        auto plan = wh::compute_optimal_token_budget("google/gemini-4-neon");
        CHECK(plan.hard_ctx == 1048576u);
        CHECK(plan.effective_ctx == 131072u);
        CHECK(plan.effective_ctx < plan.hard_ctx);
        CHECK(plan.prune_threshold == 2400u);
    }

    // User overrides take precedence and enforce effective_ctx <= hard_ctx
    {
        auto p1 = wh::compute_optimal_token_budget("google/gemini-4-neon", 65536, 0);
        CHECK(p1.hard_ctx == 65536u);
        CHECK(p1.effective_ctx <= p1.hard_ctx);
        CHECK(p1.effective_ctx == 49152u); // 75% of narrowed hard_ctx
        CHECK(p1.rationale.find("override") != std::string::npos);

        auto p2 = wh::compute_optimal_token_budget("anthropic/claude-opus-4-6", 200000, 140000);
        CHECK(p2.hard_ctx == 200000u);
        CHECK(p2.effective_ctx == 140000u);

        // User effective override exceeding hard_ctx is safely clamped
        auto p3 = wh::compute_optimal_token_budget("Qwen/Qwen3-8B", 32768, 99999);
        CHECK(p3.hard_ctx == 32768u);
        CHECK(p3.effective_ctx == 32768u);
    }
}

void test_parse_openai_models_json() {
    std::cout << "[TEST] parse_openai_models_json (OpenRouter, DeepInfra, Ollama, malformed)...\n";

    // OpenRouter sample payload
    const std::string or_payload = R"JSON({
      "data": [
        {
          "id": "deepseek/deepseek-v3",
          "context_length": 131072,
          "supported_parameters": ["tools", "temperature"]
        },
        {
          "id": "qwen/qwen3-coder",
          "top_provider": { "context_length": 262144 },
          "supported_parameters": ["tools", "reasoning"]
        },
        {
          "id": "deepseek/deepseek-v3",
          "context_length": 131072
        }
      ]
    })JSON";

    auto or_models = wh::parse_openai_models_json(or_payload, "openrouter");
    CHECK(or_models.size() == 2); // duplicate deduplicated
    if (or_models.size() == 2) {
        CHECK(or_models[0].id == "deepseek/deepseek-v3");
        CHECK(or_models[0].family == "deepseek");
        CHECK(or_models[0].provider_hint == "openrouter");
        CHECK(or_models[0].context_window == 131072u);
        CHECK(or_models[0].supports_tools);

        CHECK(or_models[1].id == "qwen/qwen3-coder");
        CHECK(or_models[1].family == "qwen");
        CHECK(or_models[1].context_window == 262144u);
        CHECK(or_models[1].supports_thinking);
    }

    // DeepInfra sample payload (with metadata.context_length and a novel custom model)
    const std::string di_payload = R"JSON({
      "object": "list",
      "data": [
        {
          "id": "deepseek-ai/DeepSeek-V3.2",
          "metadata": { "context_length": 163840 }
        },
        {
          "id": "meta-llama/Llama-4-Maverick-17B-128E-Instruct",
          "max_model_len": 1048576
        },
        {
          "id": "org/custom-future-model",
          "context_length": 200000
        }
      ]
    })JSON";

    auto di_models = wh::parse_openai_models_json(di_payload, "deepinfra");
    CHECK(di_models.size() == 3);
    if (di_models.size() == 3) {
        CHECK(di_models[0].id == "deepseek-ai/DeepSeek-V3.2");
        CHECK(di_models[0].provider_hint == "deepinfra");
        CHECK(di_models[0].context_window == 163840u);

        CHECK(di_models[1].family == "llama");
        CHECK(di_models[1].context_window == 1048576u);

        CHECK(di_models[2].id == "org/custom-future-model");
        CHECK(di_models[2].family == "generic");
        CHECK(di_models[2].context_window == 200000u);
        CHECK(di_models[2].effective_sweet_spot <= 131072u);
    }

    // Ollama /api/tags format
    const std::string ollama_payload = R"JSON({
      "models": [
        { "name": "qwen3:8b" },
        { "name": "gemma3:27b" }
      ]
    })JSON";
    auto ol_models = wh::parse_openai_models_json(ollama_payload, "local");
    CHECK(ol_models.size() == 2);
    if (ol_models.size() == 2) {
        CHECK(ol_models[0].id == "qwen3:8b");
        CHECK(ol_models[0].family == "qwen");
        CHECK(ol_models[0].provider_hint == "local");
        CHECK(ol_models[1].family == "gemma");
    }

    // Malformed JSON handled safely
    CHECK(wh::parse_openai_models_json("{broken json").empty());
    CHECK(wh::parse_openai_models_json("").empty());
}

void test_auto_discovery_cases() {
    std::cout << "[TEST] run_auto_discovery (MAKO Nativo Puro: Case A single native API, Case B multi-account + zero secrets + no CLI masquerade, Case C 0 accounts)...\n";

    // ---- Case A: Only 1 ready native API account (ANTHROPIC_API_KEY) — even when legacy CLI binaries exist! ----
    {
        wh::DiscoveryEnv env;
        env.home_dir      = "/home/dev";
        env.workspace_dir = "/work/app";
        env.get_env       = [](const std::string& k) {
            return (k == "ANTHROPIC_API_KEY") ? std::string("sk-ant-api03-SUPERSECRET-KEY-123456") : std::string{};
        };
        env.find_bin      = [](const std::string& bin) {
            // Presence of claude/agy/codex binaries MUST NOT create hidden CLI masquerading profiles!
            if (bin == "claude") return std::string("/usr/local/bin/claude");
            if (bin == "agy")    return std::string("/usr/local/bin/agy");
            if (bin == "codex")  return std::string("/usr/local/bin/codex");
            return std::string{};
        };
        env.path_exists   = [](const std::string& p) {
            return p == "/home/dev/.claude/.credentials.json" || p == "/home/dev/.claude";
        };
        env.read_file     = [](const std::string&) { return std::string{}; };
        env.tcp_probe     = [](const std::string&, int) { return false; };

        auto res = wh::run_auto_discovery(env);
        CHECK(res.ready_count == 1u);
        CHECK(res.single_account_auto_default == true);
        CHECK(res.recommended_default_id == "nuvem-anthropic");
        CHECK(res.summary.find("Default") != std::string::npos);

        for (const auto& p : res.profiles) {
            CHECK(!wh::is_legacy_cli_profile_kind(p.kind));
            CHECK(p.api_key.empty());
            CHECK(p.status_hint.find("SUPERSECRET") == std::string::npos);
        }

        const auto* pa = find_profile(res.profiles, "nuvem-anthropic");
        CHECK(pa != nullptr);
        if (pa) {
            CHECK(pa->detected_ready);
            CHECK(pa->category == "Nuvem");
            CHECK(wh::is_anthropic_native_profile(*pa));
            CHECK(pa->endpoint == wh::kDefaultAnthropicEndpoint);
            CHECK(pa->api_key_env == "ANTHROPIC_API_KEY");
            CHECK(pa->ctx_hard_limit == 200000u);
            CHECK(pa->ctx_effective_limit == 96000u);
        }
    }

    // ---- Case B: All 8 native accounts across Nuvem & Local + ZERO secret leaks + ZERO CLI masquerading ----
    {
        const std::string secret_ant = "sk-ant-api03-SUPERSECRET-ANTHROPIC-778899";
        const std::string secret_oai = "sk-proj-SUPERSECRET-OPENAI-334455";
        const std::string secret_or  = "sk-or-v1-SUPERSECRET-OPENROUTER-998877";
        const std::string secret_di  = "di-SUPERSECRET-DEEPINFRA-112233";
        const std::string secret_gem = "AIzaSySUPERSECRET-GEMINI-445566";

        std::map<std::string, std::string> env_vars = {
            {"ANTHROPIC_API_KEY",     secret_ant},
            {"OPENAI_API_KEY",        secret_oai},
            {"GOOGLE_CLOUD_PROJECT",  "mako-prod-vertex"},
            {"GOOGLE_CLOUD_LOCATION", "us-central1"},
            {"OPENROUTER_API_KEY",    secret_or},
            {"DEEPINFRA_API_KEY",     secret_di},
            {"GEMINI_API_KEY",        secret_gem}
        };
        std::map<std::string, std::string> bins = {
            {"claude", "/usr/bin/claude"},
            {"codex",  "/usr/bin/codex"},
            {"agy",    "/usr/bin/agy"},
            {"gcloud", "/usr/bin/gcloud"},
            {"git",    "/usr/bin/git"}
        };
        std::set<std::string> existing = {
            "/home/dev/.claude",
            "/home/dev/.codex",
            "/home/dev/.gemini",
            "/home/dev/.config/gcloud/application_default_credentials.json",
            "/work/app/.git",
            "/work/app/.git/HEAD"
        };

        wh::DiscoveryEnv env;
        env.home_dir      = "/home/dev";
        env.workspace_dir = "/work/app";
        env.get_env       = [&](const std::string& k) {
            auto it = env_vars.find(k);
            return it == env_vars.end() ? std::string{} : it->second;
        };
        env.find_bin      = [&](const std::string& b) {
            auto it = bins.find(b);
            return it == bins.end() ? std::string{} : it->second;
        };
        env.path_exists   = [&](const std::string& p) { return existing.count(p) > 0; };
        env.read_file     = [&](const std::string& p) {
            if (p == "/work/app/.git/HEAD") return std::string("ref: refs/heads/feat/u1\n");
            return std::string{};
        };
        env.tcp_probe     = [](const std::string& host, int port) {
            return host == "127.0.0.1" && (port == 8080 || port == 11434);
        };

        auto res = wh::run_auto_discovery(env);
        CHECK(res.ready_count == 8u);
        CHECK(res.single_account_auto_default == false);
        CHECK(res.recommended_default_id == "nuvem-anthropic");

        std::set<std::string> seen_categories;
        for (const auto& p : res.profiles) {
            seen_categories.insert(p.category);
            CHECK(p.detected_ready);
            CHECK(!wh::is_legacy_cli_profile_kind(p.kind));
            // CRITICAL: Zero secrets anywhere!
            CHECK(p.api_key.empty());
            CHECK(p.status_hint.find(secret_ant) == std::string::npos);
            CHECK(p.status_hint.find(secret_oai) == std::string::npos);
            CHECK(p.status_hint.find(secret_or) == std::string::npos);
            CHECK(p.status_hint.find(secret_di) == std::string::npos);
            CHECK(p.status_hint.find(secret_gem) == std::string::npos);
            CHECK(p.label.find(secret_ant) == std::string::npos);
            CHECK(p.label.find(secret_oai) == std::string::npos);
            CHECK(p.label.find(secret_or) == std::string::npos);
            CHECK(p.label.find(secret_di) == std::string::npos);
            CHECK(p.label.find(secret_gem) == std::string::npos);
        }
        CHECK(res.summary.find(secret_ant) == std::string::npos);
        CHECK(res.summary.find(secret_oai) == std::string::npos);
        CHECK(res.summary.find(secret_or) == std::string::npos);
        CHECK(res.summary.find(secret_di) == std::string::npos);
        CHECK(res.summary.find(secret_gem) == std::string::npos);

        CHECK(seen_categories.count("Nuvem") == 1);
        CHECK(seen_categories.count("Local") == 1);

        const auto* p_ant = find_profile(res.profiles, "nuvem-anthropic");
        CHECK(p_ant != nullptr && wh::is_anthropic_native_profile(*p_ant) &&
              p_ant->api_key_env == "ANTHROPIC_API_KEY" && p_ant->detected_ready);

        const auto* p_oai = find_profile(res.profiles, "nuvem-openai");
        CHECK(p_oai != nullptr && wh::is_openai_responses_native_profile(*p_oai) &&
              p_oai->api_key_env == "OPENAI_API_KEY" && p_oai->detected_ready);

        const auto* p_vtx = find_profile(res.profiles, "nuvem-vertex");
        CHECK(p_vtx != nullptr && wh::is_vertex_gemini_native_profile(*p_vtx) &&
              p_vtx->detected_ready);

        const auto* p_or = find_profile(res.profiles, "nuvem-openrouter");
        CHECK(p_or != nullptr && p_or->kind == wh::ProfileKind::OpenRouter &&
              p_or->api_key_env == "OPENROUTER_API_KEY" &&
              p_or->status_hint.find("OPENROUTER_API_KEY") != std::string::npos);

        const auto* p_di = find_profile(res.profiles, "nuvem-deepinfra");
        CHECK(p_di != nullptr && p_di->kind == wh::ProfileKind::DeepInfra &&
              p_di->api_key_env == "DEEPINFRA_API_KEY" &&
              p_di->status_hint.find("DEEPINFRA_API_KEY") != std::string::npos);

        const auto* p_ai = find_profile(res.profiles, "nuvem-aistudio");
        CHECK(p_ai != nullptr && p_ai->kind == wh::ProfileKind::GoogleAIStudio &&
              p_ai->api_key_env == "GEMINI_API_KEY" &&
              p_ai->status_hint.find("GEMINI_API_KEY") != std::string::npos);

        const auto* p_wg = find_profile(res.profiles, "local-warpgrid");
        CHECK(p_wg != nullptr && p_wg->kind == wh::ProfileKind::WarpGrid &&
              p_wg->category == "Local" && p_wg->detected_ready);

        const auto* p_ol = find_profile(res.profiles, "local-ollama");
        CHECK(p_ol != nullptr && p_ol->kind == wh::ProfileKind::OpenAICompat &&
              p_ol->category == "Local" && p_ol->detected_ready);
    }

    // ---- Case C: 0 accounts ready -> helpful setup hints for every native connection ----
    {
        wh::DiscoveryEnv env;
        env.home_dir      = "/home/empty";
        env.workspace_dir = "/tmp/empty";
        env.get_env       = [](const std::string&) { return std::string{}; };
        env.find_bin      = [](const std::string&) { return std::string{}; };
        env.path_exists   = [](const std::string&) { return false; };
        env.read_file     = [](const std::string&) { return std::string{}; };
        env.tcp_probe     = [](const std::string&, int) { return false; };

        auto res = wh::run_auto_discovery(env);
        CHECK(res.ready_count == 0u);
        CHECK(res.single_account_auto_default == false);
        CHECK(res.recommended_default_id == "local-warpgrid");
        CHECK(res.profiles.size() == 8u);
        CHECK(!res.summary.empty());

        for (const auto& p : res.profiles) {
            CHECK(!p.detected_ready);
            CHECK(!wh::is_legacy_cli_profile_kind(p.kind));
            CHECK(!p.status_hint.empty());
        }

        const auto* p_or = find_profile(res.profiles, "nuvem-openrouter");
        CHECK(p_or != nullptr && p_or->status_hint == "Defina OPENROUTER_API_KEY");
    }
}

void test_discover_integrations() {
    std::cout << "[TEST] discover_integrations (.mcp.json, ~/.claude/settings.json, agy mcp, Collie, WarpGrid, Git, zero leaks)...\n";

    const std::string leaked_token = "sk-live-DO-NOT-LEAK-99999";
    const std::string leaked_pass  = "superSecretPass42";
    const std::string leaked_env   = "ghp_SHOULDNEVERAPPEAR123456";

    const std::string ws_mcp_json =
        std::string(R"JSON({
      "mcpServers": {
        "context7": {
          "command": "npx",
          "args": ["-y", "@upstash/context7-mcp", "--api-key=)JSON") + leaked_token +
        std::string(R"JSON("],
          "env": { "CONTEXT7_TOKEN": ")JSON") + leaked_env +
        std::string(R"JSON(" }
        },
        "remote-docs": {
          "url": "https://alice:)JSON") + leaked_pass +
        std::string(R"JSON(@mcp.example.com/sse?token=)JSON") + leaked_token +
        std::string(R"JSON("
        }
      }
    })JSON");

    const std::string claude_settings_json = R"JSON({
      "mcpServers": {
        "context7": {
          "command": "should-be-shadowed-by-workspace"
        },
        "playwright": {
          "command": "npx",
          "args": ["@playwright/mcp@latest"]
        },
        "legacy-off": {
          "command": "node",
          "args": ["old.js"],
          "disabled": true
        }
      }
    })JSON";

    const std::string agy_mcp_json = R"JSON({
      "mcpServers": {
        "trio": {
          "command": "/usr/local/bin/trio-mcp",
          "args": ["--mode", "read"]
        }
      }
    })JSON";

    std::map<std::string, std::string> files = {
        {"/work/repo/.mcp.json", ws_mcp_json},
        {"/home/dev/.claude/settings.json", claude_settings_json},
        {"/home/dev/.gemini/antigravity-cli/mcp_config.json", agy_mcp_json},
        {"/work/repo/.git/HEAD", "ref: refs/heads/main\n"}
    };

    wh::DiscoveryEnv env;
    env.home_dir      = "/home/dev";
    env.workspace_dir = "/work/repo";
    env.get_env       = [](const std::string&) { return std::string{}; };
    env.find_bin      = [](const std::string& bin) {
        return (bin == "git") ? std::string("/usr/bin/git") : std::string{};
    };
    env.path_exists   = [&](const std::string& p) {
        return files.count(p) > 0 || p == "/work/repo/.git";
    };
    env.read_file     = [&](const std::string& p) {
        auto it = files.find(p);
        return it == files.end() ? std::string{} : it->second;
    };
    env.tcp_probe     = [](const std::string& host, int port) {
        return host == "127.0.0.1" && port == 8080;
    };

    auto items = wh::discover_integrations(env, true, "/tmp/collie.sock");

    // Verify zero secret leakage across EVERY integration entry!
    for (const auto& e : items) {
        CHECK(e.command_or_target.find(leaked_token) == std::string::npos);
        CHECK(e.command_or_target.find(leaked_pass) == std::string::npos);
        CHECK(e.command_or_target.find(leaked_env) == std::string::npos);
        CHECK(e.status_text.find(leaked_token) == std::string::npos);
        CHECK(e.status_text.find(leaked_pass) == std::string::npos);
        CHECK(e.status_text.find(leaked_env) == std::string::npos);
    }

    // Workspace context7 takes precedence over ~/.claude/settings.json
    const auto* ctx7 = find_integration(items, "mcp:context7");
    CHECK(ctx7 != nullptr);
    if (ctx7) {
        CHECK(ctx7->kind == "mcp");
        CHECK(ctx7->source == ".mcp.json");
        CHECK(ctx7->enabled);
        CHECK(ctx7->command_or_target.find("npx") != std::string::npos);
        CHECK(ctx7->command_or_target.find("<redacted>") != std::string::npos);
    }

    // Remote URL stripped of credentials & query string
    const auto* rdocs = find_integration(items, "mcp:remote-docs");
    CHECK(rdocs != nullptr);
    if (rdocs) {
        CHECK(rdocs->command_or_target == "https://mcp.example.com/sse");
    }

    // Claude settings MCP servers
    const auto* pw = find_integration(items, "mcp:playwright");
    CHECK(pw != nullptr);
    if (pw) {
        CHECK(pw->source == "~/.claude/settings.json");
        CHECK(pw->enabled);
        CHECK(pw->status_text == "pronta");
    }

    const auto* off = find_integration(items, "mcp:legacy-off");
    CHECK(off != nullptr);
    if (off) {
        CHECK(!off->enabled);
        CHECK(off->status_text == "desativada");
    }

    // Antigravity MCP config
    const auto* trio = find_integration(items, "mcp:trio");
    CHECK(trio != nullptr);
    if (trio) {
        CHECK(trio->source == "~/.gemini/antigravity-cli/mcp_config.json");
        CHECK(trio->command_or_target == "/usr/local/bin/trio-mcp --mode read");
    }

    // Collie active
    const auto* collie = find_integration(items, "collie");
    CHECK(collie != nullptr);
    if (collie) {
        CHECK(collie->kind == "remote");
        CHECK(collie->connected);
        CHECK(collie->status_text == "ativa");
        CHECK(collie->command_or_target == "/tmp/collie.sock");
    }

    // WarpGrid live
    const auto* wg = find_integration(items, "warpgrid");
    CHECK(wg != nullptr);
    if (wg) {
        CHECK(wg->kind == "engine");
        CHECK(wg->connected);
        CHECK(wg->status_text == "ativa");
    }

    // Git branch
    const auto* git = find_integration(items, "git");
    CHECK(git != nullptr);
    if (git) {
        CHECK(git->kind == "vcs");
        CHECK(git->connected);
        CHECK(git->command_or_target == "branch:main");
        CHECK(git->status_text == "ativa");
    }
}

void test_fast_tcp_probe_loopback() {
    std::cout << "[TEST] fast_tcp_probe live loopback listener & closed port timeout bound...\n";

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    if (fd < 0) return;

    int opt = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = 0;
    CHECK(::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);

    socklen_t len = sizeof(addr);
    CHECK(::getsockname(fd, reinterpret_cast<struct sockaddr*>(&addr), &len) == 0);
    const int port = static_cast<int>(ntohs(addr.sin_port));
    CHECK(port > 0);
    CHECK(::listen(fd, 4) == 0);

    auto t0 = std::chrono::steady_clock::now();
    CHECK(wh::fast_tcp_probe("127.0.0.1", port, 120) == true);
    auto t1 = std::chrono::steady_clock::now();
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count() < 200);

    ::close(fd);

    auto t2 = std::chrono::steady_clock::now();
    CHECK(wh::fast_tcp_probe("127.0.0.1", port, 120) == false);
    auto t3 = std::chrono::steady_clock::now();
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(t3 - t2).count() < 200);
}

void test_discover_live_warpgrid_dynamic_ports() {
    std::cout << "[TEST] discover_live_warpgrid official port 38471, WARPGRID_PORT override & legacy fallback...\n";
    // 1. Official default 38471 detected
    {
        wh::DiscoveryEnv env;
        env.get_env   = [](const std::string&) { return std::string{}; };
        env.tcp_probe = [](const std::string& host, int port) {
            return host == "127.0.0.1" && port == 38471;
        };
        auto info = wh::discover_live_warpgrid(env);
        CHECK(info.online);
        CHECK(info.port == 38471);
        CHECK(info.endpoint == "http://127.0.0.1:38471");
        CHECK(!info.model.empty());
    }
    // 2. Explicit WARPGRID_PORT override takes precedence over 38471/18093/8080
    {
        wh::DiscoveryEnv env;
        env.get_env = [](const std::string& k) {
            return (k == "WARPGRID_PORT") ? std::string("41234") : std::string{};
        };
        env.tcp_probe = [](const std::string& host, int port) {
            return host == "127.0.0.1" && (port == 41234 || port == 38471);
        };
        auto info = wh::discover_live_warpgrid(env);
        CHECK(info.online);
        CHECK(info.port == 41234);
        CHECK(info.endpoint == "http://127.0.0.1:41234");
    }
    // 3. Offline fallback defaults to 38471
    {
        wh::DiscoveryEnv env;
        env.get_env   = [](const std::string&) { return std::string{}; };
        env.tcp_probe = [](const std::string&, int) { return false; };
        auto info = wh::discover_live_warpgrid(env);
        CHECK(!info.online);
        CHECK(info.port == 38471);
        CHECK(info.endpoint == "http://127.0.0.1:38471");
    }
}

} // namespace

int main() {
    test_builtin_catalog_integrity();
    test_lookup_model_spec();
    test_compute_optimal_token_budget();
    test_parse_openai_models_json();
    test_auto_discovery_cases();
    test_discover_integrations();
    test_fast_tcp_probe_loopback();
    test_discover_live_warpgrid_dynamic_ports();

    std::cout << "\n========================================\n"
              << "U1 Catalog & Auto-Discovery Tests: "
              << g_passed << " passed, " << g_failed << " failed\n"
              << "========================================\n";
    return g_failed == 0 ? 0 : 1;
}
