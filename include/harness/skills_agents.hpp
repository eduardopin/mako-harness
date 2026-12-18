#pragma once
// Hierarchical Project Instructions (AGENTS.md / CLAUDE.md) and
// Progressive-Disclosure Agent Skills (SKILL.md per agentskills.io spec).
// Pure C++20, zero external dependencies, designed for Zone 1 frozen prefix caching.

#include "platform.hpp"
#include "types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wh {

struct ProjectInstructions {
    std::vector<std::string> source_files;
    std::string              combined_text;
    uint32_t                 est_tokens = 0;
};

struct SkillMeta {
    std::string name;
    std::string description;
    std::string path;
    std::string source;         // e.g. "workspace:.agents", "workspace:.claude", "global:.agents", "global:.gemini"
    uint32_t    summary_tokens = 0;
};

ProjectInstructions load_project_instructions(
    const std::string& workspace_dir,
    const std::string& home_dir = home_directory(),
    size_t max_bytes = 24576);

std::vector<SkillMeta> discover_skills(
    const std::string& workspace_dir,
    const std::string& home_dir = home_directory());

std::string render_skills_index_prompt(const std::vector<SkillMeta>& skills,
                                       size_t max_skills = 32);

std::string load_skill_body(const SkillMeta& skill, size_t max_bytes = 32768);

const SkillMeta* find_skill_by_name(const std::vector<SkillMeta>& skills,
                                    const std::string& name);

struct SkillMatch {
    const SkillMeta* skill = nullptr;
    int              score = 0;
};

// Pure deterministic (<0.5ms, 0 LLM tokens) skill router that matches a user prompt
// against all discovered Claude/Codex/Pi/Gemini/workspace skills by name, quoted triggers,
// and description keywords.
std::vector<SkillMatch> match_skills_for_prompt(const std::vector<SkillMeta>& skills,
                                                const std::string& prompt,
                                                size_t max_matches = 2);

// Builds a bounded Zone-3 auto-loaded skills block for the matched skills (keeping Zone 1 frozen!).
std::string build_auto_loaded_skills_block(const std::vector<SkillMeta>& skills,
                                           const std::string& prompt,
                                           size_t max_skills = 2,
                                           size_t max_bytes_per_skill = 1800,
                                           std::vector<std::string>* out_activated = nullptr);

// Formats a concise breakdown of discovered skills by source ecosystem (Claude, Codex, Pi, Projects, Plugins...).
std::string format_skills_source_summary(const std::vector<SkillMeta>& skills);

} // namespace wh
