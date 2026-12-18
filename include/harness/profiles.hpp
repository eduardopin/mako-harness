#pragma once
// Multi-Account Profile Manager & Process Environment Isolation for warp-harness.
// Pure C++20, zero external dependencies, zero TTY/UI dependencies.

#include "config.hpp"
#include "json.hpp"
#include "types.hpp"

#include <cstddef>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace wh {

inline constexpr const char* kDefaultGoogleAIStudioEndpoint =
    "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions";
inline constexpr const char* kDefaultGoogleGeminiNativeEndpoint =
    "https://generativelanguage.googleapis.com/v1beta";
inline constexpr const char* kDefaultAnthropicEndpoint =
    "https://api.anthropic.com/v1/messages";
inline constexpr const char* kDefaultAnthropicVersion =
    "2023-06-01";
inline constexpr const char* kDefaultOpenAIResponsesEndpoint =
    "https://api.openai.com/v1/responses";
inline constexpr const char* kDefaultVertexAILocation =
    "us-central1";
inline constexpr const char* kDefaultOpenRouterEndpoint =
    "https://openrouter.ai/api/v1/chat/completions";
inline constexpr const char* kDefaultDeepInfraEndpoint =
    "https://api.deepinfra.com/v1/openai/chat/completions";

inline constexpr const char* kDefaultAnthropicModel =
    "claude-sonnet-4-6";
inline constexpr const char* kDefaultOpenAIModel =
    "gpt-5.4";
inline constexpr const char* kDefaultVertexGeminiModel =
    "gemini-2.5-pro";
inline constexpr const char* kDefaultOpenRouterModel =
    "anthropic/claude-sonnet-4";
inline constexpr const char* kDefaultDeepInfraModel =
    "deepseek-ai/DeepSeek-V3";

struct IsolatedEnv {
    std::map<std::string, std::string> set_vars;
    std::vector<std::string>           unset_vars;
};

bool is_legacy_cli_profile_kind(ProfileKind kind);
bool is_anthropic_native_profile(const AccountProfile& p);
bool is_openai_responses_native_profile(const AccountProfile& p);
bool is_vertex_gemini_native_profile(const AccountProfile& p);

std::string expand_home_dir(const std::string& path);
std::string mask_secret(const std::string& key);
std::string mask_profile_secret(const AccountProfile& p);
std::string resolve_profile_api_key(const AccountProfile& p);
bool is_dangerous_env_override_key(const std::string& key);
IsolatedEnv build_isolated_env(const AccountProfile& p);
HarnessConfig apply_profile_to_config(const HarnessConfig& base, const AccountProfile& p);
std::string serialize_profiles_toml(const std::vector<AccountProfile>& profiles,
                                    const std::string& default_profile_id = "");

class ProfileManager {
    mutable std::mutex                     mu_;
    std::map<std::string, AccountProfile>  profiles_;
    std::vector<std::string>               order_;
    std::string                            default_profile_id_;
    std::map<std::string, std::string>     space_bindings_;
    std::map<std::string, std::string>     pane_bindings_;
    bool                                   has_custom_profiles_ = false;
    bool                                   using_bare_fallback_ = true;

    static AccountProfile make_fallback_profile(const HarnessConfig* cfg = nullptr);
    void add_or_update_locked(AccountProfile p);
    void ensure_fallback_locked(const HarnessConfig* cfg = nullptr);

public:
    ProfileManager();
    explicit ProfileManager(const HarnessConfig& cfg);

    void load_from_config(const HarnessConfig& cfg);
    void add_or_update(AccountProfile p);
    bool remove(const std::string& id);
    bool has_custom_profiles() const;

    size_t merge_discovered_profiles(const std::vector<AccountProfile>& discovered,
                                     const std::string& recommended_default = "",
                                     bool apply_single_default = true);

    const AccountProfile* get(const std::string& id) const;
    std::vector<AccountProfile> list() const;
    std::string default_profile_id() const;
    bool set_default(const std::string& id);

    void bind_space(const std::string& space_id, const std::string& profile_id);
    void bind_pane(const std::string& pane_id, const std::string& profile_id);
    void unbind_space(const std::string& space_id);
    void unbind_pane(const std::string& pane_id);

    std::string bound_profile_for_space(const std::string& space_id) const;
    std::string bound_profile_for_pane(const std::string& pane_id) const;

    AccountProfile resolve_for_pane(const std::string& space_id, const std::string& pane_id) const;
    std::string cycle_profile_id(const std::string& current_id) const;

    static IsolatedEnv build_isolated_env(const AccountProfile& p) {
        return wh::build_isolated_env(p);
    }

    static HarnessConfig apply_profile_to_config(const HarnessConfig& base, const AccountProfile& p) {
        return wh::apply_profile_to_config(base, p);
    }

    static std::string mask_secret(const std::string& key) {
        return wh::mask_secret(key);
    }

    static std::string mask_profile_secret(const AccountProfile& p) {
        return wh::mask_profile_secret(p);
    }

    static std::string resolve_api_key(const AccountProfile& p) {
        return wh::resolve_profile_api_key(p);
    }

    static std::string expand_home(const std::string& path) {
        return wh::expand_home_dir(path);
    }
};

} // namespace wh
