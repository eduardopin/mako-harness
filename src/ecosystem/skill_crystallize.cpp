#include "harness/harness_compare.hpp"
#include "harness/tools.hpp"
#include "ecosystem/importer.hpp"
#include "storage/mako_store.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <vector>

namespace wh {
namespace {
namespace fs = std::filesystem;
using View = std::string_view;

std::string lower(View s) {
    std::string result(s);
    for (char& c : result) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return result;
}

bool slug_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_';
}

// Redact the entire line when it contains credentials. Quoting, spaces, punctuation or
// multiple credentials on the same line must not leave a fragment of the value behind.
bool sensitive_line(View line) {
    const auto s = lower(line);
    for (auto marker : {"api key", "private key", "basic ", "client_secret", "access token",
                        "auth token", "session token", "signing key", "refresh token", "ssh-rsa "})
        if (s.find(marker) != View::npos) return true;
    if (s.find("://") != View::npos && s.find('@') != View::npos) return true;
    for (size_t i = 0; i < s.size();) {
        if (!slug_char(s[i])) { ++i; continue; }
        const auto begin = i;
        while (i < s.size() && slug_char(s[i])) ++i;
        auto word = View(s).substr(begin, i - begin);
        if (word.size() >= 32 || is_secret_key(word) || word == "key" || word == "auth" ||
            word == "--key" || word == "--token" || word == "passphrase" || word == "apikey") return true;
        for (auto prefix : {"sk-", "sk_live_", "sk_test_", "rk_live_", "ghp_", "gho_", "ghu_", "ghs_",
                            "ghr_", "github_pat_", "glpat-", "xox", "akia", "asia", "aiza", "eyj",
                            "hf_", "npm_", "pypi-", "ya29"})
            if (word.starts_with(prefix)) return true;
    }
    return false;
}

bool failed(View text) {
    auto s = lower(text);
    return s.starts_with("fail") || s.starts_with("error") || s.starts_with("traceback") ||
           s.starts_with("[error") || s.find("[fail]") != View::npos ||
           s.find(" failed") != View::npos || s.find("error:") != View::npos ||
           s.find("exit code 1") != View::npos ||
           (s.find("exit=") != View::npos && s.find("exit=0") == View::npos);
}

bool draft_directory(const fs::path& dir) {
    if (dir.empty()) return false;
    std::error_code ec;
    const auto absolute = fs::absolute(dir, ec);
    if (ec) return false;
    // Do not allow an output override inside an active skill tree.
    for (const auto& part : absolute)
        if (part == ".." || lower(part.string()) == "skills") return false;
    return true;
}

} // namespace

std::string redact_secrets(View text) {
    std::string clean;
    bool pem = false, hide_next = false;
    while (!text.empty()) {
        const auto nl = text.find('\n');
        View line = text.substr(0, nl);
        text.remove_prefix(nl == View::npos ? text.size() : nl + 1);
        if (line.find("-----BEGIN ") != View::npos) pem = true;
        const bool sensitive = sensitive_line(line) || line.find_first_of("\033\0", 0, 2) != View::npos;
        if (pem || hide_next || sensitive) {
            clean += "<REDACTED>";
        } else {
            for (unsigned char c : line) {
                if (c >= 32 && c != 127) clean.push_back(static_cast<char>(c));
                else if (c == '\t') clean.push_back(' ');
            }
        }
        const auto end = line.find_last_not_of(" \r\t");
        if (end != View::npos) hide_next = sensitive && (line[end] == ':' || line[end] == '=');
        if (line.find("-----END ") != View::npos) pem = false;
        if (nl != View::npos) clean.push_back('\n');
    }
    return clean;
}

SkillCrystallizeResult crystallize_session_draft(storage::MakoStore& store, const std::string& session_id,
                                                const std::string& slug, const fs::path& output_dir) {
    if (slug.empty() || slug.size() > 64 || slug.front() == '-' ||
        !std::all_of(slug.begin(), slug.end(), slug_char))
        return {false, {}, "Invalid skill slug"};
    if (!draft_directory(output_dir)) return {false, {}, "Unsafe draft directory"};
    if (!store.is_open() || session_id.empty() || session_id.starts_with("__mako_meta__"))
        return {false, {}, "Invalid session"};

    std::string goal;
    std::vector<std::string> steps, checks;
    // Treat transcripts as untrusted data. Ignore system messages, raw tool output and metadata.
    for (int offset = 0;; offset += 128) {
        const auto turns = store.read_session_turns(session_id, 128, offset);
        for (const auto& turn : turns) {
            if (turn.role != "user" && turn.role != "assistant") continue;
            std::istringstream lines(redact_secrets(turn.content));
            for (std::string line; std::getline(lines, line);) {
                auto start = line.find_first_not_of(' ');
                if (start == std::string::npos) continue;
                line = line.substr(start, line.find_last_not_of(' ') - start + 1);
                if (failed(line)) continue;
                if (turn.role == "user" && goal.empty()) {
                    goal = line;
                    continue;
                }
                const auto s = lower(line);
                const bool verification = s.starts_with("verify ") || s.starts_with("verification") ||
                                          s.find("tests passed") != std::string::npos ||
                                          s.find("[pass]") != std::string::npos;
                auto& section = verification ? checks : steps;
                if (section.size() < 100 && (section.empty() || section.back() != line))
                    section.push_back(std::move(line));
            }
        }
        if (turns.size() < 128) break;
    }
    if (goal.empty()) return {false, {}, "No usable user goal in this session"};

    // Indented literal text prevents transcript content from introducing Markdown headings,
    // remote images or a second frontmatter block.
    std::string body = "---\nname: " + slug + "\nstatus: draft\nreview_required: true\n---\n\n";
    body += "## Goal\n\n    " + goal + "\n\n## Steps\n\n";
    if (steps.empty()) body += "Document the successful steps during review.\n";
    for (size_t i = 0; i < steps.size(); ++i)
        body += "    " + std::to_string(i + 1) + ". " + steps[i] + "\n";
    body += "\n## Verification\n\nReview the steps and reproduce the result in a clean workspace.\n\n";
    for (const auto& line : checks) body += "    " + line + "\n";

    const auto file = output_dir / slug / "SKILL.md";
    std::string error;
    if (!create_private_file(file, body, &error))
        return {false, {}, error.empty() ? "Cannot create draft" : error};
    return {true, file, {}};
}
} // namespace wh
