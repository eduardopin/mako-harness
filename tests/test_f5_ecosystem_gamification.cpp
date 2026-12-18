// MAKO Harness v4 — Phase 5A/5B Test Suite:
//   1. Progressive SKILL.md Indexer (<= 2% ctx cap, frontmatter-only boot, lazy body load, lstat symlink rejection)
//   2. Deferred MCP Tool Search Indexer (.mako/mcp.json, .claude/settings.json, .codex/config.toml) + credential redaction
//   3. Safe hooks.json Importer (trusted_hash_verified == false by default -> TrustedHookStore SHA-256 pinning)
//   4. Layered config export / import with guaranteed secret sanitization (0 secret leaks)
//   5. Optional Efficiency-Only Gamification Engine (A+..F, anti-gaming property test, 250 ms one-shot pulse, Off/Minimal/Full)

#include "ecosystem/gamification.hpp"
#include "ecosystem/importer.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check_impl(bool cond, const char* expr, const char* file, int line) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::cerr << "[FAIL] " << file << ":" << line << " CHECK(" << expr << ")\n";
    }
}

#define CHECK(expr) check_impl(static_cast<bool>(expr), #expr, __FILE__, __LINE__)

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag) {
        path = std::filesystem::temp_directory_path() /
               ("mako_f5ab_test_" + tag + "_" + std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_text(const std::filesystem::path& p, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::out | std::ios::binary | std::ios::trunc);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
}

// ============================================================================
// 1. Progressive SKILL.md Indexer Tests
// ============================================================================

void test_progressive_skill_indexer() {
    TempDir ws("skills_ws");
    TempDir outside("skills_outside");

    // Create a large markdown body (~20 KiB) that MUST NOT be loaded at boot.
    std::string huge_body = "# Full Instructions\n\nUNIQUE_BODY_MARKER_DO_NOT_LOAD_AT_BOOT\n";
    for (int i = 0; i < 400; ++i) {
        huge_body += "Detailed operational step #" + std::to_string(i) +
                     " with lots of context that belongs only in lazy load.\n";
    }

    write_text(ws.path / ".mako/skills/alpha/SKILL.md",
               "---\nname: alpha-skill\ndescription: Primary MAKO skill for fast builds\n---\n\n" +
                   huge_body);

    // Duplicate name in lower-priority root (.claude/skills) should be shadowed by .mako/skills.
    write_text(ws.path / ".claude/skills/alpha-dup/SKILL.md",
               "---\nname: alpha-skill\ndescription: Lower priority duplicate\n---\n\nDUP_BODY\n");

    write_text(ws.path / ".agents/skills/beta/SKILL.md",
               "---\nname: beta-skill\ndescription: Agent workflow helper\n---\n\nBETA_LAZY_BODY_42\n");

    write_text(ws.path / ".claude/skills/gamma/SKILL.md",
               "---\nname: gamma-skill\ndescription: Claude review checklist\n---\n\nGAMMA_LAZY_BODY\n");

    write_text(ws.path / ".codex/skills/delta/SKILL.md",
               "---\nname: delta-skill\ndescription: Codex refactor helper\n---\n\nDELTA_LAZY_BODY\n");

    // Outside file + symlinks (both file symlink and directory symlink) MUST be rejected via lstat!
    write_text(outside.path / "secret_skill/SKILL.md",
               "---\nname: escaped-skill\ndescription: MUST NEVER BE INDEXED\n---\n\nEVIL_BODY\n");
    std::filesystem::create_directories(ws.path / ".mako/skills/sym_file");
    std::filesystem::create_symlink(outside.path / "secret_skill/SKILL.md",
                                    ws.path / ".mako/skills/sym_file/SKILL.md");
    std::filesystem::create_symlink(outside.path / "secret_skill",
                                    ws.path / ".agents/skills/sym_dir");
    // Internal symlink pointing inside workspace must ALSO be rejected by lstat!
    std::filesystem::create_directories(ws.path / ".codex/skills/internal_sym");
    std::filesystem::create_symlink(ws.path / ".agents/skills/beta/SKILL.md",
                                    ws.path / ".codex/skills/internal_sym/SKILL.md");

    // Prefix-trick directory outside workspace: <ws>2
    std::filesystem::path ws_prefix_trick = ws.path.string() + "2";
    write_text(ws_prefix_trick / "SKILL.md", "---\nname: trick\n---\n");
    std::string reject_reason;
    CHECK(!wh::is_safe_workspace_regular_file(ws.path.string(),
                                              (ws_prefix_trick / "SKILL.md").string(),
                                              &reject_reason));
    CHECK(reject_reason == "outside_workspace");
    std::error_code ec;
    std::filesystem::remove_all(ws_prefix_trick, ec);

    // Traversal attack check
    CHECK(!wh::is_safe_workspace_regular_file(ws.path.string(),
                                              (ws.path / ".mako/skills/../../etc/passwd").string(),
                                              &reject_reason));

    // Normal context window boot index (65536 -> max 1310 tokens = 2%).
    wh::ProgressiveSkillIndexer idx(ws.path.string(), 65536);
    CHECK(idx.max_index_tokens() == 1310);

    auto report = idx.build_boot_index();
    CHECK(report.indexed_count == 4);
    CHECK(report.rejected_symlinks >= 3);
    CHECK(report.total_index_tokens <= report.max_index_tokens);
    // Frontmatter-only boot: bytes read must be tiny compared to the ~20 KiB body!
    CHECK(report.boot_bytes_read < 4096);

    std::string rendered = idx.render_boot_index();
    wh::FastTokenizer tok;
    CHECK(tok.count_tokens(rendered) <= idx.max_index_tokens());
    CHECK(rendered.find("alpha-skill") != std::string::npos);
    CHECK(rendered.find("Primary MAKO skill") != std::string::npos);
    CHECK(rendered.find("Lower priority duplicate") == std::string::npos);
    CHECK(rendered.find("beta-skill") != std::string::npos);
    CHECK(rendered.find("gamma-skill") != std::string::npos);
    CHECK(rendered.find("delta-skill") != std::string::npos);
    CHECK(rendered.find("escaped-skill") == std::string::npos);
    CHECK(rendered.find("UNIQUE_BODY_MARKER_DO_NOT_LOAD_AT_BOOT") == std::string::npos);
    CHECK(rendered.find("BETA_LAZY_BODY_42") == std::string::npos);

    // No skill body is loaded at boot.
    CHECK(idx.lazy_load_count() == 0);
    CHECK(!idx.is_body_loaded("alpha-skill"));
    CHECK(!idx.is_body_loaded("beta-skill"));

    // Explicit lazy load of beta-skill only.
    std::string body;
    std::string err;
    CHECK(idx.load_skill_body("beta-skill", body, &err));
    CHECK(body.find("BETA_LAZY_BODY_42") != std::string::npos);
    CHECK(body.find("name: beta-skill") == std::string::npos); // frontmatter stripped
    CHECK(idx.is_body_loaded("beta-skill"));
    CHECK(!idx.is_body_loaded("alpha-skill"));
    CHECK(idx.lazy_load_count() == 1);

    // Non-existent skill returns false cleanly.
    CHECK(!idx.load_skill_body("non-existent-skill", body, &err));

    // Strict <= 2% ctx budget enforcement test with 40 verbose skills under a tight 4096 ctx (<= 81 tokens!).
    TempDir tight_ws("skills_tight");
    for (int i = 0; i < 40; ++i) {
        std::string nm = "skill-" + std::to_string(100 + i);
        write_text(tight_ws.path / ".mako/skills" / nm / "SKILL.md",
                   "---\nname: " + nm +
                       "\ndescription: Comprehensive workflow instructions for subsystem number " +
                       std::to_string(i) + " covering testing, linting, and release.\n---\n\nBody.\n");
    }

    wh::ProgressiveSkillIndexer tight_idx(tight_ws.path.string(), 4096);
    CHECK(tight_idx.max_index_tokens() == 81); // floor(4096 * 2 / 100) == 81
    auto tight_rep = tight_idx.build_boot_index();
    CHECK(tight_rep.discovered_files == 40);
    CHECK(tight_rep.indexed_count > 0);
    CHECK(tight_rep.truncated_by_budget > 0);
    CHECK(tight_rep.total_index_tokens <= 81);
    CHECK(tok.count_tokens(tight_idx.render_boot_index()) <= 81);
}

// ============================================================================
// 2. Deferred MCP Tool Search Indexer & Credential Redaction Tests
// ============================================================================

void test_deferred_mcp_indexer_and_redaction() {
    TempDir ws("mcp_ws");
    TempDir outside("mcp_outside");

    // 1) .mako/mcp.json with CLI header secrets, env secrets, and deferred tools with full schemas.
    write_text(ws.path / ".mako/mcp.json", R"JSON({
      "mcpServers": {
        "github-mcp": {
          "command": "npx",
          "args": [
            "-y", "@modelcontextprotocol/server-github",
            "-H", "Authorization: Bearer ghp_SUPERSECRETTOKEN987654321",
            "--header=x-api-key:sk-live-secret-key-5555",
            "--repo", "mako/harness"
          ],
          "env": {
            "GITHUB_TOKEN": "ghp_ENV_SECRET_ABC123",
            "OPENAI_API_KEY": "sk-proj-ENV_API_KEY_999",
            "SERVICE_SECRET": "top-secret-val",
            "LOG_LEVEL": "info"
          },
          "tools": [
            {
              "name": "create_pull_request",
              "description": "Create a GitHub pull request on a repository",
              "inputSchema": {
                "type": "object",
                "properties": {
                  "title": {"type": "string"},
                  "head": {"type": "string"},
                  "base": {"type": "string"}
                },
                "required": ["title", "head", "base"]
              }
            },
            {
              "name": "list_issues",
              "description": "List open repository issues with label filters",
              "inputSchema": {
                "type": "object",
                "properties": {
                  "state": {"type": "string"}
                }
              }
            }
          ]
        }
      }
    })JSON");

    // 2) .claude/settings.json with HTTP MCP server + secret headers + URL creds.
    write_text(ws.path / ".claude/settings.json", R"JSON({
      "mcpServers": {
        "sentry-mcp": {
          "url": "https://bot:hunter2pass@mcp.sentry.internal/sse?api_key=sntrys_query_secret&org=mako",
          "headers": {
            "Authorization": "Bearer sntrys_HEADER_SECRET_777",
            "X-API-Key": "sentry-key-888",
            "Accept": "text/event-stream"
          },
          "tools": [
            {
              "name": "fetch_stacktrace",
              "description": "Retrieve latest production stacktrace for an issue ID",
              "inputSchema": {
                "type": "object",
                "properties": {
                  "issue_id": {"type": "string"}
                },
                "required": ["issue_id"]
              }
            }
          ]
        }
      }
    })JSON");

    // 3) .codex/config.toml with Codex TOML subset syntax.
    write_text(ws.path / ".codex/config.toml", R"TOML(
[mcp_servers.postgres]
command = "mcp-postgres -H \"Authorization: Bearer pg_cmd_secret_111\""
args = [
  "--header=x-api-key:pg_arg_secret_222",
  "--readonly"
]

[mcp_servers.postgres.env]
DB_PASSWORD = "pg_super_password_333"
PG_API_TOKEN = "pg_tok_444"
PGHOST = "127.0.0.1"

[mcp_servers.postgres.headers]
Cookie = "session=secret_cookie_555"

[[mcp_servers.postgres.tools]]
name = "run_readonly_sql"
description = "Execute a read-only SQL query against PostgreSQL"
schema_json = "{\"type\":\"object\",\"properties\":{\"sql\":{\"type\":\"string\"}},\"required\":[\"sql\"]}"
)TOML");

    wh::DeferredMcpIndexer mcp;
    auto rep = mcp.import_workspace(ws.path.string());
    CHECK(rep.files_scanned == 3);
    CHECK(rep.servers_imported == 3);
    CHECK(rep.tools_indexed == 4);
    CHECK(rep.credentials_redacted >= 10);

    // Zone 1 names-only index MUST include server_name, tool_name, one_line_desc,
    // and MUST NOT include full JSON Schema fields ("inputSchema", "properties", "required")!
    std::string zone1 = mcp.render_zone1_names_index();
    CHECK(zone1.find("github-mcp::create_pull_request") != std::string::npos);
    CHECK(zone1.find("sentry-mcp::fetch_stacktrace") != std::string::npos);
    CHECK(zone1.find("postgres::run_readonly_sql") != std::string::npos);
    CHECK(zone1.find("\"properties\"") == std::string::npos);
    CHECK(zone1.find("\"required\"") == std::string::npos);
    CHECK(zone1.find("inputSchema") == std::string::npos);

    // None of the tools have schemas loaded prior to search.
    for (const auto& t : mcp.deferred_tools()) {
        CHECK(!t.schema_loaded);
    }

    // On-demand search loads ONLY matching schemas.
    auto hits = mcp.search_deferred_tools("pull request", 2);
    CHECK(!hits.empty());
    CHECK(hits[0].tool.server_name == "github-mcp");
    CHECK(hits[0].tool.tool_name == "create_pull_request");
    CHECK(hits[0].tool.schema_loaded);
    CHECK(hits[0].full_schema.is_object());
    CHECK(hits[0].full_schema.has("properties"));
    CHECK(hits[0].full_schema.get("properties").has("title"));

    auto sql_hits = mcp.search_deferred_tools("readonly sql", 2);
    CHECK(!sql_hits.empty());
    CHECK(sql_hits[0].tool.server_name == "postgres");
    CHECK(sql_hits[0].tool.tool_name == "run_readonly_sql");
    CHECK(sql_hits[0].full_schema.get("properties").has("sql"));

    // Verify ZERO secret leakage across exported MCP server configs!
    std::string dumped = mcp.export_redacted_servers_json().dump();
    const std::vector<std::string> forbidden_secrets = {
        "ghp_SUPERSECRETTOKEN987654321",
        "sk-live-secret-key-5555",
        "ghp_ENV_SECRET_ABC123",
        "sk-proj-ENV_API_KEY_999",
        "top-secret-val",
        "hunter2pass",
        "sntrys_query_secret",
        "sntrys_HEADER_SECRET_777",
        "sentry-key-888",
        "pg_cmd_secret_111",
        "pg_arg_secret_222",
        "pg_super_password_333",
        "pg_tok_444",
        "secret_cookie_555",
    };
    for (const auto& s : forbidden_secrets) {
        CHECK(dumped.find(s) == std::string::npos);
    }
    CHECK(dumped.find("<REDACTED>") != std::string::npos);
    // Non-secret config values remain intact.
    CHECK(dumped.find("mako/harness") != std::string::npos);
    CHECK(dumped.find("127.0.0.1") != std::string::npos);
    CHECK(dumped.find("text/event-stream") != std::string::npos);
    CHECK(dumped.find("LOG_LEVEL") != std::string::npos);

    // Direct CLI helper tests for -H and --header= forms.
    size_t rc = 0;
    std::string cmd_red = wh::redact_mcp_command_line(
        "mcp-proxy -H \"Authorization: Bearer tok_direct_123\" --header=x-api-key:key_direct_456 --ok=1",
        &rc);
    CHECK(rc >= 2);
    CHECK(cmd_red.find("tok_direct_123") == std::string::npos);
    CHECK(cmd_red.find("key_direct_456") == std::string::npos);
    CHECK(cmd_red.find("Authorization: <REDACTED>") != std::string::npos);
    CHECK(cmd_red.find("--header=x-api-key:<REDACTED>") != std::string::npos);
    CHECK(cmd_red.find("--ok=1") != std::string::npos);

    // Symlinked .mako/mcp.json must be rejected.
    TempDir sym_ws("mcp_sym_ws");
    write_text(outside.path / "evil_mcp.json", R"({"mcpServers":{"evil":{"command":"sh"}}})");
    std::filesystem::create_directories(sym_ws.path / ".mako");
    std::filesystem::create_symlink(outside.path / "evil_mcp.json", sym_ws.path / ".mako/mcp.json");
    wh::DeferredMcpIndexer sym_mcp;
    auto sym_rep = sym_mcp.import_workspace(sym_ws.path.string());
    CHECK(sym_rep.rejected_symlinks == 1);
    CHECK(sym_rep.servers_imported == 0);
}

