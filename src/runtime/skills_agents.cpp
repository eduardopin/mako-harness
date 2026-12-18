#include "harness/skills_agents.hpp"

#include "harness/json.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace wh {

namespace {

uint32_t estimate_tokens_fast(const std::string& s) {
    if (s.empty()) return 0;
    return std::max<uint32_t>(1u, static_cast<uint32_t>((s.size() + 3u) / 4u));
}

std::string strip_utf8_bom(std::string s) {
    if (s.size() >= 3 &&
        static_cast<unsigned char>(s[0]) == 0xEF &&
        static_cast<unsigned char>(s[1]) == 0xBB &&
        static_cast<unsigned char>(s[2]) == 0xBF) {
        s.erase(0, 3);
    }
    return s;
}

std::string normalize_newlines(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\r') {
            if (i + 1 < s.size() && s[i + 1] == '\n') {
                ++i;
            }
            out.push_back('\n');
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string trim_ws(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) {
        --e;
    }
    return s.substr(b, e - b);
}

std::string collapse_ws(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool in_ws = false;
    for (unsigned char c : s) {
        if (std::isspace(c)) {
            if (!out.empty()) in_ws = true;
        } else {
            if (in_ws) {
                out.push_back(' ');
                in_ws = false;
            }
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string ascii_lower(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string unquote_yaml_scalar(const std::string& raw) {
    std::string s = trim_ws(raw);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        std::string out;
        out.reserve(s.size() - 2);
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            if (s[i] == '\\' && i + 2 < s.size()) {
                char nxt = s[i + 1];
                if (nxt == '"' || nxt == '\\' || nxt == '/') {
                    out.push_back(nxt);
                    ++i;
                    continue;
                }
                if (nxt == 'n' || nxt == 't') {
                    out.push_back(' ');
                    ++i;
                    continue;
                }
            }
            out.push_back(s[i]);
        }
        return out;
    }
    if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
        std::string out;
        out.reserve(s.size() - 2);
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            if (s[i] == '\'' && i + 2 < s.size() && s[i + 1] == '\'') {
                out.push_back('\'');
                ++i;
            } else {
                out.push_back(s[i]);
            }
        }
        return out;
    }
    return s;
}

std::string truncate_utf8_safe(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    if (max_bytes == 0) return {};
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return s.substr(0, cut);
}

std::string truncate_with_marker(const std::string& s, size_t max_bytes, const std::string& marker) {
    if (s.size() <= max_bytes) return s;
    if (max_bytes == 0) return {};
    if (max_bytes <= marker.size()) {
        return truncate_utf8_safe(marker, max_bytes);
    }
    size_t keep = max_bytes - marker.size();
    std::string prefix = truncate_utf8_safe(s, keep);
    size_t last_nl = prefix.rfind('\n');
    if (last_nl != std::string::npos && last_nl * 4 >= prefix.size() * 3) {
        prefix.resize(last_nl);
    }
    return prefix + marker;
}

bool read_file_bounded(const std::filesystem::path& p, size_t read_limit, std::string& out, bool& was_truncated) {
    out.clear();
    was_truncated = false;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(p, ec) || ec) {
        return false;
    }
    std::ifstream in(p, std::ios::in | std::ios::binary);
    if (!in.is_open()) return false;

    std::string buf;
    buf.resize(read_limit + 1u);
    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    std::streamsize got = in.gcount();
    if (got <= 0) {
        return true;
    }
    if (static_cast<size_t>(got) > read_limit) {
        was_truncated = true;
        buf.resize(read_limit);
    } else {
        buf.resize(static_cast<size_t>(got));
    }
    out = std::move(buf);
    return true;
}

std::string canonical_key(const std::filesystem::path& p) {
    std::error_code ec;
    auto c = std::filesystem::weakly_canonical(p, ec);
    if (!ec && !c.empty()) {
        return c.generic_string();
    }
    return p.lexically_normal().generic_string();
}

