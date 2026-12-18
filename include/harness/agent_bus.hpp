#pragma once
// Inter-pane agent message bus, cross-family dual-author review selector,
// and Paperclip/Overseer role & budget governance for warp-harness.
// Pure C++20, zero external dependencies, zero UI / TTY dependencies.

#include "types.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace wh {

// ============================================================================
// 1. Inter-Pane Agent Message Bus (Pi Messenger / Herdr Peer Agents / WalkyTalky)
// ============================================================================

struct BusMessage {
    uint64_t    id           = 0;
    std::string from_pane;
    std::string to_pane;
    std::string topic;
    std::string body;
    int64_t     timestamp_ms = 0;
    bool        delivered    = false;
};

bool parse_slash_send(const std::string& input,
                      std::string& target_pane,
                      std::string& body);

class AgentBus {
    struct StoredEntry {
        BusMessage            msg;
        std::set<std::string> delivered_panes;
    };

    mutable std::mutex      mu_;
    std::deque<StoredEntry> ring_;
    uint64_t                next_id_ = 1;
    size_t                  capacity_;

    static bool is_unread_for_pane(const StoredEntry& entry, const std::string& pane_id);

public:
    static constexpr size_t kMaxMessages = 500;

    explicit AgentBus(size_t capacity = kMaxMessages)
        : capacity_(capacity == 0 ? kMaxMessages : capacity) {}

    uint64_t send(const std::string& from_pane,
                  const std::string& to_pane,
                  const std::string& topic,
                  const std::string& body);

    std::vector<BusMessage> poll_inbox(const std::string& pane_id, bool mark_delivered = true);
    std::vector<BusMessage> history(size_t limit = 50) const;
    size_t unread_count(const std::string& pane_id) const;
    size_t size() const;
    size_t capacity() const { return capacity_; }
    void clear();

    static bool parse_slash_send(const std::string& input,
                                 std::string& target_pane,
                                 std::string& body) {
        return wh::parse_slash_send(input, target_pane, body);
    }
};

// ============================================================================
// 2. Cross-Family Dual-Author Review Selector (Dual Author pattern)
// ============================================================================

std::string model_family_of(const AccountProfile& p);

std::optional<AccountProfile> select_cross_family_reviewer(
    const AccountProfile& author,
    const std::vector<AccountProfile>& candidates);

std::string build_blind_review_prompt(const std::string& git_diff,
                                      const std::vector<std::string>& changed_files,
                                      const std::string& acceptance_criteria = "");

// ============================================================================
// 3. Paperclip Budget & Pi Overseer Role Governance
// ============================================================================

enum class AgentRoleKind : uint8_t {
    Full      = 0,
    Architect = 1,
    Coder     = 2,
    Reviewer  = 3,
    ReadOnly  = 4
};

inline const char* agent_role_name(AgentRoleKind role) {
    switch (role) {
        case AgentRoleKind::Full:      return "full";
        case AgentRoleKind::Architect: return "architect";
        case AgentRoleKind::Coder:     return "coder";
        case AgentRoleKind::Reviewer:  return "reviewer";
        case AgentRoleKind::ReadOnly:  return "read-only";
    }
    return "full";
}

struct SpaceGovernance {
    AgentRoleKind role                = AgentRoleKind::Full;
    uint64_t      weighted_budget_cap = 0; // 0 = unlimited
    bool          hard_stop_on_cap    = false;
};

struct GovernanceDecision {
    bool        allowed      = true;
    std::string reason;
    bool        warning_only = false;
};

GovernanceDecision check_role_tool_permission(AgentRoleKind role,
                                              const std::string& tool_name);

GovernanceDecision check_budget_governance(const SpaceGovernance& gov,
                                           uint64_t current_weighted_spend);

} // namespace wh
