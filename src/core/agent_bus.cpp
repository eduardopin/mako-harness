#include "harness/agent_bus.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <sstream>
#include <utility>

namespace wh {

namespace {

std::string to_lower_ascii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string trim_ws_local(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

bool is_broadcast_target(const std::string& target) {
    if (target == "*") return true;
    return to_lower_ascii(target) == "all";
}

int64_t now_epoch_ms() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

bool contains_word_prefix(const std::string& haystack, const std::string& token) {
    size_t pos = 0;
    while ((pos = haystack.find(token, pos)) != std::string::npos) {
        const bool left_ok = (pos == 0) ||
                             (haystack[pos - 1] == '/' || haystack[pos - 1] == '-' ||
                              haystack[pos - 1] == '_' || haystack[pos - 1] == ':' ||
                              std::isspace(static_cast<unsigned char>(haystack[pos - 1])));
        const size_t after = pos + token.size();
        const bool right_ok = (after == haystack.size()) ||
                              (haystack[after] == '-' || haystack[after] == '_' ||
                               haystack[after] == '.' || haystack[after] == ':' ||
                               std::isspace(static_cast<unsigned char>(haystack[after])));
        if (left_ok && right_ok) return true;
        pos = after;
    }
    return false;
}

bool starts_with(const std::string& s, const char* prefix) {
    const size_t n = std::char_traits<char>::length(prefix);
    return s.size() >= n && s.compare(0, n, prefix) == 0;
}

bool is_loopback_endpoint(const std::string& endpoint) {
    const std::string lower = to_lower_ascii(endpoint);
    return lower.find("127.0.0.1") != std::string::npos ||
           lower.find("localhost") != std::string::npos ||
           lower.find("[::1]") != std::string::npos;
}

} // namespace

bool parse_slash_send(const std::string& input,
                      std::string& target_pane,
                      std::string& body) {
    target_pane.clear();
    body.clear();

    const std::string trimmed = trim_ws_local(input);
    if (trimmed.empty() || trimmed[0] != '/') return false;

    size_t cmd_end = 0;
    while (cmd_end < trimmed.size() && !std::isspace(static_cast<unsigned char>(trimmed[cmd_end]))) {
        ++cmd_end;
    }
    const std::string cmd = to_lower_ascii(trimmed.substr(0, cmd_end));
    if (cmd_end >= trimmed.size()) return false;

    size_t pos = cmd_end;
    while (pos < trimmed.size() && std::isspace(static_cast<unsigned char>(trimmed[pos]))) {
        ++pos;
    }
    if (pos >= trimmed.size()) return false;

    if (cmd == "/broadcast") {
        const std::string msg_body = trim_ws_local(trimmed.substr(pos));
        if (msg_body.empty()) return false;
        target_pane = "*";
        body        = msg_body;
        return true;
    }

    if (cmd == "/send") {
        size_t target_end = pos;
        while (target_end < trimmed.size() &&
               !std::isspace(static_cast<unsigned char>(trimmed[target_end]))) {
            ++target_end;
        }
        std::string raw_target = trimmed.substr(pos, target_end - pos);
        if (!raw_target.empty() && raw_target[0] == '@') {
            raw_target.erase(0, 1);
        }
        if (raw_target.empty()) return false;

        size_t body_pos = target_end;
        while (body_pos < trimmed.size() &&
               std::isspace(static_cast<unsigned char>(trimmed[body_pos]))) {
            ++body_pos;
        }
        if (body_pos >= trimmed.size()) return false;

        const std::string msg_body = trim_ws_local(trimmed.substr(body_pos));
        if (msg_body.empty()) return false;

        target_pane = std::move(raw_target);
        body        = msg_body;
        return true;
    }

    return false;
}

bool AgentBus::is_unread_for_pane(const StoredEntry& entry, const std::string& pane_id) {
    if (pane_id.empty()) return false;
    if (is_broadcast_target(entry.msg.to_pane)) {
        if (entry.msg.from_pane == pane_id) return false;
        return entry.delivered_panes.find(pane_id) == entry.delivered_panes.end();
    }
    if (entry.msg.to_pane == pane_id) {
        return !entry.msg.delivered;
    }
    return false;
}

uint64_t AgentBus::send(const std::string& from_pane,
                        const std::string& to_pane,
                        const std::string& topic,
                        const std::string& body) {
    std::lock_guard<std::mutex> lk(mu_);
    StoredEntry entry;
    entry.msg.id           = next_id_++;
    entry.msg.from_pane    = from_pane;
    entry.msg.to_pane      = to_pane;
    entry.msg.topic        = topic;
    entry.msg.body         = body;
    entry.msg.timestamp_ms = now_epoch_ms();
    entry.msg.delivered    = false;

    const uint64_t id = entry.msg.id;
    if (ring_.size() >= capacity_) {
        ring_.pop_front();
    }
    ring_.push_back(std::move(entry));
    return id;
}

std::vector<BusMessage> AgentBus::poll_inbox(const std::string& pane_id, bool mark_delivered) {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<BusMessage> out;
    if (pane_id.empty()) return out;

    for (auto& entry : ring_) {
        if (!is_unread_for_pane(entry, pane_id)) continue;
        BusMessage copy = entry.msg;
        if (mark_delivered) {
            if (is_broadcast_target(entry.msg.to_pane)) {
                entry.delivered_panes.insert(pane_id);
            }
            entry.msg.delivered = true;
            copy.delivered      = true;
        } else {
            copy.delivered = false;
        }
        out.push_back(std::move(copy));
    }
    return out;
}

std::vector<BusMessage> AgentBus::history(size_t limit) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<BusMessage> out;
    if (limit == 0 || ring_.empty()) return out;

