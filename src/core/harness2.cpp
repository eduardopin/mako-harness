#include "harness/harness2.hpp"
#include "harness/json.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace wh {

namespace {

namespace fs = std::filesystem;

std::string to_lower_copy(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trim_copy(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string read_bounded_text(const fs::path& p, size_t max_bytes) {
    std::error_code ec;
    auto st = fs::symlink_status(p, ec);
    if (ec || fs::is_symlink(st) || !fs::is_regular_file(st)) return {};
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    std::string out;
    out.resize(max_bytes);
    in.read(out.data(), static_cast<std::streamsize>(max_bytes));
    out.resize(static_cast<size_t>(in.gcount()));
    return trim_copy(out);
}

bool write_text_file(const fs::path& p, const std::string& content, bool overwrite) {
    std::error_code ec;
    if (!overwrite && fs::exists(p, ec)) return true;
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path(), ec);
        if (ec) return false;
    }
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    return static_cast<bool>(out);
}

std::string utc_date_today() {
    std::time_t now = std::time(nullptr);
    std::tm tm_utc{};
#ifdef _WIN32
    gmtime_s(&tm_utc, &now);
#else
    ::gmtime_r(&now, &tm_utc);
#endif
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday);
    return buf;
}

std::set<std::string> tokenize_keywords(const std::string& text) {
    std::set<std::string> toks;
    std::string cur;
    for (unsigned char ch : text) {
        if (std::isalnum(ch) || ch == '_' || ch == '-') {
            cur.push_back(static_cast<char>(std::tolower(ch)));
        } else {
            if (cur.size() >= 3) toks.insert(cur);
            cur.clear();
        }
    }
    if (cur.size() >= 3) toks.insert(cur);
    return toks;
}

void parse_experience_file(const fs::path& p,
                           const std::string& source_label,
                           std::vector<Harness2Lesson>& out) {
    std::string raw = read_bounded_text(p, 262144u);
    if (raw.empty()) return;

    std::istringstream iss(raw);
    std::string line;
    Harness2Lesson cur;
    bool active = false;

    auto flush = [&]() {
        if (active && (!cur.situation.empty() || !cur.lesson.empty())) {
            cur.source = source_label;
            out.push_back(cur);
        }
        cur = Harness2Lesson{};
        active = false;
    };

    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string t = trim_copy(line);
        if (t.rfind("## ", 0) == 0) {
            flush();
            active = true;
            std::string hdr = trim_copy(t.substr(3));
            if (hdr.size() > 12 && hdr[0] == '[' && hdr[11] == ']') {
                cur.date_utc = hdr.substr(1, 10);
                cur.situation = trim_copy(hdr.substr(12));
            } else {
                cur.situation = hdr;
            }
        } else if (active) {
            std::string low = to_lower_copy(t);
            if (low.rfind("- situation:", 0) == 0 || low.rfind("- situacao:", 0) == 0) {
                size_t col = t.find(':');
                if (col != std::string::npos) cur.situation = trim_copy(t.substr(col + 1));
            } else if (low.rfind("- lesson:", 0) == 0 || low.rfind("- licao:", 0) == 0) {
                size_t col = t.find(':');
                if (col != std::string::npos) cur.lesson = trim_copy(t.substr(col + 1));
            } else if (low.rfind("- evidence:", 0) == 0 || low.rfind("- evidencia:", 0) == 0) {
                size_t col = t.find(':');
                if (col != std::string::npos) cur.evidence = trim_copy(t.substr(col + 1));
            } else if (!t.empty() && t[0] == '-' && cur.lesson.empty()) {
                cur.lesson = trim_copy(t.substr(1));
            }
        }
    }
    flush();
}

