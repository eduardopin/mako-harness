#pragma once
// Built-in LLM/SLM Model Catalog, Smart Matcher, Token Budget Optimizer & /v1/models Parser.
// Pure C++20, zero external dependencies, zero UI/TTY dependencies.

#include "types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace wh {

struct ModelSpec {
    std::string id;
    std::string family;
    std::string provider_hint;
    uint32_t    context_window        = 131072;
    uint32_t    effective_sweet_spot  = 65536;
    bool        supports_prompt_cache = true;
    bool        supports_tools        = true;
    bool        supports_thinking     = false;
    float       cache_read_multiplier = 0.1f;
    float       compact_trigger_pct   = 75.0f;
    std::vector<std::string> supported_commands;
};

struct TokenBudgetPlan {
    uint32_t    hard_ctx                   = 131072;
    uint32_t    effective_ctx              = 65536;
    uint32_t    prune_threshold            = 1500;
    float       auto_handoff_pct           = 75.0f;
    uint32_t    target_post_compact_tokens = 12000;
    std::string rationale;
};

const std::vector<ModelSpec>& builtin_model_catalog();
ModelSpec lookup_model_spec(const std::string& model_name);
TokenBudgetPlan compute_optimal_token_budget(const std::string& model_name,
                                             uint32_t user_hard_override = 0,
                                             uint32_t user_eff_override = 0);
std::vector<ModelSpec> parse_openai_models_json(const std::string& json_body,
                                                const std::string& provider_hint = "openrouter");

} // namespace wh
