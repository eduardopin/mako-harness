// Comprehensive unit & integration tests for Workstream R2:
// - Hierarchical Project Instructions (AGENTS.md / CLAUDE.md)
// - Progressive-Disclosure Agent Skills (SKILL.md per agentskills.io spec)
// - Context Mode Smart Output Compressor (LeanREA evidence-first)
// - Ultra-Compact Semantic Repo Map (Repomix + Serena inspired, multi-language)

#include "harness/context_mode.hpp"
#include "harness/skills_agents.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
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

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const std::string& tag) {
        auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("wh_r2_" + tag + "_" + std::to_string(now));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_text_file(const std::filesystem::path& p, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::out | std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

// ============================================================================
// 1. Hierarchical Project Instructions Tests
// ============================================================================

void test_project_instructions_hierarchy_and_dedup() {
    std::cout << "[TEST] Project instructions loading, hierarchy & deduplication...\n";

    TempDir root("proj_instr");
    const auto ws   = root.path / "workspace";
    const auto home = root.path / "home";

    write_text_file(ws / "AGENTS.md", "# Repo Rules\nAlways run unit tests before merge.\n");
    write_text_file(ws / "CLAUDE.md", "# Claude Notes\nPrefer pure C++20 with zero external deps.\n");
    write_text_file(home / ".agents" / "AGENTS.md", "# Global Rules\nNever push to main directly.\n");

    auto pi = wh::load_project_instructions(ws.string(), home.string(), 24576);
    CHECK(pi.source_files.size() == 3);
    CHECK(pi.combined_text.find("Always run unit tests before merge.") != std::string::npos);
    CHECK(pi.combined_text.find("Prefer pure C++20 with zero external deps.") != std::string::npos);
    CHECK(pi.combined_text.find("Never push to main directly.") != std::string::npos);
    CHECK(pi.est_tokens > 0);
    CHECK(pi.combined_text.size() <= 24576);

    // Deterministic output for Zone 1 frozen prefix cache hit
    auto pi2 = wh::load_project_instructions(ws.string(), home.string(), 24576);
    CHECK(pi.combined_text == pi2.combined_text);
    CHECK(pi.source_files == pi2.source_files);

    // Identical content deduplication: CLAUDE.md has same content as AGENTS.md (with CRLF)
    TempDir root_dup("proj_dup");
    const auto ws_dup   = root_dup.path / "ws";
    const auto home_dup = root_dup.path / "home";
    write_text_file(ws_dup / "AGENTS.md", "Shared project policy line 1.\nLine 2.\n");
    write_text_file(ws_dup / "CLAUDE.md", "Shared project policy line 1.\r\nLine 2.\r\n");
    write_text_file(home_dup / ".agents" / "AGENTS.md", "Shared project policy line 1.\nLine 2.\n");

    auto pi_dup = wh::load_project_instructions(ws_dup.string(), home_dup.string(), 24576);
    CHECK(pi_dup.source_files.size() == 1);
    CHECK(pi_dup.combined_text.find("Shared project policy line 1.") != std::string::npos);

    // Symlink deduplication
    TempDir root_sym("proj_sym");
    const auto ws_sym = root_sym.path / "ws";
    write_text_file(ws_sym / "AGENTS.md", "Canonical rules via symlink.\n");
    std::error_code ec;
    std::filesystem::create_symlink(ws_sym / "AGENTS.md", ws_sym / "CLAUDE.md", ec);
    if (!ec) {
        auto pi_sym = wh::load_project_instructions(ws_sym.string(), "", 24576);
        CHECK(pi_sym.source_files.size() == 1);
    }
}

void test_project_instructions_size_cap_and_missing() {
    std::cout << "[TEST] Project instructions size bounding & missing directory safety...\n";

    TempDir root("proj_cap");
    const auto ws = root.path / "ws";

    std::string huge_agents;
    for (int i = 0; i < 400; ++i) {
        huge_agents += "Rule " + std::to_string(i) + ": keep Zone 1 prefix strictly deterministic and bounded.\n";
    }
    write_text_file(ws / "AGENTS.md", huge_agents);
    write_text_file(ws / "CLAUDE.md", "Secondary claude notes that should not exceed cap.\n");

    auto bounded = wh::load_project_instructions(ws.string(), "", 512);
    CHECK(bounded.combined_text.size() <= 512);
    CHECK(!bounded.combined_text.empty());
    CHECK(bounded.combined_text.find("[truncated]") != std::string::npos);
    CHECK(bounded.est_tokens <= 128);

    // Zero byte cap
    auto zero_cap = wh::load_project_instructions(ws.string(), "", 0);
    CHECK(zero_cap.combined_text.empty());
    CHECK(zero_cap.source_files.empty());
    CHECK(zero_cap.est_tokens == 0);

    // Non-existent directories
    auto missing = wh::load_project_instructions(
        (root.path / "does_not_exist").string(),
        (root.path / "also_missing").string());
    CHECK(missing.combined_text.empty());
    CHECK(missing.source_files.empty());
    CHECK(missing.est_tokens == 0);
}

// ============================================================================
// 2. Progressive-Disclosure Skills Tests (SKILL.md)
// ============================================================================

void test_skills_progressive_disclosure_and_precedence() {
    std::cout << "[TEST] Progressive-disclosure skills discovery, override precedence & on-demand body...\n";

    TempDir root("skills");
    const auto ws   = root.path / "workspace";
    const auto home = root.path / "home";

    const std::string secret_sentinel = "SECRET_FULL_BODY_MUST_NEVER_LOAD_IN_DISCOVERY_987654";
    std::string giant_body = "# Deep Implementation Guide\n" + secret_sentinel + "\n";
    for (int i = 0; i < 300; ++i) {
        giant_body += "Detailed step " + std::to_string(i) + ": do thorough verification of invariants.\n";
    }

    // Workspace .agents skill (overrides global skill of same name "code-review")
    write_text_file(
        ws / ".agents" / "skills" / "code-review" / "SKILL.md",
        "---\n"
        "name: code-review\n"
        "description: \"Workspace custom reviewer: checks C++20 safety and cache locality.\"\n"
        "---\n\n" + giant_body);

    // Workspace .claude skill with YAML folded multiline description
    write_text_file(
        ws / ".claude" / "skills" / "perf-tune" / "SKILL.md",
        "---\n"
        "name: perf-tune\n"
        "description: >\n"
        "  Profile decode throughput and eliminate\n"
        "  hot-loop heap allocations.\n"
        "---\n\n"
        "# Perf Tune Body\nRun perf stat and inspect flamegraphs.\n");

    // Global .agents skill with same name "code-review" (MUST be overridden by workspace)
    write_text_file(
        home / ".agents" / "skills" / "code-review" / "SKILL.md",
        "---\n"
        "name: code-review\n"
        "description: Global generic code reviewer.\n"
        "---\n\n"
        "# Global Body\nGeneric checklist.\n");

    // Global .agents unique skill
    write_text_file(
        home / ".agents" / "skills" / "git-hygiene" / "SKILL.md",
        "---\n"
        "name: git-hygiene\n"
        "description: Keep commits atomic and verify clean worktree.\n"
        "---\n\n"
        "# Git Hygiene\nRun git status before committing.\n");

    // Global .gemini skill (also tests missing name: -> fallback to directory name)
    write_text_file(
        home / ".gemini" / "config" / "skills" / "gemini-vision" / "SKILL.md",
        "---\n"
        "description: Analyze diagrams, screenshots, and PDFs.\n"
        "---\n\n"
        "# Vision Workflow\nAttach images cleanly.\n");

    // Skill without frontmatter -> fallback to dir name, NEVER leaks body
    write_text_file(
        home / ".agents" / "skills" / "plain-skill" / "SKILL.md",
        "# Plain Skill\n" + secret_sentinel + "\n");

    auto skills = wh::discover_skills(ws.string(), home.string());
    CHECK(skills.size() == 5);

    const wh::SkillMeta* cr = wh::find_skill_by_name(skills, "code-review");
    CHECK(cr != nullptr);
    if (cr != nullptr) {
        CHECK(cr->source == "workspace:.agents");
        CHECK(cr->description.find("Workspace custom reviewer") != std::string::npos);
        CHECK(cr->description.find("Global generic") == std::string::npos);
        CHECK(cr->description.find(secret_sentinel) == std::string::npos);
        // Progressive disclosure: tiny token footprint instead of thousands of tokens!
        CHECK(cr->summary_tokens > 0 && cr->summary_tokens <= 45);
    }

    const wh::SkillMeta* pt = wh::find_skill_by_name(skills, "perf-tune");
    CHECK(pt != nullptr);
    if (pt != nullptr) {
        CHECK(pt->source == "workspace:.claude");
        CHECK(pt->description.find("Profile decode throughput") != std::string::npos);
        CHECK(pt->description.find("hot-loop heap allocations") != std::string::npos);
    }

    const wh::SkillMeta* gv = wh::find_skill_by_name(skills, "gemini-vision");
    CHECK(gv != nullptr);
    if (gv != nullptr) {
        CHECK(gv->source == "global:.gemini");
        CHECK(gv->description.find("Analyze diagrams") != std::string::npos);
    }

    const wh::SkillMeta* plain = wh::find_skill_by_name(skills, "plain-skill");
    CHECK(plain != nullptr);
    if (plain != nullptr) {
        CHECK(plain->description.find(secret_sentinel) == std::string::npos);
    }

    // Render compact Zone 1 skills index prompt
    std::string idx_prompt = wh::render_skills_index_prompt(skills, 32);
    CHECK(idx_prompt.find("code-review") != std::string::npos);
    CHECK(idx_prompt.find("perf-tune") != std::string::npos);
    CHECK(idx_prompt.find("git-hygiene") != std::string::npos);
    CHECK(idx_prompt.find("gemini-vision") != std::string::npos);
    CHECK(idx_prompt.find(secret_sentinel) == std::string::npos); // NEVER leaks body into Zone 1!

    // Max skills cap in render_skills_index_prompt
    std::string capped_prompt = wh::render_skills_index_prompt(skills, 2);
    CHECK(capped_prompt.find("+3 more skills") != std::string::npos);

    // On-demand body loader strips frontmatter and returns full markdown body
    if (cr != nullptr) {
        std::string body = wh::load_skill_body(*cr, 32768);
        CHECK(body.find("# Deep Implementation Guide") != std::string::npos);
        CHECK(body.find(secret_sentinel) != std::string::npos);
        CHECK(body.find("name: code-review") == std::string::npos); // frontmatter stripped

        // Bounded body load
        std::string small_body = wh::load_skill_body(*cr, 256);
        CHECK(small_body.size() <= 256);
        CHECK(small_body.find("[truncated]") != std::string::npos);
    }
}

// ============================================================================
// 3. Context Mode: Smart Output Compressor Tests
// ============================================================================

void test_compress_ansi_spinner_and_dedup() {
    std::cout << "[TEST] Smart output compressor: ANSI strip, \\r spinner collapse & duplicate dedup...\n";

    std::string raw;
    raw += "\x1b[1;32m[INFO]\x1b[0m Starting build...\r\n";
    raw += "Downloading 10%\rDownloading 45%\rDownloading 100% done!\r\n";
    raw += "\x1b]0;Build Window Title\x07Step 2: compiling\n";
    for (int i = 0; i < 8; ++i) {
        raw += "Checking dependency cache...\n";
    }
    for (int i = 1; i <= 6; ++i) {
        raw += "Progress: " + std::to_string(i * 10) + "% (" + std::to_string(i * 100) + "/600)\n";
    }
    raw += "\x1b[31merror:\x1b[0m undeclared identifier 'foo' at line 10\n";
    raw += "\x1b[31merror:\x1b[0m undeclared identifier 'foo' at line 25\n";

    auto c = wh::compress_tool_output(raw, 3600, 25, 35);
    CHECK(c.text.find("\x1b[") == std::string::npos);
    CHECK(c.text.find("\x1b]") == std::string::npos);
    CHECK(c.text.find("Downloading 10%") == std::string::npos);
    CHECK(c.text.find("Downloading 45%") == std::string::npos);
    CHECK(c.text.find("Downloading 100% done!") != std::string::npos);
    CHECK(c.text.find("[INFO] Starting build...") != std::string::npos);
    CHECK(c.text.find("... (repeated 8x)") != std::string::npos);
    CHECK(c.text.find("... (repeated 6x)") != std::string::npos);
    // Distinct high-signal error lines MUST NOT be near-deduped into one!
    CHECK(c.text.find("at line 10") != std::string::npos);
    CHECK(c.text.find("at line 25") != std::string::npos);
    CHECK(c.raw_bytes == raw.size());
    CHECK(c.out_bytes == c.text.size());
    CHECK(c.savings_pct > 0.0f);
}

void test_compress_2000_line_build_log_preserves_buried_errors() {
    std::cout << "[TEST] Smart output compressor: 2,000-line log >= 75% savings & buried error/FAIL preservation...\n";

    std::ostringstream oss;
    oss << "=== BUILD START: target=warp-harness ===\n";
    for (int i = 1; i <= 2000; ++i) {
        if (i == 612) {
            oss << "\x1b[31msrc/engine.cpp:412:15: error: no matching function for call to 'dispatch_slot'\x1b[0m\n";
        } else if (i == 987) {
            oss << "[FAIL] test_kv_prefix_alignment expected 64 got 32\n";
        } else if (i == 1340) {
            oss << "Traceback (most recent call last): assertion failed in verifier\n";
        } else if (i == 1455) {
            oss << "warning: unused variable 'legacy_offset' [-Wunused-variable]\n";
        } else {
            oss << "[" << i << "/2000] Building CXX object obj/module_" << i << ".cpp.o with flags -O3 -std=c++20\n";
        }
    }
    oss << "=== BUILD SUMMARY: 1 FAILED, 1999 ok ===\n";

    const std::string raw = oss.str();
    auto c = wh::compress_tool_output(raw, 3600, 25, 35);

    CHECK(c.raw_lines >= 2000);
    CHECK(c.out_bytes <= 3600);
    CHECK(c.savings_pct >= 75.0f);
    CHECK(c.omitted_lines > 1500);
    CHECK(c.text.find("BUILD START") != std::string::npos);
    CHECK(c.text.find("BUILD SUMMARY") != std::string::npos);
    CHECK(c.text.find("error: no matching function for call to 'dispatch_slot'") != std::string::npos);
    CHECK(c.text.find("[FAIL] test_kv_prefix_alignment expected 64 got 32") != std::string::npos);
    CHECK(c.text.find("Traceback (most recent call last): assertion failed") != std::string::npos);
    CHECK(c.text.find("warning: unused variable 'legacy_offset'") != std::string::npos);
    CHECK(c.text.find("... [omitted ") != std::string::npos);
    CHECK(c.text.find("% tokens] ...") != std::string::npos);
    CHECK(c.text.find("\x1b[") == std::string::npos);

    // Stress test: 50,000-line log with a buried panic + Exception
    std::ostringstream huge;
    for (int i = 0; i < 50000; ++i) {
        if (i == 24500) {
            huge << "thread 'worker-3' panicked at src/sched.rs:88: panic: index out of bounds\n";
        } else if (i == 37100) {
            huge << "RuntimeException: invalid KV cache state\n";
        } else {
            huge << "trace event seq=" << i << " slot=0 ok\n";
        }
    }
    auto c50k = wh::compress_tool_output(huge.str(), 3600, 20, 25);
    CHECK(c50k.out_bytes <= 3600);
    CHECK(c50k.savings_pct >= 95.0f);
    CHECK(c50k.text.find("panic: index out of bounds") != std::string::npos);
    CHECK(c50k.text.find("RuntimeException: invalid KV cache state") != std::string::npos);
}

// ============================================================================
// 4. Ultra-Compact Semantic Repo Map Tests
// ============================================================================

void test_repo_map_multilanguage_workspace() {
    std::cout << "[TEST] Semantic repo map: C++, TypeScript, Python, Rust, Go & ignore rules...\n";

    TempDir root("repomap");
    const auto ws = root.path;

    // C++ header
    write_text_file(ws / "include" / "engine.hpp",
        "#pragma once\n"
        "namespace demo {\n"
        "enum class EngineMode { Fast, Safe };\n"
        "struct EngineConfig {\n"
        "    int threads = 4;\n"
        "};\n"
        "class WarpEngine {\n"
        "public:\n"
        "    void start() { int x = 1; (void)x; }\n"
        "};\n"
        "inline int compute_budget(int total, int used) {\n"
        "    if (used > total) return 0;\n"
        "    return total - used;\n"
        "}\n"
        "} // namespace demo\n");

    // TypeScript file
    write_text_file(ws / "web" / "client.ts",
        "// Client API\n"
        "export interface SessionState {\n"
        "  id: string;\n"
        "}\n"
        "export type ZoneName = 'green' | 'yellow' | 'red';\n"
        "export class StreamClient {\n"
        "  connect() {}\n"
        "}\n"
        "export async function fetchStatus(url: string): Promise<SessionState> {\n"
        "  return { id: url };\n"
        "}\n");

    // Python file
    write_text_file(ws / "scripts" / "eval.py",
        "\"\"\"\n"
        "def fake_inside_docstring():\n"
        "    pass\n"
        "\"\"\"\n"
        "class BenchmarkRunner:\n"
        "    def run_suite(self, path: str) -> dict:\n"
        "        return {}\n"
        "\n"
        "def aggregate_scores(items):\n"
        "    return sum(items)\n");

    // Rust file
    write_text_file(ws / "crates" / "core" / "lib.rs",
        "pub struct SlotAllocator { cap: usize }\n"
        "pub enum CachePolicy { Lru, PrefixRadix }\n"
        "pub trait PrefixStore { fn hit(&self) -> bool; }\n"
        "pub fn allocate_slot(n: usize) -> usize { n }\n");

    // Go file
    write_text_file(ws / "cmd" / "server" / "main.go",
        "package main\n"
        "type ServerConfig struct {\n"
        "    Port int\n"
        "}\n"
        "func StartServer(cfg ServerConfig) error {\n"
        "    return nil\n"
        "}\n");

    // Ignored directories & binary file (MUST NOT be scanned)
    write_text_file(ws / ".git" / "ignored.cpp", "void should_not_appear_git() {}\n");
    write_text_file(ws / ".harness" / "ignored.py", "def should_not_appear_harness(): pass\n");
    write_text_file(ws / "node_modules" / "pkg" / "index.ts", "export function should_not_appear_nm() {}\n");
    write_text_file(ws / "build" / "gen.hpp", "struct ShouldNotAppearBuild {};\n");
    write_text_file(ws / "target" / "debug" / "gen.rs", "pub fn should_not_appear_target() {}\n");
    write_text_file(ws / "dist" / "bundle.js", "export function should_not_appear_dist() {}\n");
    write_text_file(ws / "include" / "binary.cpp", std::string("ELF\0\0\0void fake_binary() {}\n", 28));

    auto map = wh::build_compact_repo_map(ws.string(), 80, 6000);
    CHECK(map.files_scanned == 5);
    CHECK(map.symbols_extracted >= 14);
    CHECK(map.text.size() <= 6000);
    CHECK(map.est_tokens > 0 && map.est_tokens <= 1500);

    // C++ symbols
    CHECK(map.text.find("namespace demo") != std::string::npos);
    CHECK(map.text.find("enum class EngineMode") != std::string::npos);
    CHECK(map.text.find("struct EngineConfig") != std::string::npos);
    CHECK(map.text.find("class WarpEngine") != std::string::npos);
    CHECK(map.text.find("compute_budget") != std::string::npos);

    // TS symbols
    CHECK(map.text.find("export interface SessionState") != std::string::npos);
    CHECK(map.text.find("export type ZoneName") != std::string::npos);
    CHECK(map.text.find("export class StreamClient") != std::string::npos);
    CHECK(map.text.find("export async function fetchStatus") != std::string::npos);

    // Python symbols (and docstring skipped)
    CHECK(map.text.find("class BenchmarkRunner") != std::string::npos);
    CHECK(map.text.find("def run_suite") != std::string::npos);
    CHECK(map.text.find("def aggregate_scores") != std::string::npos);
    CHECK(map.text.find("fake_inside_docstring") == std::string::npos);

    // Rust symbols
    CHECK(map.text.find("pub struct SlotAllocator") != std::string::npos);
    CHECK(map.text.find("pub enum CachePolicy") != std::string::npos);
    CHECK(map.text.find("pub trait PrefixStore") != std::string::npos);
    CHECK(map.text.find("pub fn allocate_slot") != std::string::npos);

    // Go symbols
    CHECK(map.text.find("type ServerConfig struct") != std::string::npos);
    CHECK(map.text.find("func StartServer") != std::string::npos);

    // Ignored dirs & binary skipped
    CHECK(map.text.find("should_not_appear_git") == std::string::npos);
    CHECK(map.text.find("should_not_appear_harness") == std::string::npos);
    CHECK(map.text.find("should_not_appear_nm") == std::string::npos);
    CHECK(map.text.find("ShouldNotAppearBuild") == std::string::npos);
    CHECK(map.text.find("should_not_appear_target") == std::string::npos);
    CHECK(map.text.find("should_not_appear_dist") == std::string::npos);
    CHECK(map.text.find("fake_binary") == std::string::npos);
}

void test_repo_map_on_warp_harness_self() {
    std::cout << "[TEST] Semantic repo map on this repository's headers...\n";

    // Limit the scan to source files so out-of-tree CMake metadata cannot consume the budget.
    const auto root = std::filesystem::absolute(__FILE__).parent_path().parent_path() / "include";
    auto map = wh::build_compact_repo_map(root.string(), 80, 6000);
    CHECK(map.files_scanned >= 15);
    CHECK(map.symbols_extracted >= 80);
    CHECK(map.text.size() <= 6000);
    CHECK(map.est_tokens > 0 && map.est_tokens <= 1500);
    CHECK(map.text.find("harness/") != std::string::npos);
    CHECK(map.text.find("namespace wh") != std::string::npos);
    CHECK(map.text.find(".git/") == std::string::npos);

    // Also test a very tight token cap (max_chars = 1200 -> <= 300 tokens)
    auto tight = wh::build_compact_repo_map(root.string(), 80, 1200);
    CHECK(tight.text.size() <= 1200);
    CHECK(tight.est_tokens <= 300);
    CHECK(!tight.text.empty());
}

} // namespace

int main() {
    test_project_instructions_hierarchy_and_dedup();
    test_project_instructions_size_cap_and_missing();
    test_skills_progressive_disclosure_and_precedence();
    test_compress_ansi_spinner_and_dedup();
    test_compress_2000_line_build_log_preserves_buried_errors();
    test_repo_map_multilanguage_workspace();
    test_repo_map_on_warp_harness_self();

    std::cout << "\n=== R2 Skills & Context-Mode Test Summary ===\n"
              << "Passed: " << g_passed << ", Failed: " << g_failed << "\n";
    return (g_failed == 0) ? 0 : 1;
}
