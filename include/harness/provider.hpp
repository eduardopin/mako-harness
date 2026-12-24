#pragma once
// LLM provider abstraction: OpenAI-compatible / WarpGrid SSE streaming + MockProvider.
// Pure C++20, zero external dependencies, zero TTY/UI dependencies.

#include "http_client.hpp"
#include "json.hpp"
#include "multimodal.hpp"
#include "types.hpp"

#include <chrono>
#include <deque>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace wh {

std::optional<double> provider_billed_usd(const Json& usage);

struct CompletionOptions {
    bool        cache_write = true;          // false on auxiliary/smol calls so summaries never evict hot KV prefix
    std::string priority    = "interactive"; // "interactive" | "background"
    std::string slot_hint;                   // optional WarpGrid slot hint
    std::string cache_key;                   // optional cache routing key (e.g. frozen prefix SHA-256)
    float       dry_multiplier = -1.0f;      // <0 = provider default (0.0 for code-safe WarpGrid); >0 = explicit DRY (allowed_length=12)
    int         thinking_budget = 0;         // >0 = explicit thinking token budget for WarpGrid
    int         reserve_answer_tokens = 0;   // >0 = reserve completion tokens for final answer/tool calls
    std::string tool_choice;                 // optional OpenAI-compat tool_choice ("auto" | "required")

    // Request-local only. Keep provisional SSE calls separate from the authoritative final batch.
    std::function<void(size_t, const ToolCall&)> on_tool_call_ready;
    std::function<void(const std::string&)> on_log;
    std::function<void(const std::string&)> on_failover;
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();

    static CompletionOptions background_no_cache_write(const std::string& slot_hint = "",
                                                       const std::string& cache_key = "") {
        CompletionOptions opts;
        opts.cache_write = false;
        opts.priority    = "background";
        opts.slot_hint   = slot_hint;
        opts.cache_key   = cache_key;
        return opts;
    }
};

class LlmProvider {
public:
    virtual ~LlmProvider() = default;

    virtual bool stream_chat(
        const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const HarnessConfig& cfg,
        const std::function<void(const ProviderChunk&)>& on_chunk,
        std::string& err_out) = 0;

    virtual bool stream_chat_with_options(
        const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const HarnessConfig& cfg,
        const CompletionOptions& opts,
        const std::function<void(const ProviderChunk&)>& on_chunk,
        std::string& err_out) {
        (void)opts;
        return stream_chat(messages, tool_schemas_json, cfg, on_chunk, err_out);
    }

    virtual std::string complete_smol(
        const std::string& prompt,
        const HarnessConfig& cfg,
        std::string& err_out) = 0;

    virtual bool poll_status(const HarnessConfig& cfg, std::string& status_json_out) {
        (void)cfg;
        (void)status_json_out;
        return false;
    }
};

class OpenAICompatProvider : public LlmProvider {
public:
    static std::string chat_completions_url(const std::string& endpoint);
    static std::string status_url(const std::string& endpoint);

    static Json build_chat_request_json(
        const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const HarnessConfig& cfg,
        bool stream,
        const CompletionOptions& opts = {});

    static Json build_smol_request_json(
        const std::string& prompt,
        const HarnessConfig& cfg,
        const CompletionOptions& opts = CompletionOptions::background_no_cache_write());

    bool stream_chat_with_options(
        const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const HarnessConfig& cfg,
        const CompletionOptions& opts,
        const std::function<void(const ProviderChunk&)>& on_chunk,
        std::string& err_out);

    bool stream_chat(
        const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const HarnessConfig& cfg,
        const std::function<void(const ProviderChunk&)>& on_chunk,
        std::string& err_out) override;

    std::string complete_smol(
        const std::string& prompt,
        const HarnessConfig& cfg,
        std::string& err_out) override;

    bool poll_status(const HarnessConfig& cfg, std::string& status_json_out) override;
};

class WarpGridProvider : public OpenAICompatProvider {
    CompletionOptions default_opts_;

public:
    WarpGridProvider() = default;
    explicit WarpGridProvider(CompletionOptions default_opts)
        : default_opts_(std::move(default_opts)) {}

    const CompletionOptions& default_options() const { return default_opts_; }
    void set_default_options(CompletionOptions opts) { default_opts_ = std::move(opts); }

    bool stream_chat(
        const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const HarnessConfig& cfg,
        const std::function<void(const ProviderChunk&)>& on_chunk,
        std::string& err_out) override;

    std::string complete_smol(
        const std::string& prompt,
        const HarnessConfig& cfg,
        std::string& err_out) override;
};

class MockProvider : public LlmProvider {
public:
    struct ScriptedResponse {
        std::string           content;
        std::string           reasoning;
        std::vector<ToolCall> tool_calls;
        std::string           finish_reason = "stop";
        UsageStats            usage;
        size_t                chunk_size = 16;
        std::string           error; // non-empty => stream_chat fails with this err_out
    };

private:
    std::deque<ScriptedResponse>        queue_;
    std::deque<std::string>             smol_queue_;
    std::string                         default_smol_ = "Deterministic handoff summary: continue pending plan steps.";
    std::string                         status_json_;
    std::vector<std::vector<Message>>   recorded_requests_;

public:
    void enqueue(ScriptedResponse resp) { queue_.push_back(std::move(resp)); }

    void enqueue_text(const std::string& content,
                      const std::string& reasoning = "",
                      UsageStats usage = {},
                      size_t chunk_size = 16);

    void enqueue_tool_calls(std::vector<ToolCall> calls,
                            const std::string& content = "",
                            const std::string& reasoning = "",
                            UsageStats usage = {});

    void enqueue_error(const std::string& err) {
        ScriptedResponse r;
        r.error = err.empty() ? std::string("mock provider error") : err;
        queue_.push_back(std::move(r));
    }

    void enqueue_smol(const std::string& summary) { smol_queue_.push_back(summary); }
    void set_default_smol(const std::string& summary) { default_smol_ = summary; }
    void set_status_json(const std::string& json) { status_json_ = json; }

    size_t call_count() const { return recorded_requests_.size(); }
    const std::vector<std::vector<Message>>& recorded_requests() const { return recorded_requests_; }

    bool stream_chat(
        const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const HarnessConfig& cfg,
        const std::function<void(const ProviderChunk&)>& on_chunk,
        std::string& err_out) override;

    std::string complete_smol(
        const std::string& prompt,
        const HarnessConfig& cfg,
        std::string& err_out) override;

    bool poll_status(const HarnessConfig& cfg, std::string& status_json_out) override;
};

} // namespace wh