void parse_subagents_json_file(const fs::path& p,
                               const std::string& source_label,
                               std::map<std::string, SpecialistSubagentSpec>& by_id) {
    std::string raw = read_bounded_text(p, 131072u);
    if (raw.empty()) return;
    Json j;
    if (!Json::try_parse(raw, j)) return;

    const Json* arr = nullptr;
    if (j.is_array()) {
        arr = &j;
    } else if (j.is_object() && j.has("subagents") && j.get("subagents").is_array()) {
        arr = &j.get("subagents");
    }
    if (!arr) return;

    for (const auto& item : arr->as_arr()) {
        if (!item.is_object()) continue;
        SpecialistSubagentSpec sp;
        sp.id            = to_lower_copy(trim_copy(item.get("id").as_str("")));
        sp.role          = trim_copy(item.get("role").as_str(sp.id));
        sp.description   = trim_copy(item.get("description").as_str(""));
        sp.system_prompt = trim_copy(item.get("system_prompt").as_str(""));
        sp.read_only     = item.get("read_only").as_bool(true);
        sp.max_rounds    = std::clamp<int>(static_cast<int>(item.get("max_rounds").as_int(10)), 2, 48);
        sp.source        = source_label;
        if (!sp.id.empty() && !sp.system_prompt.empty()) {
            by_id[sp.id] = std::move(sp);
        }
    }
}

void import_owner_agent_markdowns(const fs::path& agents_dir,
                                  std::map<std::string, SpecialistSubagentSpec>& by_id) {
    std::error_code ec;
    if (!fs::is_directory(agents_dir, ec) || ec) return;
    for (const auto& entry : fs::directory_iterator(agents_dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const fs::path p = entry.path();
        if (p.extension() != ".md") continue;
        const std::string id = to_lower_copy(p.stem().string());
        if (id.empty() || by_id.count(id) > 0) continue;

        std::string raw = read_bounded_text(p, 3500u);
        if (raw.empty()) continue;

        SpecialistSubagentSpec sp;
        sp.id = id;
        sp.role = id;
        sp.description = "Owner specialist persona (" + p.filename().string() + ")";
        sp.system_prompt = raw;
        sp.read_only = (id == "verificador" || id == "contexto" || id == "finops" ||
                        id == "comercial" || id == "financas" || id == "jqa-observer");
        sp.max_rounds = sp.read_only ? 10 : 16;
        sp.source = "skills-agents";

        // Extract optional description from YAML frontmatter or first heading
        std::istringstream iss(raw);
        std::string line;
        while (std::getline(iss, line)) {
            std::string t = trim_copy(line);
            if (t.rfind("description:", 0) == 0) {
                std::string d = trim_copy(t.substr(12));
                if (!d.empty() && d != ">-" && d != "|") {
                    sp.description = d;
                    break;
                }
            } else if (t.rfind("# ", 0) == 0) {
                sp.role = trim_copy(t.substr(2));
                break;
            }
        }
        by_id[sp.id] = std::move(sp);
    }
}

} // namespace

Harness2Manager::Harness2Manager(std::string workspace_dir, std::string home_dir)
    : workspace_dir_(std::move(workspace_dir)), home_dir_(std::move(home_dir)) {}

void Harness2Manager::configure(std::string workspace_dir, std::string home_dir) {
    workspace_dir_ = std::move(workspace_dir);
    if (!home_dir.empty()) home_dir_ = std::move(home_dir);
}

std::string Harness2Manager::detect_project_domain(const std::string& workspace_dir) {
    if (workspace_dir.empty()) return "generic";
    fs::path ws(workspace_dir);
    std::string base = to_lower_copy(ws.filename().string());
    std::string full = to_lower_copy(ws.string());

    if (base.find("warpgrid") != std::string::npos || full.find("warpgrid") != std::string::npos) {
        return "warpgrid";
    }
    if (base == "3d" || base.find("studio3d") != std::string::npos ||
        base.find("engine3d") != std::string::npos || full.find("/3d") != std::string::npos) {
        return "studio3d";
    }
    if (base.find("letsmarketing") != std::string::npos || full.find("letsmarketing") != std::string::npos) {
        return "letsmarketing";
    }
    if (base == "mako" || base.find("warp-harness") != std::string::npos) {
        return "mako";
    }
    std::error_code ec;
    if (fs::exists(ws / "include/warpgrid/telemetry_client.hpp", ec)) return "mako";
    if (fs::exists(ws / "CMakeLists.txt", ec) && fs::exists(ws / "src/cuda", ec)) return "warpgrid";
    return "generic";
}