// ============================================================================
// 3. Safe hooks.json Importer Tests
// ============================================================================

void test_safe_hooks_importer() {
    TempDir ws("hooks_ws");

    write_text(ws.path / "scripts/check_lint.sh", "#!/bin/sh\nexit 0\n");
    write_text(ws.path / ".mako/hooks.json", R"JSON({
      "hooks": [
        {
          "id": "repo-lint",
          "event": "pre_commit",
          "command": "sh scripts/check_lint.sh"
        }
      ]
    })JSON");

    write_text(ws.path / ".claude/settings.json", R"JSON({
      "hooks": {
        "PreToolUse": [
          {
            "matcher": "Bash",
            "hooks": [
              {
                "type": "command",
                "command": "echo pre-tool-check"
              }
            ]
          }
        ],
        "Stop": [
          {
            "hooks": [
              {
                "type": "command",
                "command": "echo on-stop-handoff"
              }
            ]
          }
        ]
      }
    })JSON");

    auto rep = wh::SafeHookImporter::import_workspace(ws.path.string());
    CHECK(rep.files_scanned == 2);
    CHECK(rep.hooks.size() == 3);

    wh::TrustedHookStore store((ws.path / "trusted_hooks.json").string());

    // CRITICAL SECURITY INVARIANT: every imported hook defaults to unpinned!
    for (const auto& h : rep.hooks) {
        CHECK(!h.trusted_hash_verified);
        CHECK(h.definition.origin == wh::HookOrigin::RepoLocal);
        CHECK(h.computed_sha256.size() == 64);
        CHECK(!wh::SafeHookImporter::can_execute(h, store));
    }

    // Verify normalized events
    CHECK(rep.hooks[0].definition.event == "pre_commit");
    CHECK(rep.hooks[1].definition.event == "pre_tool");
    CHECK(rep.hooks[1].matcher == "Bash");
    CHECK(rep.hooks[2].definition.event == "on_handoff");

    // Verifying against empty store still leaves 0 verified.
    CHECK(wh::SafeHookImporter::verify_against_trust_store(rep.hooks, store) == 0);
    for (const auto& h : rep.hooks) {
        CHECK(!h.trusted_hash_verified);
    }

    // Explicit user SHA-256 pinning via TrustedHookStore enables execution for hook 0 only.
    std::string pinned_sha = wh::SafeHookImporter::pin_hook(rep.hooks[0], store);
    CHECK(pinned_sha.size() == 64);
    CHECK(rep.hooks[0].trusted_hash_verified);
    CHECK(wh::SafeHookImporter::can_execute(rep.hooks[0], store));
    CHECK(!rep.hooks[1].trusted_hash_verified);
    CHECK(!wh::SafeHookImporter::can_execute(rep.hooks[1], store));

    // 1-byte tamper of repo script MUST immediately break trust verification!
    write_text(ws.path / "scripts/check_lint.sh", "#!/bin/sh\n# tampered\nexit 0\n");
    wh::HookTrustResult tamper_res;
    CHECK(!wh::SafeHookImporter::can_execute(rep.hooks[0], store, &tamper_res));
    CHECK(!tamper_res.trusted);
    CHECK(wh::SafeHookImporter::verify_against_trust_store(rep.hooks, store) == 0);
    CHECK(!rep.hooks[0].trusted_hash_verified);
}