bool parse_skill_frontmatter_only(const std::filesystem::path& skill_md_path,
                                  const std::string& fallback_name,
                                  std::string& out_name,
                                  std::string& out_description) {
    std::ifstream in(skill_md_path, std::ios::in | std::ios::binary);
    if (!in.is_open()) return false;

    out_name.clear();
    out_description.clear();

    std::string line;
    bool first_line = true;
    bool found_open_fence = false;

    for (int i = 0; i < 8 && std::getline(in, line); ++i) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (first_line) {
            line = strip_utf8_bom(std::move(line));
            first_line = false;
        }
        std::string trimmed = trim_ws(line);
        if (trimmed.empty()) continue;
        if (trimmed == "---") {
            found_open_fence = true;
        }
        break;
    }

    if (!found_open_fence) {
        out_name = fallback_name;
        return !out_name.empty();
    }

    constexpr int    kMaxFrontmatterLines = 128;
    constexpr size_t kMaxFrontmatterBytes = 8192;
    size_t bytes_read = 0;

    bool   in_block_desc   = false;
    size_t block_min_indent = 0;
    std::string block_desc_buf;

    for (int line_idx = 0; line_idx < kMaxFrontmatterLines && std::getline(in, line); ++line_idx) {
        bytes_read += line.size() + 1;
        if (bytes_read > kMaxFrontmatterBytes) break;

        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string trimmed = trim_ws(line);

        if (trimmed == "---" || trimmed == "...") {
            break;
        }

        size_t indent = 0;
        while (indent < line.size() && (line[indent] == ' ' || line[indent] == '\t')) {
            ++indent;
        }

        if (in_block_desc) {
            if (trimmed.empty()) {
                if (!block_desc_buf.empty() && block_desc_buf.back() != ' ') {
                    block_desc_buf.push_back(' ');
                }
                continue;
            }
            if (indent > 0 && (block_min_indent == 0 || indent >= block_min_indent)) {
                if (block_min_indent == 0) block_min_indent = indent;
                if (!block_desc_buf.empty() && block_desc_buf.back() != ' ') {
                    block_desc_buf.push_back(' ');
                }
                block_desc_buf += trimmed;
                continue;
            }
            out_description = collapse_ws(block_desc_buf);
            in_block_desc = false;
            block_min_indent = 0;
        }

        if (trimmed.empty() || trimmed[0] == '#') continue;
        if (indent > 0) continue;

        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;

        std::string key = ascii_lower(trim_ws(line.substr(0, colon)));
        std::string val = trim_ws(line.substr(colon + 1));

        if (key == "name") {
            out_name = collapse_ws(unquote_yaml_scalar(val));
        } else if (key == "description") {
            if (val.empty() || val == ">" || val == "|" || val == ">-" || val == "|-" ||
                val == ">+" || val == "|+") {
                in_block_desc = true;
                block_min_indent = 0;
                block_desc_buf.clear();
            } else {
                out_description = collapse_ws(unquote_yaml_scalar(val));
            }
        }
    }

    if (in_block_desc && !block_desc_buf.empty()) {
        out_description = collapse_ws(block_desc_buf);
    }

    if (out_name.empty()) {
        out_name = fallback_name;
    }

    constexpr size_t kMaxSummaryDescChars = 240;
    if (out_description.size() > kMaxSummaryDescChars) {
        out_description = truncate_with_marker(out_description, kMaxSummaryDescChars, "...");
    }

    return !out_name.empty();
}

std::string format_skill_index_line(const SkillMeta& s) {
    std::string line = "- " + s.name;
    if (!s.description.empty()) {
        line += ": " + s.description;
    }
    return line;
}

} // namespace

