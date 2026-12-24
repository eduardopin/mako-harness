#pragma once

#include "provider.hpp"

#include <memory>

namespace wh {

// Only streaming chat is eligible. Status checks and auxiliary calls stay on the primary.
class FailoverProvider final : public LlmProvider {
public:
    struct Fallback {
        std::string endpoint;
        std::shared_ptr<LlmProvider> provider;
    };

    FailoverProvider(std::shared_ptr<LlmProvider> primary, std::vector<Fallback> fallbacks);
    static std::shared_ptr<LlmProvider> configured(std::shared_ptr<LlmProvider> primary,
                                                   const HarnessConfig& cfg);

    bool stream_chat(const std::vector<Message>& messages,
                     const std::vector<std::pair<std::string, std::string>>& schemas,
                     const HarnessConfig& cfg, const std::function<void(const ProviderChunk&)>& emit,
                     std::string& error) override;
    bool stream_chat_with_options(const std::vector<Message>& messages,
                     const std::vector<std::pair<std::string, std::string>>& schemas,
                     const HarnessConfig& cfg, const CompletionOptions& opts,
                     const std::function<void(const ProviderChunk&)>& emit, std::string& error) override;
    std::string complete_smol(const std::string& prompt, const HarnessConfig& cfg,
                              std::string& error) override;
    bool poll_status(const HarnessConfig& cfg, std::string& json) override;

private:
    std::shared_ptr<LlmProvider> primary_;
    std::vector<Fallback> fallbacks_;
};

} // namespace wh