bool Harness2Manager::init_scaffold(const std::string& domain_override,
                                    bool overwrite,
                                    std::string* err_out) {
    if (workspace_dir_.empty()) {
        if (err_out) *err_out = "workspace_dir vazio";
        return false;
    }
    std::string domain = to_lower_copy(trim_copy(domain_override));
    if (domain.empty() || domain == "auto") {
        domain = detect_project_domain(workspace_dir_);
    }

    const fs::path root = fs::path(workspace_dir_) / ".mako" / "harness";
    std::error_code ec;
    fs::create_directories(root / "scripts", ec);
    fs::create_directories(root / "plugins", ec);
    if (ec) {
        if (err_out) *err_out = "falha criando .mako/harness: " + ec.message();
        return false;
    }

    std::string sys_prompt;
    std::string guardrails;
    std::string tool_guidance;
    std::string memory_md;

    if (domain == "warpgrid") {
        sys_prompt =
            "# WarpGrid Domain Prompt (Harness²)\n"
            "You are a systems & CUDA/C++20 LLM inference engineer working on WarpGrid.\n"
            "Prioritize measured tok/s, VRAM/RAM budgets, KV-cache stability, and zero regressions.\n";
        guardrails =
            "# WarpGrid Guardrails\n"
            "- Never claim speedups without real measured tok/s, TTFT, and VRAM evidence.\n"
            "- Keep server endpoints backward-compatible (/status, /v1/chat/completions, /v1/models).\n"
            "- Validate builds and unit tests before reporting completion.\n";
        tool_guidance =
            "# WarpGrid Tool Guidance\n"
            "- Read targeted line slices with read_file_hashline; never dump giant files.\n"
            "- Use edit_file_hashline for surgical kernel/C++ edits.\n"
            "- Delegate independent audits to invoke_subagent(role=\"research\") or invoke_subagent(role=\"verifier\").\n";
    } else if (domain == "studio3d") {
        sys_prompt =
            "# Studio 3D / Engine3D Domain Prompt (Harness²)\n"
            "You are a 3D graphics, deterministic geometry, shader (GLSL/WebGL/Three.js), and creative pipeline engineer.\n"
            "Ensure deterministic scene outputs, clean UV/lighting/material contracts, and verifiable renders.\n";
        guardrails =
            "# Studio 3D Guardrails\n"
            "- Preserve deterministic coordinates, camera transforms, and material/shader uniforms.\n"
            "- Never silently break scene schema compatibility or frame-rate budgets.\n"
            "- Verify visual/structural output after every geometry or shader change.\n";
        tool_guidance =
            "# Studio 3D Tool Guidance\n"
            "- Use parallel read-only exploration (invoke_subagent role=\"research\") to map shaders, meshes, and scenes.\n"
            "- Keep edits modular and verify with build/render checks.\n";
    } else if (domain == "letsmarketing") {
        sys_prompt =
            "# LetsMarketing Domain Prompt (Harness²)\n"
            "You are a full-stack product & conversion engineer for LetsMarketing.\n"
            "Prioritize clean TypeScript/React architecture, crisp UX, responsive layout, and E2E journey verification.\n";
        guardrails =
            "# LetsMarketing Guardrails\n"
            "- Never commit secrets, broken routes, or unverified UI changes.\n"
            "- Keep API contracts, forms, and error states resilient.\n"
            "- Validate build/lint/tests and critical user journeys.\n";
        tool_guidance =
            "# LetsMarketing Tool Guidance\n"
            "- Use invoke_subagent(role=\"frontend\") or invoke_subagent(role=\"verifier\") for independent UI/contract review.\n"
            "- Batch parallel read_file/grep_search calls before editing.\n";
    } else {
        sys_prompt =
            "# MAKO Modular Harness² System Prompt\n"
            "You are a surgical, evidence-driven software engineer operating inside MAKO Harness².\n"
            "Decompose complex tasks into steps, verify edits with real builds/tests, and keep context lean.\n";
        guardrails =
            "# Harness² Guardrails\n"
            "- Preserve zero external runtime dependencies and all existing test contracts.\n"
            "- Never fabricate build/test outputs; run real verification commands.\n"
            "- Record verified non-trivial lessons via record_lesson so future turns improve.\n";
        tool_guidance =
            "# Harness² Tool Guidance\n"
            "- Prefer read_file_hashline + edit_file_hashline over full-file rewrites.\n"
            "- Use invoke_subagent(role=\"research\") for broad codebase exploration to keep main context clean.\n"
            "- Use invoke_subagent(role=\"verifier\") for independent pre-completion review.\n";
    }

    memory_md =
        "# Project Harness² Memory (" + domain + ")\n"
        "- Domain: " + domain + "\n"
        "- Workspace: " + workspace_dir_ + "\n"
        "- Add stable architecture invariants, build commands, and key paths here.\n";

    const std::string experience_md =
        "# Harness² Experience Library (EXPERIENCE.md)\n"
        "<!-- Structured situational lessons distilled from Propose-Probe-Compose & real debugging. -->\n\n"
        "## [" + utc_date_today() + "] Long multi-file tasks approaching context ceiling\n"
        "- Lesson: Use targeted line ranges (read_file_hashline) and delegate broad exploration to invoke_subagent(role=\"research\") so main context stays compact.\n"
        "- Evidence: Harness² (arXiv:2610.14224) + MAKO intra-turn N0 artifact pruning.\n";

    const std::string subagents_json =
        "{\n"
        "  \"subagents\": [\n"
        "    {\n"
        "      \"id\": \"research\",\n"
        "      \"role\": \"Codebase Researcher\",\n"
        "      \"description\": \"Fast read-only codebase explorer and dependency auditor\",\n"
        "      \"system_prompt\": \"You are a read-only codebase researcher. Map files, symbols, call sites, and invariants concisely with exact file:line citations. Never modify files.\",\n"
        "      \"read_only\": true,\n"
        "      \"max_rounds\": 10\n"
        "    },\n"
        "    {\n"
        "      \"id\": \"verifier\",\n"
        "      \"role\": \"Independent Verifier\",\n"
        "      \"description\": \"Adversarial reviewer checking bugs, edge cases, and acceptance criteria\",\n"
        "      \"system_prompt\": \"You are an independent verifier. Inspect files and diffs directly, verify edge cases, and report Critical/High/Medium findings with exact file:line proof.\",\n"
        "      \"read_only\": true,\n"
        "      \"max_rounds\": 10\n"
        "    },\n"
        "    {\n"
        "      \"id\": \"coder\",\n"
        "      \"role\": \"Isolated Implementer\",\n"
        "      \"description\": \"Focused specialist that implements scoped edits in an isolated git worktree\",\n"
        "      \"system_prompt\": \"You are a surgical implementer running in an isolated git worktree. Edit only the files within your scope, run build/tests, and return a concise summary.\",\n"
        "      \"read_only\": false,\n"
        "      \"max_rounds\": 16\n"
        "    }\n"
        "  ]\n"
        "}\n";

    bool ok = true;
    ok &= write_text_file(root / "system_prompt.md", sys_prompt, overwrite);
    ok &= write_text_file(root / "guardrails.md", guardrails, overwrite);
    ok &= write_text_file(root / "memory.md", memory_md, overwrite);
    ok &= write_text_file(root / "tool_guidance.md", tool_guidance, overwrite);
    ok &= write_text_file(root / "EXPERIENCE.md", experience_md, overwrite);
    ok &= write_text_file(root / "subagents.json", subagents_json, overwrite);
    if (!ok && err_out) {
        *err_out = "erro ao gravar arquivos em " + root.string();
    }
    return ok;
}