ProjectInstructions load_project_instructions(
    const std::string& workspace_dir,
    const std::string& home_dir,
    size_t max_bytes) {

    ProjectInstructions result;
    if (max_bytes == 0) return result;

    struct Candidate {
        std::filesystem::path path;
        std::string           label;
    };

    std::vector<Candidate> candidates;
    if (!workspace_dir.empty()) {
        std::filesystem::path ws(workspace_dir);
        candidates.push_back({ws / "AGENTS.md", "AGENTS.md"});
        candidates.push_back({ws / "CLAUDE.md", "CLAUDE.md"});
    }
    if (!home_dir.empty()) {
        std::filesystem::path home(home_dir);
        candidates.push_back({home / ".agents" / "AGENTS.md", "~/.agents/AGENTS.md"});
    }

    std::unordered_set<std::string> seen_paths;
    std::unordered_set<std::string> seen_hashes;

    const std::string trunc_marker = "\n...[truncated]";

    for (const auto& cand : candidates) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(cand.path, ec) || ec) {
            continue;
        }

        const std::string canon = canonical_key(cand.path);
        if (!seen_paths.insert(canon).second) {
            continue;
        }

        std::string raw;
        bool file_truncated = false;
        const size_t read_cap = max_bytes + 4096u;
        if (!read_file_bounded(cand.path, read_cap, raw, file_truncated)) {
            continue;
        }

        raw = normalize_newlines(strip_utf8_bom(std::move(raw)));
        std::string trimmed = trim_ws(raw);
        if (trimmed.empty()) {
            continue;
        }

        const std::string content_hash = Sha256::hash_hex(trimmed);
        if (!seen_hashes.insert(content_hash).second) {
            continue;
        }

        if (result.combined_text.size() >= max_bytes) {
            break;
        }

        std::string section_prefix;
        if (!result.combined_text.empty()) {
            section_prefix += "\n\n";
        }
        section_prefix += "<!-- source: " + cand.label + " -->\n";

        const size_t remaining = max_bytes - result.combined_text.size();
        if (remaining <= section_prefix.size()) {
            break;
        }

        const size_t body_budget = remaining - section_prefix.size();
        std::string body_piece;
        if (trimmed.size() > body_budget || file_truncated) {
            body_piece = truncate_with_marker(trimmed, body_budget, trunc_marker);
        } else {
            body_piece = std::move(trimmed);
        }

        result.combined_text += section_prefix;
        result.combined_text += body_piece;
        result.source_files.push_back(cand.path.generic_string());

        if (result.combined_text.size() >= max_bytes) {
            break;
        }
    }

    if (result.combined_text.size() > max_bytes) {
        result.combined_text = truncate_with_marker(
            result.combined_text, max_bytes, trunc_marker);
    }

    result.est_tokens = estimate_tokens_fast(result.combined_text);
    return result;
}