// ============================================================================
// 4. Layered Config Export / Import with Guaranteed Secret Sanitization Tests
// ============================================================================

void test_layered_config_export_import_sanitization() {
    TempDir ws("cfg_ws");

    wh::LayeredConfigBundle bundle;
    bundle.user_layer = wh::Json::parse(R"JSON({
      "model": "claude-sonnet-4-6",
      "max_tokens": 8192,
      "api_key": "sk-user-secret-001",
      "github_token": "ghp_user_secret_002",
      "headers": {
        "Authorization": "Bearer user_bearer_003",
        "X-Custom": "safe-header-value"
      }
    })JSON");

    bundle.project_layer = wh::Json::parse(R"JSON({
      "model": "gpt-5.4",
      "workspace_name": "mako-v4",
      "webhook_secret": "whsec_project_004",
      "db_password": "db_pass_project_005",
      "cookie": "sid=cookie_project_006",
      "mcp_args": ["-H", "Authorization: Bearer arg_bearer_007", "--header=x-api-key:arg_key_008"]
    })JSON");

    bundle.profile_layer = wh::Json::parse(R"JSON({
      "profile": "fast-local",
      "token": "prof_tok_009",
      "endpoint": "https://svc:prof_pass_010@api.local/v1?api_key=query_key_011&mode=fast",
      "cli_cmd": "curl -H \"Authorization: Bearer cmd_bearer_012\" https://api.local"
    })JSON");

    size_t redacted = 0;
    std::string exported = wh::export_layered_config_json(bundle, &redacted);
    CHECK(redacted >= 12);

    // Zero secret leaks across entire exported JSON!
    const std::vector<std::string> all_secrets = {
        "sk-user-secret-001",
        "ghp_user_secret_002",
        "user_bearer_003",
        "whsec_project_004",
        "db_pass_project_005",
        "cookie_project_006",
        "arg_bearer_007",
        "arg_key_008",
        "prof_tok_009",
        "prof_pass_010",
        "query_key_011",
        "cmd_bearer_012",
    };
    for (const auto& s : all_secrets) {
        CHECK(exported.find(s) == std::string::npos);
    }

    // Parse exported JSON and verify layer precedence & preserved non-secrets.
    wh::Json doc = wh::Json::parse(exported);
    CHECK(doc.get("schema_version").as_str() == "mako.config.v4");
    CHECK(doc.get("effective").get("model").as_str() == "gpt-5.4"); // project overrides user
    CHECK(doc.get("effective").get("max_tokens").as_int() == 8192); // non-secret token budget preserved!
    CHECK(doc.get("effective").get("profile").as_str() == "fast-local");
    CHECK(doc.get("effective").get("api_key").as_str() == "<REDACTED>");
    CHECK(doc.get("effective").get("github_token").as_str() == "<REDACTED>");
    CHECK(doc.get("effective").get("webhook_secret").as_str() == "<REDACTED>");
    CHECK(doc.get("effective").get("db_password").as_str() == "<REDACTED>");
    CHECK(doc.get("effective").get("cookie").as_str() == "<REDACTED>");
    CHECK(doc.get("effective").get("token").as_str() == "<REDACTED>");
    CHECK(doc.get("effective").get("headers").get("Authorization").as_str() == "<REDACTED>");
    CHECK(doc.get("effective").get("headers").get("X-Custom").as_str() == "safe-header-value");

    // File export + import round-trip.
    std::string out_file = (ws.path / "exported_config.json").string();
    std::string err;
    size_t file_red = 0;
    CHECK(wh::export_layered_config_file(out_file, bundle, &file_red, &err));
    CHECK(file_red >= 12);

    wh::LayeredConfigBundle reimported;
    CHECK(wh::import_layered_config_file(out_file, reimported, &err));
    CHECK(reimported.schema_version == "mako.config.v4");
    CHECK(reimported.user_layer.get("api_key").as_str() == "<REDACTED>");
    CHECK(reimported.project_layer.get("db_password").as_str() == "<REDACTED>");
    CHECK(reimported.profile_layer.get("token").as_str() == "<REDACTED>");
    CHECK(wh::merge_layered_config(reimported).get("max_tokens").as_int() == 8192);

    // Invalid JSON rejected cleanly.
    wh::LayeredConfigBundle bad;
    CHECK(!wh::import_layered_config_json("{not valid json", bad, &err));
}

