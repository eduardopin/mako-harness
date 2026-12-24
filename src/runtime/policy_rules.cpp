#include "harness/policy_rules.hpp"
#include "harness/shell_safety.hpp"

#include <algorithm>
#include <filesystem>
#include <string_view>

namespace wh {
namespace {
using View = std::string_view;
namespace fs = std::filesystem;

// Anchored wildcards, including '/' and leading dots. No regex or recursive backtracking.
bool glob(View pattern, View text) {
    size_t p = 0, t = 0, star = View::npos, retry = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            retry = t;
        } else if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
            ++p;
            ++t;
        } else if (star != View::npos) {
            p = star + 1;
            t = ++retry;
        } else return false;
    }
    return pattern.find_first_not_of('*', p) == View::npos;
}

bool matches_path(View pattern, const fs::path& path) {
    if (pattern.starts_with("./")) pattern.remove_prefix(2);
    if (pattern.ends_with("/**") && path.generic_string() == pattern.substr(0, pattern.size() - 3))
        return true;
    return glob(pattern, path.generic_string()) ||
           (pattern.find('/') == View::npos && glob(pattern, path.filename().generic_string()));
}

bool matches_command(View pattern, View cmd) {
    if (pattern.find_first_of("*?") != View::npos) return glob(pattern, cmd);
    return cmd.starts_with(pattern) && (cmd.size() == pattern.size() ||
        View(" \t\n;&|<>").find(cmd[pattern.size()]) != View::npos);
}
} // namespace

PolicyDecision PolicyRulesEngine::evaluate(const std::string& tool_name, const std::string& target_path,
                                           const std::string& shell_cmd) const {
    bool ask = false;
    if (!target_path.empty() && (!rules_.path_deny.empty() || !rules_.path_ask.empty())) {
        // Check both spellings: a symlink cannot hide a denied target or an explicitly denied alias.
        std::error_code ec;
        const fs::path root = fs::absolute(workspace_.empty() ? "." : workspace_, ec).lexically_normal();
        if (ec) return PolicyDecision::Deny;
        const auto raw = root / target_path;
        const auto workspace = fs::weakly_canonical(root, ec);
        if (ec) return PolicyDecision::Deny;
        const auto resolved = fs::weakly_canonical(raw, ec);
        if (ec) return PolicyDecision::Deny;
        const auto lexical = raw.lexically_normal();
        const auto relative = lexical.lexically_relative(root);
        const auto canonical_relative = resolved.lexically_relative(workspace);
        const auto matches = [&](const std::string& pattern) {
            return matches_path(pattern, relative) || matches_path(pattern, lexical) ||
                   matches_path(pattern, canonical_relative) || matches_path(pattern, resolved);
        };
        if (std::ranges::any_of(rules_.path_deny, matches)) return PolicyDecision::Deny;
        ask = std::ranges::any_of(rules_.path_ask, matches);
    }
    if (tool_name == "run_command" && !shell_cmd.empty() &&
        (!rules_.command_deny.empty() || !rules_.command_ask.empty())) {
        const auto commands = normalized_shell_commands(shell_cmd);
        const auto matches = [&](const std::string& pattern) {
            return matches_command(pattern, shell_cmd) || std::ranges::any_of(commands, [&](const auto& cmd) {
                return matches_command(pattern, cmd);
            });
        };
        if (std::ranges::any_of(rules_.command_deny, matches)) return PolicyDecision::Deny;
        ask |= std::ranges::any_of(rules_.command_ask, matches);
    }
    return ask ? PolicyDecision::Ask : PolicyDecision::Allow;
}

} // namespace wh
