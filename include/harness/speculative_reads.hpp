#pragma once

#include "types.hpp"

#include <memory>

namespace wh {
class AgentEngine;
struct AgentTurnCallbacks;

// One instance per streaming request. Only the stream/agent thread may submit or
// consume calls. Destruction without a clean finish cancels the queue and joins.
class SpeculativeReadPool {
public:
    SpeculativeReadPool(AgentEngine& engine, const AgentTurnCallbacks& cb);
    ~SpeculativeReadPool();
    bool enabled() const { return state_ != nullptr; }
    void submit(size_t index, const ToolCall& call);
    void discard();
    void finish(const std::vector<ToolCall>& final_calls);
    std::optional<ToolResult> take(size_t index, const ToolCall& call);

private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace wh