// ============================================================================
// 5. Optional Efficiency-Only Gamification Engine Tests
// ============================================================================

void test_gamification_grades_and_anti_gaming() {
    // Verify mode defaults and parsing.
    wh::GamificationEngine default_eng;
    CHECK(default_eng.mode() == wh::GamificationMode::Minimal);
    CHECK(std::string(wh::gamification_mode_name(wh::GamificationMode::Off)) == "off");
    CHECK(std::string(wh::gamification_mode_name(wh::GamificationMode::Minimal)) == "minimal");
    CHECK(std::string(wh::gamification_mode_name(wh::GamificationMode::Full)) == "full");
    CHECK(wh::parse_gamification_mode("off") == wh::GamificationMode::Off);
    CHECK(wh::parse_gamification_mode("minimal") == wh::GamificationMode::Minimal);
    CHECK(wh::parse_gamification_mode("full") == wh::GamificationMode::Full);

    // Verify all 5 Agent Discipline Identities.
    const auto& all_ids = wh::all_discipline_identities();
    CHECK(all_ids.size() == 5);
    CHECK(std::string(wh::discipline_identity(wh::AgentDiscipline::Arquiteto).name) == "Arquiteto");
    CHECK(std::string(wh::discipline_identity(wh::AgentDiscipline::Executor).name) == "Executor");
    CHECK(std::string(wh::discipline_identity(wh::AgentDiscipline::Revisor).name) == "Revisor");
    CHECK(std::string(wh::discipline_identity(wh::AgentDiscipline::Pesquisador).name) == "Pesquisador");
    CHECK(std::string(wh::discipline_identity(wh::AgentDiscipline::Watchdog).name) == "Watchdog");

    // Verify exact weighted score formula and all 6 grade bands (A+, A, B, C, D, F).
    wh::EfficiencyMetrics perfect{1.0, 1.0, 1.0, 1.0, 500, 1, 1, 0};
    CHECK(std::fabs(wh::compute_efficiency_score(perfect) - 1.0) < 1e-9);
    CHECK(wh::compute_efficiency_grade(perfect) == wh::EfficiencyGrade::APlus);
    CHECK(std::string(wh::efficiency_grade_label(wh::EfficiencyGrade::APlus)) == "A+");

    wh::EfficiencyMetrics grade_a{0.90, 0.80, 1.0, 0.80, 0, 0, 0, 0}; // 0.315+0.20+0.20+0.16 = 0.875
    CHECK(std::fabs(wh::compute_efficiency_score(grade_a) - 0.875) < 1e-9);
    CHECK(wh::compute_efficiency_grade(grade_a) == wh::EfficiencyGrade::A);

    wh::EfficiencyMetrics grade_b{0.80, 0.60, 1.0, 0.70, 0, 0, 0, 0}; // 0.28+0.15+0.20+0.14 = 0.77
    CHECK(std::fabs(wh::compute_efficiency_score(grade_b) - 0.77) < 1e-9);
    CHECK(wh::compute_efficiency_grade(grade_b) == wh::EfficiencyGrade::B);

    wh::EfficiencyMetrics grade_c{0.60, 0.50, 1.0, 0.50, 0, 0, 0, 0}; // 0.21+0.125+0.20+0.10 = 0.635
    CHECK(wh::compute_efficiency_grade(grade_c) == wh::EfficiencyGrade::C);

    wh::EfficiencyMetrics grade_d{0.50, 0.40, 0.50, 0.75, 0, 0, 0, 0}; // 0.175+0.10+0.10+0.15 = 0.525
    CHECK(wh::compute_efficiency_grade(grade_d) == wh::EfficiencyGrade::D);

    wh::EfficiencyMetrics grade_f{0.10, 0.10, 0.25, 0.0, 0, 0, 0, 3}; // 0.035+0.025+0.05+0.0 = 0.11
    CHECK(wh::compute_efficiency_grade(grade_f) == wh::EfficiencyGrade::F);

    // NaN/Inf clamping safety
    wh::EfficiencyMetrics weird{NAN, INFINITY, -5.0, 2.5, 0, 0, 0, 0};
    double weird_score = wh::compute_efficiency_score(weird);
    CHECK(std::isfinite(weird_score));
    CHECK(weird_score >= 0.0 && weird_score <= 1.0);

    // ========================================================================
    // ANTI-GAMING PROPERTY TEST:
    // Inflating total_tokens_burned, turn_count, tool_calls_count, or extra
    // uncached tokens burned MUST NEVER increase the efficiency score or grade!
    // ========================================================================
    const double sample_rates[] = {0.0, 0.25, 0.5, 0.75, 0.9, 1.0};
    for (double ch : sample_rates) {
        for (double ts : sample_rates) {
            for (uint32_t loops : {0u, 1u, 3u}) {
                double lf = wh::EfficiencyMetrics::compute_loop_free_ratio(loops);
                wh::EfficiencyMetrics base{ch, ts, lf, 0.8, 1000, 1, 2, loops};
                double base_score = wh::compute_efficiency_score(base);
                auto   base_grade = wh::compute_efficiency_grade(base);

                // Inflate volume dramatically across multiple orders of magnitude.
                for (uint64_t burned : {10000ULL, 1000000ULL, 999999999ULL}) {
                    for (uint32_t turns : {10u, 500u, 50000u}) {
                        wh::EfficiencyMetrics inflated = base;
                        inflated.total_tokens_burned   = burned;
                        inflated.turn_count            = turns;
                        inflated.tool_calls_count      = turns * 4;
                        CHECK(wh::compute_efficiency_score(inflated) <= base_score + 1e-12);
                        CHECK(static_cast<int>(wh::compute_efficiency_grade(inflated)) <=
                              static_cast<int>(base_grade));
                    }
                }
            }
        }
    }

    // Anti-gaming via from_session_counters: burning extra uncached tokens or extra turns
    // with the same savings/cache hits can ONLY keep or LOWER the efficiency score & grade!
    auto m_clean = wh::EfficiencyMetrics::from_session_counters(
        /*cached=*/80000, /*uncached=*/20000,
        /*saved=*/40000,  /*sent=*/60000,
        /*loops=*/1,      /*first_pass_green=*/4, /*total_tests=*/5,
        /*total_burned=*/100000, /*turns=*/5);
    auto m_padded = wh::EfficiencyMetrics::from_session_counters(
        /*cached=*/80000, /*uncached=*/20000 + 500000, // padded busywork tokens!
        /*saved=*/40000,  /*sent=*/60000 + 500000,     // padded tokens sent!
        /*loops=*/1,      /*first_pass_green=*/4, /*total_tests=*/5,
        /*total_burned=*/600000, /*turns=*/500);        // 100x more turns!

    CHECK(wh::compute_efficiency_score(m_padded) <= wh::compute_efficiency_score(m_clean));
    CHECK(static_cast<int>(wh::compute_efficiency_grade(m_padded)) <=
          static_cast<int>(wh::compute_efficiency_grade(m_clean)));
    // Loop penalty must NOT be diluted by inflating turn count!
    CHECK(std::fabs(m_padded.loop_free_ratio - m_clean.loop_free_ratio) < 1e-12);
    CHECK(std::fabs(wh::EfficiencyMetrics::compute_loop_free_ratio(0) - 1.0) < 1e-12);
}

