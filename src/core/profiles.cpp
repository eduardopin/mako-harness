#include "harness/profiles.hpp"

#include <algorithm>
#include <cstdlib>
#include <sstream>
#include <utility>

namespace wh {

namespace {

std::string to_lower_ascii_str(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string env_override_value(const AccountProfile& p, const std::string& key) {
    auto it = p.env_overrides.find(key);
    return (it == p.env_overrides.end()) ? std::string{} : it->second;
}

} // namespace

bool is_legacy_cli_profile_kind(ProfileKind kind) {
    return kind == ProfileKind::ClaudeCli ||
           kind == ProfileKind::AgyCli ||
           kind == ProfileKind::CodexCli;
}

bool is_anthropic_native_profile(const AccountProfile& p) {
    if (is_legacy_cli_profile_kind(p.kind)) return false;
    if (p.kind == ProfileKind::OpenRouter || p.kind == ProfileKind::DeepInfra ||
        p.kind == ProfileKind::Mock || p.kind == ProfileKind::WarpGrid) {
        return false;
    }
    const std::string tag = to_lower_ascii_str(env_override_value(p, "MAKO_NATIVE_PROVIDER"));
    if (tag == "anthropic" || tag == "anthropic-native") return true;
    const std::string ep = to_lower_ascii_str(p.endpoint);
    if (ep.find("api.anthropic.com") != std::string::npos) return true;
    if (ep.size() >= 12 && ep.compare(ep.size() - 12, 12, "/v1/messages") == 0) return true;
    if (p.api_key_env == "ANTHROPIC_API_KEY") return true;
    return p.id == "nuvem-anthropic" || p.id == "anthropic-native";
}

bool is_openai_responses_native_profile(const AccountProfile& p) {
    if (is_legacy_cli_profile_kind(p.kind)) return false;
    if (p.kind == ProfileKind::OpenRouter || p.kind == ProfileKind::DeepInfra ||
        p.kind == ProfileKind::Mock || p.kind == ProfileKind::WarpGrid ||
        p.kind == ProfileKind::GoogleAIStudio) {
        return false;
    }
    const std::string tag = to_lower_ascii_str(env_override_value(p, "MAKO_NATIVE_PROVIDER"));
    if (tag == "openai-responses" || tag == "openai-native") return true;
    const std::string ep = to_lower_ascii_str(p.endpoint);
    if (ep.find("api.openai.com") != std::string::npos) return true;
    if (ep.find("/v1/responses") != std::string::npos) return true;
    if (p.api_key_env == "OPENAI_API_KEY") return true;
    return p.id == "nuvem-openai" || p.id == "openai-native";
}

bool is_vertex_gemini_native_profile(const AccountProfile& p) {
    if (is_legacy_cli_profile_kind(p.kind)) return false;
    if (p.kind == ProfileKind::OpenRouter || p.kind == ProfileKind::DeepInfra ||
        p.kind == ProfileKind::Mock || p.kind == ProfileKind::WarpGrid) {
        return false;
    }
    const std::string tag = to_lower_ascii_str(env_override_value(p, "MAKO_NATIVE_PROVIDER"));
    if (tag == "vertex-gemini" || tag == "google-vertex" || tag == "gemini-native") return true;
    const std::string ep = to_lower_ascii_str(p.endpoint);
    if (ep.find("aiplatform.googleapis.com") != std::string::npos) return true;
    if (ep.find(":streamgeneratecontent") != std::string::npos ||
        ep.find(":generatecontent") != std::string::npos) {
        return true;
    }
    if (!env_override_value(p, "GOOGLE_CLOUD_PROJECT").empty() ||
        !env_override_value(p, "VERTEX_PROJECT").empty()) {
        return true;
    }
    return p.id == "nuvem-vertex" || p.id == "nuvem-vertex-gemini" || p.id == "google-vertex";
}

std::string expand_home_dir(const std::string& path) {
    if (path.empty() || path[0] != '~') return path;
    if (path.size() > 1 && path[1] != '/' && path[1] != '\\') return path;
    const char* home = std::getenv("HOME");
#ifdef _WIN32
    if (!home || !*home) home = std::getenv("USERPROFILE");
#endif
    if (!home || !*home) return path;
    std::string h(home);
    while (h.size() > 1 && (h.back() == '/' || h.back() == '\\')) h.pop_back();
    if (path.size() == 1) return h;
    return h + path.substr(1);
}

std::string mask_secret(const std::string& key) {
    if (key.empty()) return "";
    if (key.size() >= 6 && key.rfind("<env:", 0) == 0 && key.back() == '>') {
        return key;
    }
    if (key.size() > 4 && key.rfind("env:", 0) == 0) {
        return "<" + key + ">";
    }
    if (key.size() <= 8) {
        return std::string(key.size(), '*');
    }
    return key.substr(0, 4) + "..." + key.substr(key.size() - 4);
}

std::string mask_profile_secret(const AccountProfile& p) {
    if (!p.api_key.empty()) return mask_secret(p.api_key);
    if (!p.api_key_env.empty()) return "<env:" + p.api_key_env + ">";
    return "";
}

std::string resolve_profile_api_key(const AccountProfile& p) {
    if (!p.api_key.empty()) return p.api_key;
    if (!p.api_key_env.empty()) {
        auto it = p.env_overrides.find(p.api_key_env);
        if (it != p.env_overrides.end() && !it->second.empty()) {
            return it->second;
        }
        const char* env_val = std::getenv(p.api_key_env.c_str());
        if (env_val && *env_val) return std::string(env_val);
        return "";
    }
    auto resolve_fallback_env = [&](const char* env_name) -> std::string {
        auto it = p.env_overrides.find(env_name);
        if (it != p.env_overrides.end() && !it->second.empty()) return it->second;
        const char* env_val = std::getenv(env_name);
        if (env_val && *env_val) return std::string(env_val);
        return "";
    };
    if (p.kind == ProfileKind::GoogleAIStudio) {
        return resolve_fallback_env("GEMINI_API_KEY");
    }
    if (p.kind == ProfileKind::OpenRouter) {
        return resolve_fallback_env("OPENROUTER_API_KEY");
    }
    if (p.kind == ProfileKind::DeepInfra) {
        return resolve_fallback_env("DEEPINFRA_API_KEY");
    }
    if (is_anthropic_native_profile(p)) {
        return resolve_fallback_env("ANTHROPIC_API_KEY");
    }
    if (is_openai_responses_native_profile(p)) {
        return resolve_fallback_env("OPENAI_API_KEY");
    }
    if (is_vertex_gemini_native_profile(p)) {
        return resolve_fallback_env("GEMINI_API_KEY");
    }
    return "";
}

bool is_dangerous_env_override_key(const std::string& key) {
    if (key.empty()) return true;
    std::string up = key;
    for (char& c : up) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    if (up == "PATH" || up == "CURL_HOME" || up == "SSLKEYLOGFILE" ||
        up == "BASH_ENV" || up == "ENV" || up == "IFS") {
        return true;
    }
    if (up.rfind("LD_", 0) == 0 || up.rfind("DYLD_", 0) == 0) {
        return true;
    }
    if (up == "HTTP_PROXY" || up == "HTTPS_PROXY" || up == "ALL_PROXY" ||
        up == "FTP_PROXY" || up == "NO_PROXY" ||
        (up.size() >= 6 && up.compare(up.size() - 6, 6, "_PROXY") == 0)) {
        return true;
    }
    return false;
}

IsolatedEnv build_isolated_env(const AccountProfile& p) {
    IsolatedEnv env;

    auto add_unset = [&](const std::string& name) {
        if (std::find(env.unset_vars.begin(), env.unset_vars.end(), name) == env.unset_vars.end()) {
            env.unset_vars.push_back(name);
        }
    };
    auto remove_unset = [&](const std::string& name) {
        env.unset_vars.erase(
            std::remove(env.unset_vars.begin(), env.unset_vars.end(), name),
            env.unset_vars.end());
    };

    const std::string cfg_dir = expand_home_dir(p.config_dir);

    std::string explicit_cli_key;
    if (!p.api_key.empty()) {
        explicit_cli_key = p.api_key;
    } else if (!p.api_key_env.empty()) {
        auto it = p.env_overrides.find(p.api_key_env);
        if (it != p.env_overrides.end() && !it->second.empty()) {
            explicit_cli_key = it->second;
        } else {
            const char* v = std::getenv(p.api_key_env.c_str());
            if (v && *v) explicit_cli_key = std::string(v);
        }
    }

    switch (p.kind) {
        case ProfileKind::ClaudeCli: {
            if (!cfg_dir.empty()) {
                env.set_vars["CLAUDE_CONFIG_DIR"] = cfg_dir;
            }
            const bool has_override = p.env_overrides.find("ANTHROPIC_API_KEY") != p.env_overrides.end();
            if (!explicit_cli_key.empty()) {
                env.set_vars["ANTHROPIC_API_KEY"] = explicit_cli_key;
            } else if (!has_override) {
                add_unset("ANTHROPIC_API_KEY");
            }
            break;
        }
        case ProfileKind::CodexCli: {
            if (!cfg_dir.empty()) {
                env.set_vars["CODEX_HOME"] = cfg_dir;
            }
            const bool has_override = p.env_overrides.find("OPENAI_API_KEY") != p.env_overrides.end();
            if (!explicit_cli_key.empty()) {
                env.set_vars["OPENAI_API_KEY"] = explicit_cli_key;
            } else if (!has_override) {
                add_unset("OPENAI_API_KEY");
            }
            break;
        }
        case ProfileKind::AgyCli: {
            const bool is_default_shared_gemini = (p.config_dir == "~/.gemini");
            if (!cfg_dir.empty() && !is_default_shared_gemini) {
                env.set_vars["XDG_CONFIG_HOME"] = cfg_dir;
                env.set_vars["ANTIGRAVITY_CONFIG_DIR"] = cfg_dir;
            }
            const bool has_gem_override = p.env_overrides.find("GEMINI_API_KEY") != p.env_overrides.end();
            const bool has_goo_override = p.env_overrides.find("GOOGLE_API_KEY") != p.env_overrides.end();
            if (!explicit_cli_key.empty()) {
                env.set_vars["GEMINI_API_KEY"] = explicit_cli_key;
                if (!has_goo_override) add_unset("GOOGLE_API_KEY");
            } else if (!is_default_shared_gemini) {
                if (!has_gem_override) add_unset("GEMINI_API_KEY");
                if (!has_goo_override) add_unset("GOOGLE_API_KEY");
            }
            break;
        }
        case ProfileKind::GoogleAIStudio:
        case ProfileKind::OpenRouter:
        case ProfileKind::DeepInfra:
        case ProfileKind::OpenAICompat:
        case ProfileKind::WarpGrid:
        case ProfileKind::Mock:
            break;
    }

    for (const auto& [k, v] : p.env_overrides) {
        if (k.empty() || is_dangerous_env_override_key(k)) continue;
        remove_unset(k);
        env.set_vars[k] = v;
    }

    return env;
}

HarnessConfig apply_profile_to_config(const HarnessConfig& base, const AccountProfile& p) {
    HarnessConfig out = base;
    const bool smol_followed_main = base.smol_endpoint.empty() || base.smol_endpoint == base.endpoint;

    out.provider = profile_kind_name(p.kind);

    if (!p.endpoint.empty()) {
        out.endpoint = p.endpoint;
    } else if (is_anthropic_native_profile(p)) {
        out.endpoint = kDefaultAnthropicEndpoint;
    } else if (is_openai_responses_native_profile(p)) {
        out.endpoint = kDefaultOpenAIResponsesEndpoint;
    } else if (is_vertex_gemini_native_profile(p)) {
        out.endpoint = kDefaultGoogleGeminiNativeEndpoint;
    } else if (p.kind == ProfileKind::GoogleAIStudio) {
        out.endpoint = kDefaultGoogleAIStudioEndpoint;
    } else if (p.kind == ProfileKind::OpenRouter) {
        out.endpoint = kDefaultOpenRouterEndpoint;
    } else if (p.kind == ProfileKind::DeepInfra) {
        out.endpoint = kDefaultDeepInfraEndpoint;
    }

    if (!p.model.empty()) {
        out.model_name = p.model;
    } else if (is_anthropic_native_profile(p)) {
        out.model_name = kDefaultAnthropicModel;
    } else if (is_openai_responses_native_profile(p)) {
        out.model_name = kDefaultOpenAIModel;
    } else if (is_vertex_gemini_native_profile(p)) {
        out.model_name = kDefaultVertexGeminiModel;
    } else if (p.kind == ProfileKind::OpenRouter) {
        out.model_name = kDefaultOpenRouterModel;
    } else if (p.kind == ProfileKind::DeepInfra) {
        out.model_name = kDefaultDeepInfraModel;
    }

    out.api_key = resolve_profile_api_key(p);

    if (p.ctx_hard_limit > 0) {
        out.ctx_hard_limit = p.ctx_hard_limit;
    }
    if (p.ctx_effective_limit > 0) {
        out.ctx_effective_limit = p.ctx_effective_limit;
    }
    if (out.ctx_effective_limit > out.ctx_hard_limit) {
        out.ctx_effective_limit = out.ctx_hard_limit;
    }
    if (smol_followed_main) {
        out.smol_endpoint = out.endpoint;
    }
    return out;
}

std::string serialize_profiles_toml(const std::vector<AccountProfile>& profiles,
                                    const std::string& default_profile_id) {
    std::ostringstream out;
    if (!default_profile_id.empty()) {
        out << "[profiles]\n";
        out << "default = \"" << default_profile_id << "\"\n\n";
    }
    for (const auto& p : profiles) {
        if (p.id.empty()) continue;
        out << "[profiles." << p.id << "]\n";
        if (!p.label.empty()) out << "label = \"" << p.label << "\"\n";
        if (!p.category.empty()) out << "category = \"" << p.category << "\"\n";
        out << "kind = \"" << profile_kind_name(p.kind) << "\"\n";
        if (!p.model.empty()) out << "model = \"" << p.model << "\"\n";
        if (!p.endpoint.empty()) out << "endpoint = \"" << p.endpoint << "\"\n";
        if (!p.api_key_env.empty()) {
            out << "api_key_env = \"" << p.api_key_env << "\"\n";
        } else if (!p.api_key.empty()) {
            out << "# api_key = \"" << mask_secret(p.api_key) << "\"\n";
        }
        if (!p.config_dir.empty()) out << "config_dir = \"" << p.config_dir << "\"\n";
        if (!p.binary_path.empty()) out << "binary_path = \"" << p.binary_path << "\"\n";
        if (!p.extra_args.empty()) out << "extra_args = \"" << p.extra_args << "\"\n";
        if (p.ctx_hard_limit > 0) out << "ctx_hard_limit = " << p.ctx_hard_limit << "\n";
        if (p.ctx_effective_limit > 0) out << "ctx_effective_limit = " << p.ctx_effective_limit << "\n";
        for (const auto& [k, v] : p.env_overrides) {
            out << "env." << k << " = \"" << v << "\"\n";
        }
        out << "\n";
    }
    return out.str();
}

AccountProfile ProfileManager::make_fallback_profile(const HarnessConfig* cfg) {
    AccountProfile p;
    p.id = "local-warpgrid";
    p.label = "Local WarpGrid";
    p.kind = ProfileKind::WarpGrid;
    p.endpoint = (cfg && !cfg->endpoint.empty()) ? cfg->endpoint : "http://127.0.0.1:8080";
    p.model = (cfg && !cfg->model_name.empty()) ? cfg->model_name : "local-slm";
    if (cfg) {
        p.api_key = cfg->api_key;
        p.ctx_hard_limit = cfg->ctx_hard_limit;
        p.ctx_effective_limit = cfg->ctx_effective_limit;
    }
    return p;
}

void ProfileManager::add_or_update_locked(AccountProfile p) {
    if (p.id.empty()) return;
    if (p.label.empty()) p.label = p.id;
    auto it = profiles_.find(p.id);
    if (it == profiles_.end()) {
        order_.push_back(p.id);
        profiles_.emplace(p.id, std::move(p));
    } else {
        it->second = std::move(p);
    }
    if (default_profile_id_.empty()) {
        default_profile_id_ = order_.front();
    }
}

void ProfileManager::ensure_fallback_locked(const HarnessConfig* cfg) {
    if (profiles_.empty()) {
        add_or_update_locked(make_fallback_profile(cfg));
    }
    if (default_profile_id_.empty() || profiles_.find(default_profile_id_) == profiles_.end()) {
        default_profile_id_ = order_.front();
    }
}

ProfileManager::ProfileManager() {
    std::lock_guard<std::mutex> lk(mu_);
    ensure_fallback_locked(nullptr);
}

ProfileManager::ProfileManager(const HarnessConfig& cfg) {
    load_from_config(cfg);
}

void ProfileManager::load_from_config(const HarnessConfig& cfg) {
    std::lock_guard<std::mutex> lk(mu_);
    profiles_.clear();
    order_.clear();
    default_profile_id_.clear();
    space_bindings_.clear();
    pane_bindings_.clear();

    for (const auto& p : cfg.profiles) {
        add_or_update_locked(p);
    }
    has_custom_profiles_ = !cfg.profiles.empty();
    using_bare_fallback_ = cfg.profiles.empty();
    ensure_fallback_locked(&cfg);

    if (!cfg.default_profile_id.empty() && profiles_.find(cfg.default_profile_id) != profiles_.end()) {
        default_profile_id_ = cfg.default_profile_id;
    } else {
        default_profile_id_ = order_.front();
    }

    for (const auto& sb : cfg.space_bindings) {
        if (!sb.name.empty() && !sb.profile_id.empty()) {
            space_bindings_[sb.name] = sb.profile_id;
        }
    }
}

void ProfileManager::add_or_update(AccountProfile p) {
    std::lock_guard<std::mutex> lk(mu_);
    add_or_update_locked(std::move(p));
    has_custom_profiles_ = true;
    using_bare_fallback_ = false;
}

bool ProfileManager::remove(const std::string& id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = profiles_.find(id);
    if (it == profiles_.end()) return false;
    profiles_.erase(it);
    order_.erase(std::remove(order_.begin(), order_.end(), id), order_.end());
    if (default_profile_id_ == id) default_profile_id_.clear();
    if (profiles_.empty()) {
        has_custom_profiles_ = false;
        using_bare_fallback_ = true;
    }
    ensure_fallback_locked(nullptr);
    return true;
}

bool ProfileManager::has_custom_profiles() const {
    std::lock_guard<std::mutex> lk(mu_);
    return has_custom_profiles_;
}

size_t ProfileManager::merge_discovered_profiles(const std::vector<AccountProfile>& discovered,
                                                 const std::string& recommended_default,
                                                 bool apply_single_default) {
    std::lock_guard<std::mutex> lk(mu_);
    size_t added = 0;

    for (const auto& dp : discovered) {
        if (dp.id.empty()) continue;
        auto it = profiles_.find(dp.id);
        if (it != profiles_.end()) {
            it->second.detected_ready = dp.detected_ready;
            if (!dp.status_hint.empty() || !dp.detected_ready) {
                it->second.status_hint = dp.status_hint;
            }
        } else {
            add_or_update_locked(dp);
            ++added;
        }
    }

    ensure_fallback_locked(nullptr);

    std::string target_default;
    if (!recommended_default.empty() && profiles_.find(recommended_default) != profiles_.end()) {
        target_default = recommended_default;
    } else if (apply_single_default) {
        std::string only_ready;
        size_t ready_count = 0;
        for (const auto& id : order_) {
            auto it = profiles_.find(id);
            if (it != profiles_.end() && it->second.detected_ready) {
                only_ready = id;
                ++ready_count;
            }
        }
        if (ready_count == 1) {
            target_default = only_ready;
        }
    }

    bool current_is_unready_bare_fallback = false;
    if (using_bare_fallback_ && default_profile_id_ == "local-warpgrid") {
        auto fit = profiles_.find("local-warpgrid");
        if (fit == profiles_.end() || !fit->second.detected_ready) {
            current_is_unready_bare_fallback = true;
        }
    }

    if (!target_default.empty() && profiles_.find(target_default) != profiles_.end()) {
        if ((!has_custom_profiles_ && apply_single_default) ||
            (!recommended_default.empty() && current_is_unready_bare_fallback)) {
            default_profile_id_ = target_default;
            using_bare_fallback_ = false;
        }
    }

    return added;
}

const AccountProfile* ProfileManager::get(const std::string& id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = profiles_.find(id);
    return (it == profiles_.end()) ? nullptr : &it->second;
}

std::vector<AccountProfile> ProfileManager::list() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<AccountProfile> out;
    out.reserve(order_.size());
    for (const auto& id : order_) {
        auto it = profiles_.find(id);
        if (it != profiles_.end()) out.push_back(it->second);
    }
    return out;
}

std::string ProfileManager::default_profile_id() const {
    std::lock_guard<std::mutex> lk(mu_);
    return default_profile_id_;
}

bool ProfileManager::set_default(const std::string& id) {
    std::lock_guard<std::mutex> lk(mu_);
    if (profiles_.find(id) == profiles_.end()) return false;
    default_profile_id_ = id;
    using_bare_fallback_ = false;
    return true;
}

void ProfileManager::bind_space(const std::string& space_id, const std::string& profile_id) {
    std::lock_guard<std::mutex> lk(mu_);
    if (space_id.empty()) return;
    if (profile_id.empty()) {
        space_bindings_.erase(space_id);
    } else {
        space_bindings_[space_id] = profile_id;
    }
}

void ProfileManager::bind_pane(const std::string& pane_id, const std::string& profile_id) {
    std::lock_guard<std::mutex> lk(mu_);
    if (pane_id.empty()) return;
    if (profile_id.empty()) {
        pane_bindings_.erase(pane_id);
    } else {
        pane_bindings_[pane_id] = profile_id;
    }
}

void ProfileManager::unbind_space(const std::string& space_id) {
    std::lock_guard<std::mutex> lk(mu_);
    space_bindings_.erase(space_id);
}

void ProfileManager::unbind_pane(const std::string& pane_id) {
    std::lock_guard<std::mutex> lk(mu_);
    pane_bindings_.erase(pane_id);
}

std::string ProfileManager::bound_profile_for_space(const std::string& space_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = space_bindings_.find(space_id);
    return it == space_bindings_.end() ? "" : it->second;
}

std::string ProfileManager::bound_profile_for_pane(const std::string& pane_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = pane_bindings_.find(pane_id);
    return it == pane_bindings_.end() ? "" : it->second;
}

AccountProfile ProfileManager::resolve_for_pane(const std::string& space_id, const std::string& pane_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!pane_id.empty()) {
        auto pit = pane_bindings_.find(pane_id);
        if (pit != pane_bindings_.end()) {
            auto pr = profiles_.find(pit->second);
            if (pr != profiles_.end()) return pr->second;
        }
    }
    if (!space_id.empty()) {
        auto sit = space_bindings_.find(space_id);
        if (sit != space_bindings_.end()) {
            auto pr = profiles_.find(sit->second);
            if (pr != profiles_.end()) return pr->second;
        }
    }
    auto dit = profiles_.find(default_profile_id_);
    if (dit != profiles_.end()) return dit->second;
    if (!order_.empty()) {
        auto fit = profiles_.find(order_.front());
        if (fit != profiles_.end()) return fit->second;
    }
    return make_fallback_profile(nullptr);
}

std::string ProfileManager::cycle_profile_id(const std::string& current_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (order_.empty()) return "";
    for (size_t i = 0; i < order_.size(); ++i) {
        if (order_[i] == current_id) {
            return order_[(i + 1) % order_.size()];
        }
    }
    return order_.front();
}

} // namespace wh