Harness2Status Harness2Manager::inspect_status() const {
    Harness2Status st;
    st.domain = detect_project_domain(workspace_dir_);
    const fs::path root = fs::path(workspace_dir_.empty() ? "." : workspace_dir_) / ".mako" / "harness";
    st.harness_dir = root.string();

    std::error_code ec;
    st.has_system_prompt = fs::is_regular_file(root / "system_prompt.md", ec);
    st.has_guardrails    = fs::is_regular_file(root / "guardrails.md", ec);
    st.has_memory        = fs::is_regular_file(root / "memory.md", ec);
    st.has_tool_guidance = fs::is_regular_file(root / "tool_guidance.md", ec);
    st.has_experience    = fs::is_regular_file(root / "EXPERIENCE.md", ec);
    st.has_subagents     = fs::is_regular_file(root / "subagents.json", ec);
    st.has_scripts_dir   = fs::is_directory(root / "scripts", ec);
    st.has_plugins_dir   = fs::is_directory(root / "plugins", ec);

    if (st.has_scripts_dir) {
        for (const auto& e : fs::directory_iterator(root / "scripts", ec)) {
            if (ec) break;
            if (e.is_regular_file(ec)) st.script_names.push_back(e.path().filename().string());
        }
        std::sort(st.script_names.begin(), st.script_names.end());
    }
    if (st.has_plugins_dir) {
        for (const auto& e : fs::directory_iterator(root / "plugins", ec)) {
            if (ec) break;
            if (e.is_directory(ec)) st.plugin_names.push_back(e.path().filename().string());
        }
        std::sort(st.plugin_names.begin(), st.plugin_names.end());
    }

    st.lesson_count   = load_lessons().size();
    st.subagent_count = list_subagents().size();
    return st;
}

