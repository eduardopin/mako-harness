#pragma once
// MAKO Nativo Puro (Decision 5B) — Direct-API LlmProvider implementations:
//   - AnthropicNativeProvider          (https://api.anthropic.com/v1/messages, cache_control: ephemeral)
//   - OpenAIResponsesNativeProvider    (https://api.openai.com/v1/responses, prompt_cache_key + store: false)
//   - GoogleVertexGeminiNativeProvider (Gemini API via x-goog-api-key OR official Google Vertex AI SSO/ADC Bearer)
//   - GoogleAIStudioProvider           (OpenAI-compatible HTTP/HTTPS SSE via curl -K -)
//   - OpenRouterProvider               (OpenRouter HTTP/HTTPS SSE via curl -K -)
//   - DeepInfraProvider                (DeepInfra HTTP/HTTPS SSE via curl -K -)
//   - RejectedLegacyCliProvider        (honest diagnostic rejection for removed hidden CLI masquerade kinds)
//   - create_provider_for_profile(AccountProfile) factory
// Pure C++20, zero external library dependencies, zero shell injection, zero hidden CLI masquerading.

#include "json.hpp"
#include "profiles.hpp"
#include "provider.hpp"
#include "types.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <poll.h>
#endif

namespace wh {

struct SubprocessResult {
    int         exit_code = -1;
    bool        spawned   = false;
    bool        timed_out = false;
    std::string stderr_output;
    std::string error;
};

// Splits whitespace-separated CLI arguments with basic single/double quote support.
// Never invokes a shell.
std::vector<std::string> split_cli_args(const std::string& args_str);

// Runs an executable directly without a shell, applies IsolatedEnv to the child only,
// writes optional stdin_data, and streams stdout lines incrementally to on_stdout_line.
// Used strictly for curl -K - HTTPS transport and documented Google ADC token retrieval.
SubprocessResult run_subprocess_streaming(
    const std::string& executable,
    const std::vector<std::string>& args,
    const IsolatedEnv& env,
    const std::string& stdin_data,
    const std::function<bool(const std::string& line)>& on_stdout_line,
    int timeout_ms = 300000);

// Returns an honest, actionable diagnostic error for removed hidden CLI masquerade kinds
// (ProfileKind::ClaudeCli / AgyCli / CodexCli).
std::string legacy_cli_masquerade_error(const AccountProfile& profile);

namespace cli_detail {

std::string escape_curl_config_value(const std::string& s);

bool parse_usage_json(const Json& u, UsageStats& out, bool anthropic_additive);

bool parse_openai_sse_data_line(
    const std::string& data_line,
    std::map<int, ToolCall>& pending_calls,
    bool& emitted_done,
    const std::function<void(const ProviderChunk&)>& on_chunk);

bool is_https_url(const std::string& url);

std::string normalize_cloud_chat_url(const std::string& ep, const char* default_ep);

std::string build_cloud_curl_config(
    const std::string& url,
    const std::string& api_key,
    const std::string& json_body,
    bool sse,
    const std::vector<std::pair<std::string, std::string>>& extra_headers = {});

// Builds a curl -K - stdin config using explicit headers (no secrets in argv).
std::string build_native_curl_config(
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& json_body,
    bool sse);

// Pure POSIX HTTP/1.1 POST helpers with arbitrary custom headers (for http:// endpoints & loopback tests).
HttpResponse http_post_json_with_headers(
    const std::string& url,
    const std::string& json_body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    int timeout_ms = 60000);

bool http_post_sse_with_headers(
    const std::string& url,
    const std::string& json_body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::function<bool(const std::string& event_name, const std::string& data_line)>& on_event,
    std::string& err_out,
    int timeout_ms = 120000);

// -----------------------------------------------------------------------------
// Shared Cloud OpenAI-Compatible HTTP/HTTPS (curl -K -) Base
// -----------------------------------------------------------------------------
class CloudOpenAIProviderBase : public LlmProvider {
protected:
    AccountProfile       profile_;
    OpenAICompatProvider openai_;