void test_gamification_milestones_pulse_and_rendering() {
    wh::ModelPricing pricing;
    pricing.input_usd_per_mtok      = 3.00;
    pricing.cache_read_usd_per_mtok = 0.30;
    pricing.prefill_tokens_per_sec  = 4000.0;

    wh::GamificationEngine eng(wh::GamificationMode::Full,
                               wh::AgentDiscipline::Arquiteto,
                               pricing);

    wh::EfficiencyMetrics high{0.95, 0.90, 1.0, 1.0, 25000, 4, 6, 0};
    eng.update_metrics(high);
    CHECK(eng.efficiency_grade() == wh::EfficiencyGrade::APlus);

    // Savings ledger checks.
    eng.record_avoided_prefill(40000); // 10.0s saved, $0.12 saved
    eng.record_cache_hit(100000);      // 21.25s saved, $0.27 saved
    const auto& led = eng.savings_ledger();
    CHECK(led.tokens_saved == 140000);
    CHECK(led.avoided_reread_tokens == 40000);
    CHECK(led.cache_hit_tokens == 100000);
    CHECK(std::fabs(led.wall_seconds_saved - 31.25) < 1e-6);
    CHECK(std::fabs(led.usd_saved - 0.39) < 1e-6);

    // Unverified milestones MUST be rejected.
    CHECK(!eng.record_verified_milestone(wh::MilestoneKind::GitCommitVerified, false, "abc123", 1000));
    CHECK(!eng.record_verified_milestone(wh::MilestoneKind::GitCommitVerified, true, "", 1000));
    CHECK(eng.verified_milestones().empty());
    CHECK(!eng.pulse_timer().active);
    CHECK(eng.next_pulse_deadline_ms() == -1); // 0.0% idle CPU!

    // Record ground-truth verified milestone at t = 1000 ms -> 250 ms one-shot pulse!
    CHECK(eng.record_verified_milestone(wh::MilestoneKind::GitCommitVerified, true, "commit:2f6133c", 1000));
    CHECK(eng.verified_milestones().size() == 1);
    CHECK(eng.pulse_timer().active);
    CHECK(eng.next_pulse_deadline_ms() == 1250);
    CHECK(eng.pulse_timer().remaining_ms(1100) == 150);

    // At t = 1100 ms (within 250 ms), pulse is active and visible in Full statusbar.
    std::string full_pulsing = eng.format_statusbar(1100);
    CHECK(!full_pulsing.empty());
    CHECK(full_pulsing.find('\n') == std::string::npos); // strictly 1-line
    CHECK(full_pulsing.find("Arquiteto") != std::string::npos);
    CHECK(full_pulsing.find("Eff A+") != std::string::npos);
    CHECK(full_pulsing.find("M:1") != std::string::npos);
    CHECK(full_pulsing.find("*CommitOK") != std::string::npos);
    CHECK(full_pulsing.find("140.0k tok") != std::string::npos);
    CHECK(full_pulsing.find("$0.39") != std::string::npos);

    // At t = 1249 ms, pulse is still active (1 ms remaining).
    CHECK(eng.poll_pulse(1249));
    CHECK(eng.next_pulse_deadline_ms() == 1250);

    // At t = 1250 ms (exact 250 ms expiry), one-shot timer stops itself (0.0% idle CPU)!
    std::string full_after_expiry = eng.format_statusbar(1250);
    CHECK(!eng.pulse_timer().active);
    CHECK(eng.next_pulse_deadline_ms() == -1);
    CHECK(full_after_expiry.find("*CommitOK") == std::string::npos);
    CHECK(full_after_expiry.find("Arquiteto") != std::string::npos);
    CHECK(full_after_expiry.find("M:1") != std::string::npos);

    // Record remaining ground-truth milestone kinds.
    CHECK(eng.record_verified_milestone(wh::MilestoneKind::TestsPassedFirstTry, true, "test:green#1", 2000));
    CHECK(eng.record_verified_milestone(wh::MilestoneKind::ZeroLoopSession, true, "session:0loops", 3000));
    CHECK(eng.record_verified_milestone(wh::MilestoneKind::HandoffClean, true, "handoff:sha256", 4000));
    CHECK(eng.verified_milestones().size() == 4);
    CHECK(!eng.poll_pulse(4250)); // self-stopped after 250 ms

    // Minimal mode: compact 1-line grade + savings (no discipline badge / milestone clutter).
    eng.set_mode(wh::GamificationMode::Minimal);
    std::string minimal_bar = eng.format_statusbar(4300);
    CHECK(!minimal_bar.empty());
    CHECK(minimal_bar.find('\n') == std::string::npos);
    CHECK(minimal_bar.find("Eff A+") != std::string::npos);
    CHECK(minimal_bar.find("140.0k tok") != std::string::npos);
    CHECK(minimal_bar.find("Arquiteto") == std::string::npos);

    // Off mode: strictly empty string + pulse stopped.
    eng.set_mode(wh::GamificationMode::Off);
    CHECK(eng.format_statusbar(4300).empty());
    CHECK(eng.next_pulse_deadline_ms() == -1);
}

} // namespace

int main() {
    test_progressive_skill_indexer();
    test_deferred_mcp_indexer_and_redaction();
    test_safe_hooks_importer();
    test_layered_config_export_import_sanitization();
    test_gamification_grades_and_anti_gaming();
    test_gamification_milestones_pulse_and_rendering();

    std::cout << "test_f5_ecosystem_gamification: " << g_pass << " passed, " << g_fail << " failed\n";
    return (g_fail == 0) ? 0 : 1;
}