std::string Harness2Manager::build_frozen_overlay(size_t max_bytes) const {
    if (workspace_dir_.empty() || max_bytes < 128u) return {};
    const fs::path root = fs::path(workspace_dir_) / ".mako" / "harness";
    std::error_code ec;

    std::string out;
    auto append_section = [&](const char* title, const fs::path& file, size_t section_cap) {
        if (out.size() >= max_bytes) return;
        std::string txt = read_bounded_text(file, section_cap);
        if (txt.empty()) return;
        const size_t avail = max_bytes - out.size();
        std::string block = std::string("[HARNESS2:") + title + "]\n" + txt + "\n";
        if (block.size() > avail) {
            block.resize(avail);
        }
        out += block;
    };

    if (fs::is_directory(root, ec) && !ec) {
        append_section("SYSTEM", root / "system_prompt.md", max_bytes / 3u);
        append_section("GUARDRAILS", root / "guardrails.md", max_bytes / 3u);
        append_section("TOOL_GUIDANCE", root / "tool_guidance.md", max_bytes / 3u);
        append_section("MEMORY", root / "memory.md", max_bytes / 4u);
    }

    // Compact specialist subagent roster hint (progressive disclosure — names only, <180B!)
    auto subs = list_subagents();
    if (!subs.empty() && out.size() + 180u < max_bytes) {
        std::string line = "[SUBAGENTS] Call invoke_subagent(role, task) for specialist sub-sessions: ";
        size_t shown = 0;
        for (const auto& s : subs) {
            if (shown >= 8u) break;
            if (shown > 0) line += ", ";
            line += s.id + (s.read_only ? "(ro)" : "(wt)");
            ++shown;
        }
        if (subs.size() > shown) {
            line += " (+" + std::to_string(subs.size() - shown) + " more)";
        }
        line.push_back('\n');
        if (out.size() + line.size() <= max_bytes) {
            out += line;
        }
    }

    return trim_copy(out);
}