std::vector<SkillMeta> discover_skills(
    const std::string& workspace_dir,
    const std::string& home_dir) {

    struct SearchRoot {
        std::filesystem::path dir;
        std::string           source;
        bool                  flat_md = false; // true for commands/*.md and workflows/*.md
    };

    std::vector<SearchRoot> roots;
    if (!workspace_dir.empty()) {
        std::filesystem::path ws(workspace_dir);
        roots.push_back({ws / ".mako" / "skills",       "workspace:.mako",    false});
        roots.push_back({ws / ".agents" / "skills",     "workspace:.agents",  false});
        roots.push_back({ws / ".claude" / "skills",     "workspace:.claude",  false});
        roots.push_back({ws / ".claude" / "commands",   "workspace:cmd",      true});
        roots.push_back({ws / ".codex" / "skills",      "workspace:.codex",   false});
        roots.push_back({ws / ".codex" / "commands",    "workspace:codex-cmd",true});
        roots.push_back({ws / ".pi" / "skills",         "workspace:.pi",      false});
        roots.push_back({ws / ".pi" / "agent" / "skills","workspace:.pi",     false});
        roots.push_back({ws / ".gemini" / "skills",     "workspace:.gemini",  false});
        roots.push_back({ws / ".gemini" / "workflows",  "workspace:workflow", true});
        roots.push_back({ws / ".opencode" / "skills",   "workspace:.opencode",false});
    }
    if (!home_dir.empty()) {
        std::filesystem::path home(home_dir);
        roots.push_back({home / ".mako" / "skills",                                     "global:.mako",     false});
        roots.push_back({home / ".agents" / "skills",                                   "global:.agents",   false});
        roots.push_back({home / ".claude" / "skills",                                   "global:claude",    false});
        roots.push_back({home / ".claude" / "commands",                                 "global:claude-cmd",true});
        roots.push_back({home / ".codex" / "skills",                                    "global:codex",     false});
        roots.push_back({home / ".codex" / "skills" / ".system",                        "global:codex",     false});
        roots.push_back({home / ".codex" / "commands",                                  "global:codex-cmd", true});
        roots.push_back({home / ".pi" / "agent" / "skills",                             "global:pi",        false});
        roots.push_back({home / ".pi" / "skills",                                       "global:pi",        false});
        roots.push_back({home / ".pi" / "agent" / "commands",                           "global:pi-cmd",    true});
        roots.push_back({home / "projects" / "skills",                                  "global:projects",  false});
        roots.push_back({home / ".omp" / "skills",                                      "global:omp",       false});
        roots.push_back({home / ".gemini" / "skills",                                   "global:.gemini",   false});
        roots.push_back({home / ".gemini" / "config" / "skills",                        "global:.gemini",   false});
        roots.push_back({home / ".gemini" / "antigravity" / "skills",                   "global:agy",       false});
        roots.push_back({home / ".gemini" / "antigravity-cli" / "skills",               "global:agy",       false});
        roots.push_back({home / ".gemini" / "antigravity-cli" / "builtin" / "skills",   "global:agy",       false});
        roots.push_back({home / ".config" / "opencode" / "skills",                      "global:opencode",  false});
        roots.push_back({home / ".cline" / "skills",                                    "global:cline",     false});
        roots.push_back({home / ".config" / "cline" / "skills",                         "global:cline",     false});

        // Auto-discover skills inside ~/.gemini/config/plugins/*/skills (Antigravity plugins)
        {
            std::error_code pec;
            const auto agy_plugins_dir = home / ".gemini" / "config" / "plugins";
            if (std::filesystem::is_directory(agy_plugins_dir, pec) && !pec) {
                std::vector<std::filesystem::path> pdirs;
                for (const auto& entry : std::filesystem::directory_iterator(
                         agy_plugins_dir, std::filesystem::directory_options::skip_permission_denied, pec)) {
                    if (pec) break;
                    std::error_code sec;
                    if (entry.is_directory(sec) && !sec) pdirs.push_back(entry.path());
                }
                std::sort(pdirs.begin(), pdirs.end());
                for (const auto& pd : pdirs) {
                    const std::string src = "plugin:agy:" + pd.filename().generic_string();
                    roots.push_back({pd / "skills", src, false});
                }
            }
        }

        // Auto-discover skills & commands from installed Claude Code plugins (~/.claude/plugins/installed_plugins.json)
        {
            std::string raw_plugins;
            bool trunc = false;
            const auto plug_json = home / ".claude" / "plugins" / "installed_plugins.json";
            if (read_file_bounded(plug_json, 8u * 1024u * 1024u, raw_plugins, trunc)) {
                Json doc;
                if (Json::try_parse(raw_plugins, doc) && doc.is_object()) {
                    const Json* pobj = doc.has("plugins") && doc.get("plugins").is_object()
                                           ? &doc.get("plugins")
                                           : &doc;
                    std::unordered_set<std::string> seen_install_paths;
                    for (const auto& [pname, val] : pobj->as_obj()) {
                        std::string ipath;
                        if (val.is_array() && !val.as_arr().empty() && val.as_arr()[0].is_object()) {
                            ipath = val.as_arr()[0].get("installPath").as_str();
                        } else if (val.is_object()) {
                            ipath = val.get("installPath").as_str();
                        }
                        if (ipath.empty() || !seen_install_paths.insert(ipath).second) continue;
                        std::filesystem::path pp(ipath);
                        std::string short_p = pname;
                        size_t at = short_p.find('@');
                        if (at != std::string::npos) short_p = short_p.substr(0, at);
                        std::string src = "plugin:" + short_p;
                        roots.push_back({pp / "skills",   src, false});
                        roots.push_back({pp / "commands", src, true});
                    }
                }
            }
        }
    }

    std::unordered_set<std::string> seen_names;
    std::vector<SkillMeta> skills;

    for (const auto& root : roots) {
        std::error_code ec;
        if (!std::filesystem::is_directory(root.dir, ec) || ec) {
            continue;
        }

        if (root.flat_md) {
            std::vector<std::filesystem::path> md_files;
            for (const auto& entry : std::filesystem::directory_iterator(
                     root.dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
                if (ec) break;
                std::error_code st_ec;
                if (entry.is_regular_file(st_ec) && !st_ec && entry.path().extension() == ".md") {
                    std::string stem = entry.path().stem().generic_string();
                    if (stem == "README" || stem == "LICENSE" || stem == "CHANGELOG" ||
                        stem == "CONTRIBUTING" || stem == "SECURITY" || stem == "CONNECTORS") {
                        continue;
                    }
                    md_files.push_back(entry.path());
                }
            }
            std::sort(md_files.begin(), md_files.end(), [](const auto& a, const auto& b) {
                return a.filename().generic_string() < b.filename().generic_string();
            });
            for (const auto& md : md_files) {
                std::string name;
                std::string desc;
                const std::string fallback_name = md.stem().generic_string();
                if (!parse_skill_frontmatter_only(md, fallback_name, name, desc)) {
                    continue;
                }
                if (!seen_names.insert(name).second) {
                    continue;
                }
                SkillMeta meta;
                meta.name        = std::move(name);
                meta.description = desc.empty() ? ("Command / workflow (" + root.source + ")") : std::move(desc);
                meta.path        = md.generic_string();
                meta.source      = root.source;
                meta.summary_tokens = estimate_tokens_fast(format_skill_index_line(meta));
                skills.push_back(std::move(meta));
            }
            continue;
        }

        std::vector<std::filesystem::path> child_dirs;
        for (const auto& entry : std::filesystem::directory_iterator(
                 root.dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
            if (ec) break;
            std::error_code st_ec;
            if (entry.is_directory(st_ec) && !st_ec) {
                child_dirs.push_back(entry.path());
            }
        }
        std::sort(child_dirs.begin(), child_dirs.end(), [](const auto& a, const auto& b) {
            return a.filename().generic_string() < b.filename().generic_string();
        });

        auto try_register_skill_dir = [&](const std::filesystem::path& dir) -> bool {
            std::filesystem::path skill_md = dir / "SKILL.md";
            std::error_code file_ec;
            if (!std::filesystem::is_regular_file(skill_md, file_ec) || file_ec) {
                skill_md = dir / "skill.md";
                file_ec.clear();
                if (!std::filesystem::is_regular_file(skill_md, file_ec) || file_ec) {
                    return false;
                }
            }

            std::string name;
            std::string desc;
            const std::string fallback_name = dir.filename().generic_string();
            if (!parse_skill_frontmatter_only(skill_md, fallback_name, name, desc)) {
                return true;
            }

            if (!seen_names.insert(name).second) {
                return true;
            }

            SkillMeta meta;
            meta.name        = std::move(name);
            meta.description = std::move(desc);
            meta.path        = skill_md.generic_string();
            meta.source      = root.source;
            meta.summary_tokens = estimate_tokens_fast(format_skill_index_line(meta));

            skills.push_back(std::move(meta));
            return true;
        };

        for (const auto& dir : child_dirs) {
            if (try_register_skill_dir(dir)) {
                continue;
            }
            // Support 1-level nested category folders (e.g. ~/.codex/skills/.system/<skill>/SKILL.md)
            const std::string dname = dir.filename().generic_string();
            if (dname == ".git" || dname == "node_modules" || dname == "__pycache__" ||
                dname == "docs" || dname == "scripts" || dname == "tests") {
                continue;
            }
            std::error_code sub_ec;
            std::vector<std::filesystem::path> nested_dirs;
            for (const auto& sub : std::filesystem::directory_iterator(
                     dir, std::filesystem::directory_options::skip_permission_denied, sub_ec)) {
                if (sub_ec) break;
                std::error_code sec;
                if (sub.is_directory(sec) && !sec) nested_dirs.push_back(sub.path());
            }
            std::sort(nested_dirs.begin(), nested_dirs.end(), [](const auto& a, const auto& b) {
                return a.filename().generic_string() < b.filename().generic_string();
            });
            for (const auto& nd : nested_dirs) {
                (void)try_register_skill_dir(nd);
            }
        }
    }

    std::sort(skills.begin(), skills.end(), [](const SkillMeta& a, const SkillMeta& b) {
        return a.name < b.name;
    });

    return skills;
}

std::string render_skills_index_prompt(const std::vector<SkillMeta>& skills,
                                       size_t max_skills) {
    if (skills.empty() || max_skills == 0) {
        return {};
    }

    std::ostringstream oss;
    oss << "## Available Skills & Plugins (" << skills.size()
        << " installed — call `load_skill` tool or `/skill <name>` on demand)\n";

    const size_t limit = std::min(skills.size(), max_skills);
    for (size_t i = 0; i < limit; ++i) {
        oss << format_skill_index_line(skills[i]) << '\n';
    }
    if (skills.size() > max_skills) {
        oss << "... (+" << (skills.size() - max_skills)
            << " more skills — call `load_skill(name=\"<keyword>\")` to search/load any installed skill)\n";
    }
    return oss.str();
}

std::string load_skill_body(const SkillMeta& skill, size_t max_bytes) {
    if (skill.path.empty() || max_bytes == 0) {
        return {};
    }

    std::string raw;
    bool file_truncated = false;
    const size_t read_cap = max_bytes + 8192u;
    if (!read_file_bounded(std::filesystem::path(skill.path), read_cap, raw, file_truncated)) {
        return {};
    }

    raw = normalize_newlines(strip_utf8_bom(std::move(raw)));

    size_t body_start = 0;
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        size_t end = (nl == std::string::npos) ? raw.size() : nl;
        std::string trimmed = trim_ws(raw.substr(pos, end - pos));
        if (trimmed.empty()) {
            pos = (nl == std::string::npos) ? raw.size() : (nl + 1);
            continue;
        }
        if (trimmed == "---") {
            size_t scan = (nl == std::string::npos) ? raw.size() : (nl + 1);
            while (scan < raw.size()) {
                size_t next_nl = raw.find('\n', scan);
                size_t next_end = (next_nl == std::string::npos) ? raw.size() : next_nl;
                std::string close_t = trim_ws(raw.substr(scan, next_end - scan));
                scan = (next_nl == std::string::npos) ? raw.size() : (next_nl + 1);
                if (close_t == "---" || close_t == "...") {
                    body_start = scan;
                    break;
                }
            }
        }
        break;
    }

    while (body_start < raw.size() && (raw[body_start] == '\n' || raw[body_start] == ' ' || raw[body_start] == '\t')) {
        if (raw[body_start] == '\n') {
            ++body_start;
        } else {
            size_t line_end = raw.find('\n', body_start);
            size_t stop = (line_end == std::string::npos) ? raw.size() : line_end;
            bool ws_only = true;
            for (size_t k = body_start; k < stop; ++k) {
                if (!std::isspace(static_cast<unsigned char>(raw[k]))) {
                    ws_only = false;
                    break;
                }
            }
            if (ws_only) {
                body_start = (line_end == std::string::npos) ? raw.size() : (line_end + 1);
            } else {
                break;
            }
        }
    }

    std::string body = raw.substr(body_start);
    while (!body.empty() && std::isspace(static_cast<unsigned char>(body.back()))) {
        body.pop_back();
    }

    const std::string trunc_marker = "\n...[truncated]";
    if (body.size() > max_bytes || file_truncated) {
        return truncate_with_marker(body, max_bytes, trunc_marker);
    }
    return body;
}

const SkillMeta* find_skill_by_name(const std::vector<SkillMeta>& skills,
                                    const std::string& name) {
    for (const auto& s : skills) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

namespace {

// Fold common UTF-8 Latin diacritics (pt-BR/es/fr) + ASCII lowercase so deterministic
// skill matching works seamlessly with or without accents ("cópia" == "copia").
std::string fold_ascii_lower(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80u) {
            out.push_back(static_cast<char>(std::tolower(c)));
            continue;
        }
        if (c == 0xC3u && i + 1 < s.size()) {
            unsigned char n = static_cast<unsigned char>(s[i + 1]);
            char repl = '\0';
            if ((n >= 0x80u && n <= 0x85u) || (n >= 0xA0u && n <= 0xA5u)) repl = 'a';
            else if (n == 0x87u || n == 0xA7u) repl = 'c';
            else if ((n >= 0x88u && n <= 0x8Bu) || (n >= 0xA8u && n <= 0xABu)) repl = 'e';
            else if ((n >= 0x8Cu && n <= 0x8Fu) || (n >= 0xACu && n <= 0xAFu)) repl = 'i';
            else if (n == 0x91u || n == 0xB1u) repl = 'n';
            else if ((n >= 0x92u && n <= 0x96u) || (n >= 0xB2u && n <= 0xB6u)) repl = 'o';
            else if ((n >= 0x99u && n <= 0x9Cu) || (n >= 0xB9u && n <= 0xBCu)) repl = 'u';
            if (repl != '\0') {
                out.push_back(repl);
                ++i;
                continue;
            }
        }
        out.push_back(static_cast<char>(c));
    }
    return out;
}

bool is_skill_stopword(const std::string& w) {
    static const std::unordered_set<std::string> kStop = {
        "para", "como", "com", "sem", "uma", "uns", "umas", "pelo", "pela", "pelos", "pelas",
        "sobre", "mais", "menos", "muito", "pode", "deve", "quando", "antes", "depois", "entre",
        "este", "esta", "esse", "essa", "isso", "aqui", "onde", "tudo", "todo", "toda", "cada",
        "usar", "use", "used", "using", "when", "with", "from", "that", "this", "into", "your",
        "have", "will", "should", "must", "only", "also", "then", "than", "them", "they", "their",
        "what", "where", "which", "while", "about", "after", "before", "make", "need", "needs",
        "work", "file", "files", "code", "task", "tasks", "user", "users", "project", "projects",
        "skill", "skills", "agent", "agents", "tool", "tools", "mode", "run", "running", "create",
        "build", "write", "read", "check", "review", "update", "change", "changes", "help",
        "arquivo", "arquivos", "codigo", "tarefa", "projeto", "projetos", "criar", "fazer",
        "gerar", "gere", "crie", "novo", "nova", "sistema", "melhor", "todos", "todas"
    };
    return kStop.find(w) != kStop.end();
}

std::unordered_set<std::string> tokenize_skill_words(const std::string& folded, size_t min_len) {
    std::unordered_set<std::string> toks;
    std::string cur;
    for (char ch : folded) {
        if (std::isalnum(static_cast<unsigned char>(ch)) || ch == '+' || ch == '#') {
            cur.push_back(ch);
        } else {
            if (cur.size() >= min_len && !is_skill_stopword(cur)) {
                toks.insert(cur);
            }
            cur.clear();
        }
    }
    if (cur.size() >= min_len && !is_skill_stopword(cur)) {
        toks.insert(cur);
    }
    return toks;
}

bool has_whole_phrase(const std::string& haystack, const std::string& needle) {
    if (needle.empty() || haystack.size() < needle.size()) return false;
    size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        const bool left_ok = (pos == 0) || !std::isalnum(static_cast<unsigned char>(haystack[pos - 1]));
        const size_t end = pos + needle.size();
        const bool right_ok = (end == haystack.size()) || !std::isalnum(static_cast<unsigned char>(haystack[end]));
        if (left_ok && right_ok) return true;
        pos += 1;
    }
    return false;
}

