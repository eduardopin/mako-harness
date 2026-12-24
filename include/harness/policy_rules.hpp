#pragma once

#include "types.hpp"

namespace wh {

// Allow means "no additional restriction". The caller must still run all existing gates.
enum class PolicyDecision { Allow, Ask, Deny };

class PolicyRulesEngine {
    PolicyRules rules_;
    std::string workspace_;

public:
    PolicyRulesEngine() = default;
    explicit PolicyRulesEngine(const HarnessConfig& cfg)
        : rules_(cfg.policy), workspace_(cfg.workspace_dir) {}
    void set_workspace_dir(const std::string& dir) { workspace_ = dir; }
    bool has_path_ask() const { return !rules_.path_ask.empty(); }
    PolicyDecision evaluate(const std::string& tool_name, const std::string& target_path,
                            const std::string& shell_cmd) const;
};

} // namespace wh