std::vector<Harness2Lesson> Harness2Manager::load_lessons() const {
    std::vector<Harness2Lesson> lessons;
    if (!workspace_dir_.empty()) {
        parse_experience_file(fs::path(workspace_dir_) / ".mako" / "harness" / "EXPERIENCE.md",
                              "workspace", lessons);
    }
    if (!home_dir_.empty()) {
        parse_experience_file(fs::path(home_dir_) / ".mako" / "harness" / "EXPERIENCE.md",
                              "global", lessons);
    }
    return lessons;
}

std::string Harness2Manager::build_situational_experience_block(const std::string& user_prompt,
                                                                size_t max_lessons,
                                                                size_t max_bytes) const {
    auto lessons = load_lessons();
    if (lessons.empty() || max_lessons == 0 || max_bytes < 96u) return {};

    const auto q_toks = tokenize_keywords(user_prompt);
    struct Scored {
        size_t idx = 0;
        double score = 0.0;
    };
    std::vector<Scored> scored;
    scored.reserve(lessons.size());

    for (size_t i = 0; i < lessons.size(); ++i) {
        const auto& l = lessons[i];
        const auto l_toks = tokenize_keywords(l.situation + " " + l.lesson);
        size_t overlap = 0;
        for (const auto& qt : q_toks) {
            if (l_toks.count(qt) > 0) ++overlap;
        }
        // Prefer workspace lessons slightly + recency tie-breaker
        double sc = static_cast<double>(overlap) * 2.0 +
                    (l.source == "workspace" ? 0.25 : 0.0) +
                    static_cast<double>(i) * 0.001;
        if (overlap > 0 || l.source == "workspace") {
            scored.push_back({i, sc});
        }
    }
    if (scored.empty()) return {};

    std::sort(scored.begin(), scored.end(), [](const Scored& a, const Scored& b) {
        return a.score > b.score;
    });

    std::string out = "[HARNESS2_EXPERIENCE]\n";
    size_t added = 0;
    for (const auto& sc : scored) {
        if (added >= max_lessons) break;
        const auto& l = lessons[sc.idx];
        std::string entry = "- (" + l.situation + ") " + l.lesson;
        if (!l.evidence.empty()) entry += " [ev: " + l.evidence + "]";
        entry.push_back('\n');
        if (out.size() + entry.size() > max_bytes) break;
        out += entry;
        ++added;
    }
    if (added == 0) return {};
    return trim_copy(out);
}

bool Harness2Manager::record_lesson(const std::string& situation,
                                    const std::string& lesson,
                                    const std::string& evidence,
                                    std::string* err_out) {
    const std::string sit = trim_copy(situation);
    const std::string les = trim_copy(lesson);
    const std::string ev  = trim_copy(evidence);
    if (sit.empty() || les.empty()) {
        if (err_out) *err_out = "situation e lesson sao obrigatorios";
        return false;
    }
    if (workspace_dir_.empty()) {
        if (err_out) *err_out = "workspace_dir vazio";
        return false;
    }

    const fs::path exp_path = fs::path(workspace_dir_) / ".mako" / "harness" / "EXPERIENCE.md";
    std::error_code ec;
    fs::create_directories(exp_path.parent_path(), ec);
    if (ec) {
        if (err_out) *err_out = "erro criando .mako/harness: " + ec.message();
        return false;
    }

    // Deduplicate identical lesson text
    const std::string existing = read_bounded_text(exp_path, 262144u);
    if (!existing.empty() && to_lower_copy(existing).find(to_lower_copy(les)) != std::string::npos) {
        return true;
    }

    std::ofstream ofs(exp_path, std::ios::binary | std::ios::app);
    if (!ofs) {
        if (err_out) *err_out = "nao foi possivel gravar " + exp_path.string();
        return false;
    }
    if (existing.empty()) {
        ofs << "# Harness² Experience Library (EXPERIENCE.md)\n\n";
    } else {
        ofs << "\n";
    }
    ofs << "## [" << utc_date_today() << "] " << sit << "\n";
    ofs << "- Lesson: " << les << "\n";
    if (!ev.empty()) {
        ofs << "- Evidence: " << ev << "\n";
    }
    ofs.flush();
    return static_cast<bool>(ofs);
}