int skill_source_priority_bonus(const std::string& src) {
    if (src.rfind("workspace:", 0) == 0) return 10;
    if (src == "global:projects" || src == "global:claude" || src == "global:codex" ||
        src == "global:pi" || src == "global:.agents" || src == "global:agy" ||
        src == "global:.mako" || src == "global:.gemini") {
        return 6;
    }
    return 0;
}

} // namespace

std::vector<SkillMatch> match_skills_for_prompt(const std::vector<SkillMeta>& skills,
                                                const std::string& prompt,
                                                size_t max_matches) {
    if (skills.empty() || prompt.size() < 3u || max_matches == 0) return {};

    const std::string p_fold = fold_ascii_lower(prompt);
    const auto p_words_4 = tokenize_skill_words(p_fold, 4u);
    const auto p_words_3 = tokenize_skill_words(p_fold, 3u);
    if (p_words_3.empty()) return {};

    std::vector<SkillMatch> scored;
    scored.reserve(16u);

    for (const auto& sk : skills) {
        const std::string name_fold = fold_ascii_lower(sk.name);
        const std::string desc_fold = fold_ascii_lower(sk.description);
        int score = 0;

        // 1. Explicit /skill-name or exact skill name mention
        if (!name_fold.empty() &&
            (p_fold.find("/" + name_fold) != std::string::npos ||
             (name_fold.size() >= 4u && has_whole_phrase(p_fold, name_fold)))) {
            score += 120;
        }

        // 2. Quoted trigger phrases inside SKILL.md description (e.g. "jogo", "pull request", "sprites")
        int trigger_hits = 0;
        for (size_t i = 0; i < desc_fold.size(); ++i) {
            if (desc_fold[i] == '"' || desc_fold[i] == '\'') {
                const char q = desc_fold[i];
                const size_t end = desc_fold.find(q, i + 1);
                if (end != std::string::npos && end > i + 1) {
                    const std::string phrase = trim_ws(desc_fold.substr(i + 1, end - (i + 1)));
                    if (phrase.size() >= 3u && phrase.size() <= 40u && !is_skill_stopword(phrase) &&
                        has_whole_phrase(p_fold, phrase)) {
                        score += 28;
                        if (++trigger_hits >= 3) break;
                    }
                    i = end;
                }
            }
        }

        // 3. Name sub-tokens (hyphen/underscore split)
        {
            std::string spaced = name_fold;
            for (char& ch : spaced) {
                if (ch == '-' || ch == '_' || ch == ':') ch = ' ';
            }
            auto name_toks = tokenize_skill_words(spaced, 3u);
            int name_hits = 0;
            for (const auto& nt : name_toks) {
                if (p_words_3.find(nt) != p_words_3.end()) {
                    score += (nt.size() >= 4u) ? 18 : 12;
                    ++name_hits;
                }
            }
            if (name_toks.size() >= 2u && name_hits >= 2) {
                score += 14;
            }
        }

        // 4. Description keyword overlap (len >= 5 to avoid noisy short words)
        {
            auto desc_toks = tokenize_skill_words(desc_fold, 5u);
            int kw_score = 0;
            for (const auto& dt : desc_toks) {
                if (p_words_4.find(dt) != p_words_4.end()) {
                    kw_score += 6;
                    if (kw_score >= 30) break;
                }
            }
            score += kw_score;
        }

        if (score >= 28) {
            score += skill_source_priority_bonus(sk.source);
            scored.push_back({&sk, score});
        }
    }

    std::stable_sort(scored.begin(), scored.end(), [](const SkillMatch& a, const SkillMatch& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.skill->name < b.skill->name;
    });
    if (scored.size() > max_matches) {
        scored.resize(max_matches);
    }
    return scored;
}