    virtual const char* backend_name() const = 0;
    virtual const char* display_name() const = 0;
    virtual const char* default_endpoint() const = 0;
    virtual const char* default_model() const { return ""; }
    virtual std::vector<std::pair<std::string, std::string>> extra_curl_headers() const { return {}; }
    virtual bool omit_empty_profile_in_status() const { return false; }

    std::string resolve_key(const HarnessConfig& cfg) const;

public:
    explicit CloudOpenAIProviderBase(AccountProfile profile) : profile_(std::move(profile)) {}

    const AccountProfile& profile() const { return profile_; }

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

} // namespace cli_detail

// -----------------------------------------------------------------------------
// 0. RejectedLegacyCliProvider (Decision 5B: zero hidden CLI masquerading)
// -----------------------------------------------------------------------------
class RejectedLegacyCliProvider : public LlmProvider {
    AccountProfile profile_;
    std::string    diagnostic_error_;

public:
    explicit RejectedLegacyCliProvider(AccountProfile profile);

    const AccountProfile& profile() const { return profile_; }
    const std::string& diagnostic_error() const { return diagnostic_error_; }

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

// -----------------------------------------------------------------------------
// 1. AnthropicNativeProvider (https://api.anthropic.com/v1/messages)
// -----------------------------------------------------------------------------
struct AnthropicCacheUsage {
    uint32_t input_tokens                = 0;
    uint32_t cache_creation_input_tokens = 0;
    uint32_t cache_read_input_tokens     = 0;
    uint32_t output_tokens               = 0;
};

class AnthropicNativeProvider : public LlmProvider {
    AccountProfile      profile_;
    mutable std::mutex  mu_;
    AnthropicCacheUsage last_usage_;

    std::string resolve_key(const HarnessConfig& cfg) const;
    std::string resolve_endpoint() const;

public:
    explicit AnthropicNativeProvider(AccountProfile profile)
        : profile_(std::move(profile)) {}

    const AccountProfile& profile() const { return profile_; }

    AnthropicCacheUsage last_cache_usage() const {
        std::lock_guard<std::mutex> lk(mu_);
        return last_usage_;
    }

    static Json build_messages_request_json(
        const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const HarnessConfig& cfg,
        bool stream,
        const CompletionOptions& opts = {});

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

// -----------------------------------------------------------------------------
// 2. OpenAIResponsesNativeProvider (/v1/responses & /v1/chat/completions)
// -----------------------------------------------------------------------------
class OpenAIResponsesNativeProvider : public LlmProvider {
    AccountProfile profile_;
    bool           store_ = false; // zero-retention default

    std::string resolve_key(const HarnessConfig& cfg) const;

public:
    explicit OpenAIResponsesNativeProvider(AccountProfile profile, bool store = false)
        : profile_(std::move(profile)), store_(store) {}

    const AccountProfile& profile() const { return profile_; }
    bool store() const { return store_; }
    void set_store(bool v) { store_ = v; }

    static std::string normalize_endpoint(const std::string& ep);

    static std::string derive_prompt_cache_key(
        const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const std::string& model);

    static Json build_responses_request_json(
        const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const HarnessConfig& cfg,
        bool stream,
        bool store,
        const CompletionOptions& opts = {},
        const std::string& endpoint_hint = "");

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

// -----------------------------------------------------------------------------
// 3. GoogleVertexGeminiNativeProvider (Gemini API key OR Official Vertex AI ADC)
// -----------------------------------------------------------------------------
enum class GoogleAuthMode : uint8_t {
    Auto         = 0,
    GeminiApiKey = 1,
    VertexAIAdc  = 2
};

struct GoogleRequestSpec {
    GoogleAuthMode                                   auth_mode = GoogleAuthMode::GeminiApiKey;
    std::string                                      url;
    std::vector<std::pair<std::string, std::string>> headers;
    Json                                             body;
};

class GoogleVertexGeminiNativeProvider : public LlmProvider {
public:
    using AdcTokenProvider = std::function<std::string(std::string& err_out)>;

private:
    AccountProfile   profile_;
    GoogleAuthMode   auth_mode_ = GoogleAuthMode::Auto;
    AdcTokenProvider adc_token_provider_;