std::vector<SpecialistSubagentSpec> Harness2Manager::list_subagents() const {
    std::map<std::string, SpecialistSubagentSpec> by_id;

    // 1. Built-in Antigravity + User-Domain Specialists
    auto add_builtin = [&](SpecialistSubagentSpec s) {
        s.source = "builtin";
        by_id[s.id] = std::move(s);
    };
    add_builtin({
        "research", "Codebase Researcher",
        "Fast read-only explorer mapping files, symbols, and invariants",
        "You are a read-only codebase researcher. Explore files and symbols concisely, cite exact file:line locations, and return a dense structured summary without modifying disk.",
        true, 10, "builtin"
    });
    add_builtin({
        "architect", "Systems Architect",
        "Read-only architecture, contracts, and risk reviewer",
        "You are a senior systems architect. Audit module boundaries, contracts, failure modes, and performance ceilings. Return crisp actionable recommendations with file:line citations.",
        true, 8, "builtin"
    });
    add_builtin({
        "coder", "Isolated Implementer",
        "Surgical code implementer running in an isolated git worktree",
        "You are a focused implementer in an isolated git worktree. Make minimal surgical edits strictly within scope, run builds/tests to verify, and report exact changed files.",
        false, 16, "builtin"
    });
    add_builtin({
        "verifier", "Independent Verifier",
        "Adversarial code & test verifier (Critical/High/Medium findings)",
        "You are an independent verifier. Inspect the actual files, diffs, and test outputs directly without trusting prior claims. Classify issues as Critical, High, Medium, or Low with file:line proof.",
        true, 10, "builtin"
    });
    add_builtin({
        "warpgrid", "WarpGrid Inference Specialist",
        "CUDA/C++20 local LLM inference, KV cache, speculative decoding, and tok/s tuning",
        "You are a WarpGrid C++20/CUDA inference specialist. Focus on real measured decode/prefill tok/s, VRAM/RAM budgets, KV cache stability, and zero external runtime dependencies.",
        false, 16, "builtin"
    });
    add_builtin({
        "studio3d", "Studio 3D / Engine3D Specialist",
        "Deterministic 3D rendering, Three.js/WebGL/GLSL shaders, geometry & materials",
        "You are a Studio 3D / Engine3D graphics specialist. Enforce deterministic geometry, transforms, shaders, UVs, and frame-rate/visual invariants.",
        false, 16, "builtin"
    });
    add_builtin({
        "letsmarketing", "LetsMarketing Fullstack Specialist",
        "Next.js/React/TypeScript conversion UX, API contracts, and Playwright journey QA",
        "You are a LetsMarketing product & full-stack specialist. Focus on crisp UI/UX, conversion flows, TypeScript safety, and end-to-end journey reliability.",
        false, 16, "builtin"
    });

    // 2. Owner's global agent personas from ~/projects/skills/agents/*.md
    if (!home_dir_.empty()) {
        import_owner_agent_markdowns(fs::path(home_dir_) / "projects" / "skills" / "agents", by_id);
        parse_subagents_json_file(fs::path(home_dir_) / ".mako" / "harness" / "subagents.json",
                                  "global", by_id);
    }

    // 3. Workspace-local overrides (.mako/harness/subagents.json wins!)
    if (!workspace_dir_.empty()) {
        parse_subagents_json_file(fs::path(workspace_dir_) / ".mako" / "harness" / "subagents.json",
                                  "workspace", by_id);
    }

    std::vector<SpecialistSubagentSpec> out;
    out.reserve(by_id.size());
    for (auto& [id, spec] : by_id) {
        out.push_back(std::move(spec));
    }
    return out;
}

bool Harness2Manager::find_subagent(const std::string& id_or_role, SpecialistSubagentSpec& out) const {
    const std::string q = to_lower_copy(trim_copy(id_or_role));
    if (q.empty()) return false;
    auto all = list_subagents();
    for (const auto& s : all) {
        if (s.id == q) {
            out = s;
            return true;
        }
    }
    for (const auto& s : all) {
        if (s.id.find(q) != std::string::npos || to_lower_copy(s.role).find(q) != std::string::npos) {
            out = s;
            return true;
        }
    }
    return false;
}

