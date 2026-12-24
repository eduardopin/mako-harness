#include "harness/speculative_reads.hpp"
#include "harness/agent_loop.hpp"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace wh {
namespace {
using Clock = std::chrono::steady_clock;

bool same_call(const ToolCall& a, const ToolCall& b) {
    return a.id == b.id && a.name == b.name && a.arguments_json == b.arguments_json &&
           a.thought_signature == b.thought_signature;
}

bool eligible(const ToolCall& call) {
    if (call.name != "read_file" && call.name != "read_file_hashline" && call.name != "list_files")
        return false;
    Json args;
    return Json::try_parse(call.arguments_json, args) && args.is_object();
}
} // namespace

struct SpeculativeReadPool::State {
    struct Job {
        ToolCall call;
        std::optional<ToolResult> result;
    };
    const ToolRegistry& tools;
    const SafetyPolicy policy;
    const AgentRoleKind role;
    const AgentExecutionMode mode;
    const std::atomic<bool>* cancel;
    const Clock::time_point deadline;

    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Job> jobs; // appending never invalidates a worker's reference
    size_t next = 0;
    bool closing = false;
    bool aborted = false;
    std::vector<std::jthread> workers;
    // Only the submitting thread touches these.
    bool prefix_open = true;
    bool committed = false;
    size_t consumed = 0;

    State(AgentEngine& engine, const AgentTurnCallbacks& cb)
        : tools(engine.tools()), policy(engine.policy()), role(engine.governance().role),
          mode(engine.execution_mode()), cancel(cb.cancel_flag),
          deadline(cb.budget ? cb.budget->deadline : Clock::time_point::max()) {}

    bool stopped() const {
        return (cancel && cancel->load(std::memory_order_relaxed)) || Clock::now() >= deadline;
    }

    void run() {
        for (;;) {
            std::unique_lock lock(mutex);
            wake.wait(lock, [&] { return closing || next < jobs.size(); });
            if (aborted || stopped() || next == jobs.size()) return;
            Job& job = jobs[next++];
            lock.unlock();

            // ToolRegistry enforces PolicyRulesEngine, security mode and canonical workspace
            // confinement, including path aliases. No hooks, UI, history or session state here.
            try {
                if (check_role_tool_permission(role, job.call.name).allowed)
                    job.result = tools.execute(job.call, &policy, nullptr, false, nullptr,
                                               nullptr, nullptr, mode, deadline);
            } catch (const std::exception&) {
                // A missed optimization falls back to normal execution on the agent thread.
                job.result.reset();
            }
        }
    }

    void join(bool abort) {
        {
            std::lock_guard lock(mutex);
            closing = true;
            aborted = abort;
        }
        wake.notify_all();
        workers.clear(); // jthread joins before any job storage can be released
    }

    ~State() { join(true); }
};

SpeculativeReadPool::SpeculativeReadPool(AgentEngine& engine, const AgentTurnCallbacks& cb) {
    const auto& cfg = engine.config();
    if (!cfg.speculative_reads || cb.on_approval_request || engine.hooks().has_pre_tool_hooks() ||
        !cfg.pre_tool_hook.empty() || !cfg.policy.path_ask.empty() || engine.tools().has_path_ask())
        return;
    state_ = std::make_unique<State>(engine, cb);
}

SpeculativeReadPool::~SpeculativeReadPool() = default;

void SpeculativeReadPool::submit(size_t index, const ToolCall& call) {
    if (!state_ || !state_->prefix_open || state_->committed || state_->stopped()) return;
    auto& s = *state_;
    // A provider can preview and later re-emit the same call in its final batch.
    if (index < s.jobs.size()) {
        if (!same_call(s.jobs[index].call, call)) discard();
        return;
    }
    if (index != s.jobs.size() || !eligible(call)) {
        s.prefix_open = false;
        return;
    }
    std::unique_lock lock(s.mutex);
    s.jobs.push_back({call, std::nullopt});
    if (s.workers.size() < 4) {
        try {
            s.workers.emplace_back([&s] { s.run(); });
        } catch (const std::system_error&) {
            lock.unlock();
            discard();
            return;
        }
    }
    lock.unlock();
    s.wake.notify_one();
}

void SpeculativeReadPool::discard() { state_.reset(); }

void SpeculativeReadPool::finish(const std::vector<ToolCall>& final_calls) {
    if (!state_) return;
    auto& s = *state_;
    if (s.stopped() || s.jobs.size() > final_calls.size()) return discard();
    for (size_t i = 0; i < s.jobs.size(); ++i)
        if (!same_call(s.jobs[i].call, final_calls[i])) return discard();
    s.join(false);
    if (s.stopped()) return discard();
    s.committed = true;
}

std::optional<ToolResult> SpeculativeReadPool::take(size_t index, const ToolCall& call) {
    if (!state_ || !state_->committed || state_->stopped() || index != state_->consumed ||
        index >= state_->jobs.size()) return std::nullopt;
    auto& job = state_->jobs[index];
    if (!same_call(job.call, call) || !job.result) return std::nullopt;
    ++state_->consumed;
    return std::move(job.result);
}

} // namespace wh