    std::string lookup_setting(const std::string& key) const;
    std::string resolve_api_key(const HarnessConfig& cfg) const;

public:
    explicit GoogleVertexGeminiNativeProvider(
        AccountProfile profile,
        GoogleAuthMode auth_mode = GoogleAuthMode::Auto,
        AdcTokenProvider adc_token_provider = {})
        : profile_(std::move(profile)),
          auth_mode_(auth_mode),
          adc_token_provider_(std::move(adc_token_provider)) {}

    const AccountProfile& profile() const { return profile_; }
    GoogleAuthMode configured_auth_mode() const { return auth_mode_; }

    GoogleAuthMode resolve_auth_mode(const HarnessConfig& cfg) const;

    static std::string resolve_official_adc_access_token(
        const AccountProfile& profile,
        std::string& err_out);

    static Json build_generate_content_request_json(
        const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const HarnessConfig& cfg,
        const CompletionOptions& opts = {});

    bool build_request_spec(
        const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
        const HarnessConfig& cfg,
        bool stream,
        const CompletionOptions& opts,
        GoogleRequestSpec& spec_out,
        std::string& err_out) const;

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

// -----------------------------------------------------------------------------
// 4. GoogleAIStudioProvider (OpenAI-compatible endpoint, HTTP direct / HTTPS curl -K -)
// -----------------------------------------------------------------------------
class GoogleAIStudioProvider : public cli_detail::CloudOpenAIProviderBase {
protected:
    const char* backend_name() const override { return "google-aistudio"; }
    const char* display_name() const override { return "Google AI Studio"; }
    const char* default_endpoint() const override { return kDefaultGoogleAIStudioEndpoint; }
    bool omit_empty_profile_in_status() const override { return true; }

public:
    explicit GoogleAIStudioProvider(AccountProfile profile)
        : CloudOpenAIProviderBase(std::move(profile)) {}
};

// -----------------------------------------------------------------------------
// 5. OpenRouterProvider (OpenRouter API, HTTP direct / HTTPS curl -K -)
// -----------------------------------------------------------------------------
class OpenRouterProvider : public cli_detail::CloudOpenAIProviderBase {
protected:
    const char* backend_name() const override { return "openrouter"; }
    const char* display_name() const override { return "OpenRouter"; }
    const char* default_endpoint() const override { return kDefaultOpenRouterEndpoint; }
    const char* default_model() const override { return kDefaultOpenRouterModel; }
    std::vector<std::pair<std::string, std::string>> extra_curl_headers() const override;

public:
    explicit OpenRouterProvider(AccountProfile profile)
        : CloudOpenAIProviderBase(std::move(profile)) {}
};

// -----------------------------------------------------------------------------
// 6. DeepInfraProvider (DeepInfra OpenAI-compatible API, HTTP direct / HTTPS curl -K -)
// -----------------------------------------------------------------------------
class DeepInfraProvider : public cli_detail::CloudOpenAIProviderBase {
protected:
    const char* backend_name() const override { return "deepinfra"; }
    const char* display_name() const override { return "DeepInfra"; }
    const char* default_endpoint() const override { return kDefaultDeepInfraEndpoint; }
    const char* default_model() const override { return kDefaultDeepInfraModel; }

public:
    explicit DeepInfraProvider(AccountProfile profile)
        : CloudOpenAIProviderBase(std::move(profile)) {}
};

// -----------------------------------------------------------------------------
// Provider Factory for ALL ProfileKind values (MAKO Nativo Puro)
// -----------------------------------------------------------------------------
std::shared_ptr<LlmProvider> create_provider_for_profile(const AccountProfile& profile);

} // namespace wh
