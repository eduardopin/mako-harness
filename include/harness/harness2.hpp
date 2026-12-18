#pragma once
// MAKO Harness v4 — Google Research Harness² (arXiv:2610.14224) + Antigravity Specialist Engine
//
// Pure C++20, zero external dependencies, cross-platform (Linux + Windows).
// Implements:
//   1. 8-file modular workspace harness (.mako/harness/):
//        system_prompt.md, guardrails.md, memory.md, tool_guidance.md,
//        EXPERIENCE.md, subagents.json, scripts/, plugins/
//   2. Situational Experience Library (EXPERIENCE.md) with zero-token deterministic
//      keyword retrieval injected into Zone 3 (keeps Zone 1 KV prefix 100% frozen!).
//   3. Antigravity-style Specialist Subagent Roster (built-ins + .mako/harness/subagents.json
//      + auto-imported owner agent personas from ~/projects/skills/agents/*.md).
//   4. Domain-tailored auto-scaffolding for WarpGrid, Studio 3D, LetsMarketing, and MAKO.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wh {

struct SpecialistSubagentSpec {
    std::string id;            // e.g. "research", "architect", "coder", "verifier", "studio3d"
    std::string role;          // display title e.g. "Codebase Researcher"
    std::string description;   // concise routing hint
    std::string system_prompt; // specialist instructions
    bool        read_only      = true;
    int         max_rounds     = 10;
    std::string source;        // "builtin" | "workspace" | "global" | "skills-agents"
};

struct Harness2Lesson {
    std::string date_utc;
    std::string situation;
    std::string lesson;
    std::string evidence;
    std::string source; // "workspace" | "global"
};

struct Harness2Status {
    std::string              domain;
    std::string              harness_dir;
    bool                     has_system_prompt = false;
    bool                     has_guardrails    = false;
    bool                     has_memory        = false;
    bool                     has_tool_guidance = false;
    bool                     has_experience    = false;
    bool                     has_subagents     = false;
    bool                     has_scripts_dir   = false;
    bool                     has_plugins_dir   = false;
    size_t                   lesson_count      = 0;
    size_t                   subagent_count    = 0;
    std::vector<std::string> script_names;
    std::vector<std::string> plugin_names;
};

class Harness2Manager {
public:
    Harness2Manager() = default;
    explicit Harness2Manager(std::string workspace_dir, std::string home_dir = "");

    void configure(std::string workspace_dir, std::string home_dir = "");

    static std::string detect_project_domain(const std::string& workspace_dir);

    // Non-destructively scaffolds all 8 Harness² components under <workspace>/.mako/harness/
    bool init_scaffold(const std::string& domain_override = "auto",
                       bool overwrite = false,
                       std::string* err_out = nullptr);

    Harness2Status inspect_status() const;

    // Context-budgeted Zone 1 overlay (system_prompt + guardrails + tool_guidance + memory + scripts/agents index).
    std::string build_frozen_overlay(size_t max_bytes = 1800u) const;

    // Zero-token deterministic retrieval of top-K situational lessons from EXPERIENCE.md for Zone 3 dynamic tail.
    std::string build_situational_experience_block(const std::string& user_prompt,
                                                   size_t max_lessons = 3u,
                                                   size_t max_bytes = 1000u) const;

    // Pure deterministic (0-token, <0.1ms) Harness² task decomposer for complex build/game/multi-file prompts.
    // Returns a compact Zone-3 directive forcing small modular steps (keeping Zone-1 KV prefix 100% frozen
    // to minimize TTFT and prevent local-model thinking/generation repetition loops).
    static std::string build_deterministic_decomposition_plan(const std::string& user_prompt,
                                                              bool local_model = true);

    // Parses workspace + global EXPERIENCE.md lessons.
    std::vector<Harness2Lesson> load_lessons() const;

    // Appends a structured lesson to <workspace>/.mako/harness/EXPERIENCE.md (deduplicated).
    bool record_lesson(const std::string& situation,
                       const std::string& lesson,
                       const std::string& evidence = "",
                       std::string* err_out = nullptr);

    // Loads full specialist subagent roster (built-ins + workspace + global + ~/projects/skills/agents/*.md).
    std::vector<SpecialistSubagentSpec> list_subagents() const;

    // Finds a specialist subagent by exact id or case-insensitive prefix/substring.
    bool find_subagent(const std::string& id_or_role, SpecialistSubagentSpec& out) const;

    // Renders human-readable status summary for `/harness2 status`.
    std::string format_status_report() const;

private:
    std::string workspace_dir_;
    std::string home_dir_;
};

} // namespace wh