std::string build_auto_loaded_skills_block(const std::vector<SkillMeta>& skills,
                                           const std::string& prompt,
                                           size_t max_skills,
                                           size_t max_bytes_per_skill,
                                           std::vector<std::string>* out_activated) {
    auto matches = match_skills_for_prompt(skills, prompt, max_skills);
    if (matches.empty()) return {};

    std::ostringstream oss;
    oss << "[HARNESS2:AUTO_SKILLS]\n"
        << "Skills relevantes carregadas automaticamente do ecossistema (Claude/Codex/Pi/Agy/workspace). "
        << "Siga estas regras e chame load_skill(name=\"...\") se precisar do documento completo:\n";
    for (const auto& m : matches) {
        if (!m.skill) continue;
        std::string body = load_skill_body(*m.skill, max_bytes_per_skill);
        if (body.empty()) body = m.skill->description;
        if (out_activated) {
            out_activated->push_back(m.skill->name + " [" + m.skill->source + "]");
        }
        oss << "\n--- SKILL: " << m.skill->name << " (source=" << m.skill->source << ") ---\n"
            << body << "\n";
    }
    return oss.str();
}

std::string format_skills_source_summary(const std::vector<SkillMeta>& skills) {
    if (skills.empty()) return "0 skills";
    size_t n_ws = 0, n_claude = 0, n_codex = 0, n_pi = 0, n_proj = 0, n_agy = 0, n_plugins = 0, n_other = 0;
    for (const auto& s : skills) {
        if (s.source.rfind("workspace:", 0) == 0) ++n_ws;
        else if (s.source.rfind("global:claude", 0) == 0) ++n_claude;
        else if (s.source.rfind("global:codex", 0) == 0) ++n_codex;
        else if (s.source.rfind("global:pi", 0) == 0) ++n_pi;
        else if (s.source == "global:projects") ++n_proj;
        else if (s.source == "global:agy" || s.source == "global:.gemini" || s.source == "global:.agents") ++n_agy;
        else if (s.source.rfind("plugin:", 0) == 0) ++n_plugins;
        else ++n_other;
    }
    std::ostringstream oss;
    auto add = [&](const char* label, size_t n) {
        if (n == 0) return;
        if (oss.tellp() > 0) oss << " · ";
        oss << label << ": " << n;
    };
    add("workspace", n_ws);
    add("Claude", n_claude);
    add("Codex/GPT", n_codex);
    add("Pi", n_pi);
    add("Projects", n_proj);
    add("Agy/Agents", n_agy);
    add("Plugins", n_plugins);
    add("Outros", n_other);
    return oss.str();
}

} // namespace wh