    const size_t count = std::min(limit, ring_.size());
    const size_t start = ring_.size() - count;
    out.reserve(count);
    for (size_t i = start; i < ring_.size(); ++i) {
        out.push_back(ring_[i].msg);
    }
    return out;
}

size_t AgentBus::unread_count(const std::string& pane_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (pane_id.empty()) return 0;
    size_t n = 0;
    for (const auto& entry : ring_) {
        if (is_unread_for_pane(entry, pane_id)) {
            ++n;
        }
    }
    return n;
}

size_t AgentBus::size() const {
    std::lock_guard<std::mutex> lk(mu_);
    return ring_.size();
}

void AgentBus::clear() {
    std::lock_guard<std::mutex> lk(mu_);
    ring_.clear();
}

std::string model_family_of(const AccountProfile& p) {
    const std::string model = to_lower_ascii(p.model);

    if (!model.empty()) {
        if (model.find("claude") != std::string::npos ||
            model.find("anthropic") != std::string::npos) {
            return "anthropic";
        }
        if (model.find("gemini") != std::string::npos ||
            model.find("gemma") != std::string::npos ||
            model.find("google") != std::string::npos) {
            return "google";
        }
        if (model.find("deepseek") != std::string::npos) {
            return "deepseek";
        }
        if (model.find("qwen") != std::string::npos ||
            model.find("qwq") != std::string::npos) {
            return "qwen";
        }
        if (model.find("meta-llama") != std::string::npos ||
            model.find("meta/") != std::string::npos ||
            (model.find("llama") != std::string::npos &&
             model.find("ollama") == std::string::npos)) {
            return "meta";
        }
        if (model.find("gpt") != std::string::npos ||
            model.find("openai") != std::string::npos ||
            model.find("codex") != std::string::npos ||
            model.find("chatgpt") != std::string::npos ||
            contains_word_prefix(model, "o1") ||
            contains_word_prefix(model, "o3") ||
            contains_word_prefix(model, "o4")) {
            return "openai";
        }
        if (model == "local-slm" || model == "local" ||
            starts_with(model, "local-") ||
            starts_with(model, "local/")) {
            return "local";
        }
    }

    switch (p.kind) {
        case ProfileKind::ClaudeCli:
            return "anthropic";
        case ProfileKind::AgyCli:
        case ProfileKind::GoogleAIStudio:
            return "google";
        case ProfileKind::CodexCli:
            return "openai";
        case ProfileKind::WarpGrid:
            return "local";
        case ProfileKind::OpenAICompat: {
            if (is_loopback_endpoint(p.endpoint)) {
                return "local";
            }
            const std::string ep = to_lower_ascii(p.endpoint);
            if (ep.find("api.openai.com") != std::string::npos) {
                return "openai";
            }
            if (ep.find("anthropic.com") != std::string::npos) {
                return "anthropic";
            }
            if (ep.find("googleapis.com") != std::string::npos) {
                return "google";
            }
            if (ep.find("deepseek.com") != std::string::npos) {
                return "deepseek";
            }
            if (model.empty()) {
                return "openai";
            }
            return "other";
        }
        case ProfileKind::OpenRouter:
        case ProfileKind::DeepInfra:
        case ProfileKind::Mock:
            break;
    }

    const std::string id = to_lower_ascii(p.id);
    if (id.find("claude") != std::string::npos || id.find("anthropic") != std::string::npos) {
        return "anthropic";
    }
    if (id.find("gemini") != std::string::npos || id.find("google") != std::string::npos) {
        return "google";
    }
    if (id.find("openai") != std::string::npos || id.find("codex") != std::string::npos ||
        id.find("gpt") != std::string::npos) {
        return "openai";
    }
    if (id.find("deepseek") != std::string::npos) {
        return "deepseek";
    }
    if (id.find("qwen") != std::string::npos) {
        return "qwen";
    }
    if (id.find("llama") != std::string::npos || id.find("meta") != std::string::npos) {
        return "meta";
    }
    if (to_lower_ascii(p.category) == "local") {
        return "local";
    }

    return "other";
}

std::optional<AccountProfile> select_cross_family_reviewer(
    const AccountProfile& author,
    const std::vector<AccountProfile>& candidates) {
    const std::string author_family = model_family_of(author);

    std::optional<AccountProfile> mock_fallback;
    for (const auto& c : candidates) {
        if (!c.detected_ready) continue;
        if (!author.id.empty() && c.id == author.id) continue;
        const std::string cand_family = model_family_of(c);
        if (cand_family == author_family) continue;

        if (c.kind == ProfileKind::Mock) {
            if (!mock_fallback.has_value()) {
                mock_fallback = c;
            }
            continue;
        }
        return c;
    }
    return mock_fallback;
}

std::string build_blind_review_prompt(const std::string& git_diff,
                                      const std::vector<std::string>& changed_files,
                                      const std::string& acceptance_criteria) {
    std::ostringstream oss;
    oss << "# Independent Blind Code Review\n\n"
        << "Review the changes below strictly from the evidence in the diff, changed file list, "
        << "and acceptance criteria. No author commentary is provided.\n"
        << "Classify findings by severity (Critical, High, Medium, Low) and cite exact file paths "
        << "and line/hunk locations.\n\n";

    if (!acceptance_criteria.empty()) {
        oss << "## Acceptance Criteria\n"
            << acceptance_criteria << "\n\n";
    }

    oss << "## Changed Files\n";
    if (changed_files.empty()) {
        oss << "- (none listed)\n";
    } else {
        for (const auto& f : changed_files) {
            oss << "- " << f << "\n";
        }
    }
    oss << "\n## Git Diff\n```diff\n"
        << git_diff;
    if (!git_diff.empty() && git_diff.back() != '\n') {
        oss << "\n";
    }
    oss << "```\n";
    return oss.str();
}

GovernanceDecision check_role_tool_permission(AgentRoleKind role,
                                              const std::string& tool_name) {
    const std::string norm = to_lower_ascii(trim_ws_local(tool_name));
    if (norm.empty()) {
        return GovernanceDecision{false, "tool name is empty", false};
    }

    if (role == AgentRoleKind::Full || role == AgentRoleKind::Coder) {
        return GovernanceDecision{true, "", false};
    }

    if (norm == "edit_file" || norm == "write_file" || norm == "create_file" ||
        norm == "delete_file" || norm == "remove_file" || norm == "rename_file" ||
        norm == "move_file" || norm == "patch_file" || norm == "apply_patch" ||
        norm == "apply_diff" || norm == "run_command" || norm == "bash" ||
        norm == "shell" || norm == "exec" || norm == "execute" || norm == "terminal" ||
        norm == "git_commit" || norm == "git_push" || norm == "git_reset" ||
        norm == "git_checkout" || norm == "git_merge" || norm == "git_rebase" ||
        norm == "git_apply" ||
        starts_with(norm, "write_") ||
        starts_with(norm, "edit_") ||
        starts_with(norm, "delete_") ||
        starts_with(norm, "remove_") ||
        starts_with(norm, "create_") ||
        starts_with(norm, "mutate_") ||
        starts_with(norm, "apply_") ||
        starts_with(norm, "exec_") ||
        starts_with(norm, "run_")) {
        return GovernanceDecision{
            false,
            std::string("role '") + agent_role_name(role) + "' blocks mutating tool '" + tool_name + "'",
            false};
    }

    if (norm == "read_file" || norm == "view_file" || norm == "grep_search" ||
        norm == "list_files" || norm == "find_files" || norm == "glob" ||
        norm == "search" || norm == "git_diff" || norm == "git_status" ||
        norm == "git_log" || norm == "git_show" || norm == "diff" ||
        norm == "inspect" || norm == "stat" ||
        starts_with(norm, "read_") ||
        starts_with(norm, "list_") ||
        starts_with(norm, "get_") ||
        starts_with(norm, "search_") ||
        starts_with(norm, "grep_") ||
        starts_with(norm, "find_") ||
        starts_with(norm, "view_") ||
        starts_with(norm, "show_") ||
        starts_with(norm, "diff_") ||
        starts_with(norm, "inspect_") ||
        starts_with(norm, "query_")) {
        return GovernanceDecision{true, "", false};
    }

    return GovernanceDecision{
        false,
        std::string("role '") + agent_role_name(role) + "' does not allow tool '" + tool_name + "'",
        false};
}

GovernanceDecision check_budget_governance(const SpaceGovernance& gov,
                                           uint64_t current_weighted_spend) {
    if (gov.weighted_budget_cap == 0) {
        return GovernanceDecision{true, "", false};
    }

    const long double pct =
        (static_cast<long double>(current_weighted_spend) * 100.0L) /
        static_cast<long double>(gov.weighted_budget_cap);

    if (current_weighted_spend >= gov.weighted_budget_cap) {
        if (gov.hard_stop_on_cap) {
            return GovernanceDecision{
                false,
                "weighted budget cap reached (" + std::to_string(current_weighted_spend) + "/" +
                    std::to_string(gov.weighted_budget_cap) + "); hard stop enforced",
                false};
        }
        return GovernanceDecision{
            true,
            "weighted budget cap reached (" + std::to_string(current_weighted_spend) + "/" +
                std::to_string(gov.weighted_budget_cap) + "); soft warning",
            true};
    }

    if (pct >= 80.0L) {
        const int pct_int = static_cast<int>(pct);
        return GovernanceDecision{
            true,
            "weighted budget at " + std::to_string(pct_int) + "% of cap (" +
                std::to_string(current_weighted_spend) + "/" +
                std::to_string(gov.weighted_budget_cap) + "); approaching limit",
            true};
    }

    return GovernanceDecision{true, "", false};
}

} // namespace wh