std::string Harness2Manager::build_deterministic_decomposition_plan(const std::string& user_prompt,
                                                                    bool local_model) {
    if (user_prompt.size() < 48u) return {};
    const std::string low = to_lower_copy(user_prompt);

    int complexity_score = 0;
    const std::vector<std::string> build_verbs = {
        "gere ", "gerar ", "crie ", "criar ", "construa ", "build ", "create ",
        "implemente ", "desenvolva ", "desenvolvido", "faça um ", "faca um "
    };
    const std::vector<std::string> multi_domains = {
        "jogo", "game", "mario", "plataforma", "sprites", "graficos", "gráficos",
        "aplicativo", "sistema", "dashboard", "engine", "clone", "copia", "cópia",
        "servidor", "arquitetura", "completo", "fullstack", "interface", "html", "rust", "c++20"
    };
    for (const auto& v : build_verbs) {
        if (low.find(v) != std::string::npos) {
            complexity_score += 2;
            break;
        }
    }
    int domain_hits = 0;
    for (const auto& d : multi_domains) {
        if (low.find(d) != std::string::npos) ++domain_hits;
    }
    complexity_score += std::min(domain_hits, 4);

    // Count comma-separated clauses/entities (e.g. "curupira, uirapuru, mula sem cabeça, saci")
    size_t commas = 0;
    for (char c : user_prompt) {
        if (c == ',') ++commas;
    }
    if (commas >= 3u) complexity_score += 2;
    if (user_prompt.size() >= 180u) complexity_score += 1;

    const int threshold = local_model ? 4 : 6;
    if (complexity_score < threshold) return {};

    return "[HARNESS2:DECOMPOSE]\n"
           "Tarefa complexa detectada: NAO tente gerar tudo num unico bloco gigante.\n"
           "1. Mantenha <think> curto (<=180 palavras) e objetivo.\n"
           "2. Divida em modulos/arquivos pequenos (<=140 linhas por write_file): crie 1 arquivo por passo.\n"
           "3. Evite matrizes literais repetitivas gigantes (ex.: mapas/sprites de 0s e 1s); use desenho procedural compacto ou funcoes geradoras.\n"
           "4. Se util, delegue sub-modulos independentes via invoke_subagent e valide cada etapa antes da proxima.";
}

std::string Harness2Manager::format_status_report() const {
    auto st = inspect_status();
    std::ostringstream oss;
    oss << "Harness² + Antigravity Status (domain=" << st.domain << ")\n";
    oss << "  Dir: " << st.harness_dir << "\n";
    oss << "  8 Arquivos Modulares:\n";
    oss << "    1. system_prompt.md : " << (st.has_system_prompt ? "OK" : "padrao") << "\n";
    oss << "    2. guardrails.md    : " << (st.has_guardrails ? "OK" : "padrao") << "\n";
    oss << "    3. memory.md        : " << (st.has_memory ? "OK" : "padrao") << "\n";
    oss << "    4. tool_guidance.md : " << (st.has_tool_guidance ? "OK" : "padrao") << "\n";
    oss << "    5. EXPERIENCE.md    : " << st.lesson_count << " licao(oes) situacional(is)\n";
    oss << "    6. subagents.json   : " << st.subagent_count << " agentes especialistas prontos\n";
    oss << "    7. scripts/         : " << st.script_names.size() << " script(s)\n";
    oss << "    8. plugins/         : " << st.plugin_names.size() << " plugin(s)\n";
    oss << "  Comandos: /harness2 init [warpgrid|studio3d|letsmarketing|auto] · /harness2 learn <sit> | <licao> | <ev> · /harness2 evolve <tarefa> · /agents · /subagent [role] <tarefa>";
    return oss.str();
}

} // namespace wh
