#include "harness/lsp_client.hpp"

#ifndef _WIN32
#include "lsp_internal.hpp"
#include "harness/hooks.hpp"

#include <algorithm>

namespace wh {

using namespace lsp_detail;

namespace fs = std::filesystem;

// ============================================================================
// LspManager
// ============================================================================

LspManager::LspManager(std::string workspace_dir)
    : workspace_dir_(canonicalize_dir(workspace_dir)) {
    std::lock_guard<std::mutex> lk(mu_);
    init_default_servers_unlocked();
}

void LspManager::init_default_servers_unlocked() {
    auto add_default = [&](LspServerConfig cfg) {
        ServerEntry entry;
        entry.resolved_path       = resolve_trusted_lsp_binary(cfg.binary, workspace_dir_, /*allow_explicit_path=*/false);
        entry.allow_explicit_path = false;
        for (const auto& ext : cfg.extensions) {
            ext_to_lang_[to_lower_ascii(ext)] = cfg.language_id;
        }
        std::string lid = cfg.language_id;
        entry.config    = std::move(cfg);
        servers_[lid]   = std::move(entry);
    };

    // C / C++ -> clangd
    add_default(LspServerConfig{
        "cpp",
        "clangd",
        {},
        {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx"},
    });

    // Python -> pyright-langserver --stdio, fallback to pylsp
    {
        const std::string pyright = resolve_trusted_lsp_binary("pyright-langserver", workspace_dir_, false);
        const std::string pylsp   = pyright.empty() ? resolve_trusted_lsp_binary("pylsp", workspace_dir_, false) : std::string{};
        if (pyright.empty() && !pylsp.empty()) {
            add_default(LspServerConfig{"python", "pylsp", {}, {".py"}});
        } else {
            add_default(LspServerConfig{"python", "pyright-langserver", {"--stdio"}, {".py"}});
        }
    }

    // TypeScript / JavaScript -> typescript-language-server --stdio
    add_default(LspServerConfig{
        "typescript",
        "typescript-language-server",
        {"--stdio"},
        {".ts", ".tsx", ".js", ".jsx", ".mjs"},
    });

    // Rust -> rust-analyzer
    add_default(LspServerConfig{
        "rust",
        "rust-analyzer",
        {},
        {".rs"},
    });

    // Go -> gopls
    add_default(LspServerConfig{
        "go",
        "gopls",
        {},
        {".go"},
    });
}

void LspManager::register_server(LspServerConfig config) {
    if (config.language_id.empty() || config.binary.empty()) return;

    std::shared_ptr<LspClient> old_client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto cit = clients_.find(config.language_id);
        if (cit != clients_.end()) {
            old_client = std::move(cit->second);
            clients_.erase(cit);
        }

        // Remove stale extension mappings previously pointing to this language_id
        for (auto it = ext_to_lang_.begin(); it != ext_to_lang_.end(); ) {
            if (it->second == config.language_id) it = ext_to_lang_.erase(it);
            else ++it;
        }
        for (const auto& ext : config.extensions) {
            if (!ext.empty()) {
                std::string norm = to_lower_ascii(ext);
                if (norm.front() != '.') norm.insert(norm.begin(), '.');
                ext_to_lang_[norm] = config.language_id;
            }
        }

        ServerEntry entry;
        entry.allow_explicit_path = true;
        entry.resolved_path       = resolve_trusted_lsp_binary(config.binary, workspace_dir_, /*allow_explicit_path=*/true);
        std::string lid           = config.language_id;
        entry.config              = std::move(config);
        servers_[lid]             = std::move(entry);
    }
    if (old_client) old_client->stop();
}

void LspManager::set_workspace_dir(const std::string& ws) {
    const std::string new_ws = canonicalize_dir(ws);
    std::vector<std::shared_ptr<LspClient>> to_stop;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (new_ws == workspace_dir_) return;
        workspace_dir_      = new_ws;
        workspace_approved_ = false;
        for (auto& [lid, entry] : servers_) {
            (void)lid;
            entry.resolved_path = resolve_trusted_lsp_binary(
                entry.config.binary, workspace_dir_, entry.allow_explicit_path);
        }
        for (auto& [lid, cl] : clients_) {
            (void)lid;
            if (cl) to_stop.push_back(std::move(cl));
        }
        clients_.clear();
    }
    for (auto& cl : to_stop) cl->stop();
}

std::string LspManager::workspace_dir() const {
    std::lock_guard<std::mutex> lk(mu_);
    return workspace_dir_;
}

bool LspManager::is_workspace_approved() const {
    std::lock_guard<std::mutex> lk(mu_);
    return workspace_approved_;
}

void LspManager::set_workspace_approved(bool approved) {
    std::lock_guard<std::mutex> lk(mu_);
    workspace_approved_ = approved;
}

bool LspManager::is_server_running_for_path(const std::string& rel_path,
                                            const std::string& language_hint) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::string lid;
    if (!rel_path.empty()) {
        lid = language_for_path_unlocked(rel_path);
    } else if (!language_hint.empty()) {
        lid = to_lower_ascii(language_hint);
        if (servers_.find(lid) == servers_.end()) {
            auto ext_it = ext_to_lang_.find(lid.front() == '.' ? lid : ("." + lid));
            if (ext_it != ext_to_lang_.end()) lid = ext_it->second;
        }
    }
    if (!lid.empty()) {
        auto cit = clients_.find(lid);
        return cit != clients_.end() && cit->second &&
               cit->second->is_running() && cit->second->is_initialized();
    }
    for (const auto& [k, cl] : clients_) {
        (void)k;
        if (cl && cl->is_running() && cl->is_initialized()) return true;
    }
    return false;
}

std::vector<LspServerStatus> LspManager::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<LspServerStatus> out;
    out.reserve(servers_.size());
    for (const auto& [lid, entry] : servers_) {
        LspServerStatus st;
        st.language_id   = lid;
        st.binary        = entry.config.binary;
        st.resolved_path = entry.resolved_path;
        st.installed     = !entry.resolved_path.empty();
        auto cit         = clients_.find(lid);
        if (cit != clients_.end() && cit->second && cit->second->is_running()) {
            st.running = true;
            st.pid     = cit->second->child_pid();
        }
        out.push_back(std::move(st));
    }
    return out;
}

size_t LspManager::running_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    size_t count = 0;
    for (const auto& [lid, cl] : clients_) {
        (void)lid;
        if (cl && cl->is_running()) ++count;
    }
    return count;
}

pid_t LspManager::server_pid(const std::string& language_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = clients_.find(language_id);
    if (it != clients_.end() && it->second && it->second->is_running()) {
        return it->second->child_pid();
    }
    return -1;
}

std::string LspManager::language_for_path_unlocked(const std::string& rel_path) const {
    fs::path p(rel_path);
    const std::string ext = to_lower_ascii(p.extension().string());
    if (ext.empty()) return {};
    auto it = ext_to_lang_.find(ext);
    return (it != ext_to_lang_.end()) ? it->second : std::string{};
}

std::string LspManager::language_for_path(const std::string& rel_path) const {
    std::lock_guard<std::mutex> lk(mu_);
    return language_for_path_unlocked(rel_path);
}

std::string LspManager::detect_workspace_language_unlocked() const {
    std::error_code ec;
    fs::path root(workspace_dir_);
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) return {};

    std::map<std::string, size_t> counts;
    size_t scanned = 0;
    auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
    for (; it != fs::recursive_directory_iterator() && scanned < 256; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        const std::string fname = it->path().filename().string();
        if (it->is_directory(ec)) {
            if (fname == ".git" || fname == ".mako" || fname == "node_modules" ||
                fname == "build" || fname == "target" || fname == ".venv" || it.depth() >= 2) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        ++scanned;
        const std::string lid = language_for_path_unlocked(it->path().string());
        if (!lid.empty()) {
            auto sit = servers_.find(lid);
            if (sit != servers_.end() && !sit->second.resolved_path.empty()) {
                counts[lid] += 1;
            }
        }
    }

    std::string best;
    size_t best_count = 0;
    for (const auto& [lid, cnt] : counts) {
        if (cnt > best_count) {
            best       = lid;
            best_count = cnt;
        }
    }
    return best;
}

std::shared_ptr<LspClient> LspManager::get_or_start_client(const std::string& language_id,
                                                           int timeout_ms,
                                                           std::string* err) {
    ServerEntry entry;
    std::string ws;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto sit = servers_.find(language_id);
        if (sit == servers_.end()) {
            if (err) *err = "no LSP server configured for language: " + language_id;
            return nullptr;
        }
        if (sit->second.resolved_path.empty()) {
            if (err) {
                *err = "LSP server '" + sit->second.config.binary +
                       "' for '" + language_id + "' is not installed on this host";
            }
            return nullptr;
        }
        auto cit = clients_.find(language_id);
        if (cit != clients_.end() && cit->second &&
            cit->second->is_running() && cit->second->is_initialized()) {
            return cit->second;
        }
        entry = sit->second;
        ws    = workspace_dir_;
    }

    auto client = std::make_shared<LspClient>(entry.config, entry.allow_explicit_path);
    std::string init_err;
    const int init_timeout = (timeout_ms > 0) ? std::max(timeout_ms, 20000) : 20000;
    if (!client->start_and_initialize(ws, init_timeout, &init_err)) {
        client->stop();
        if (err) *err = std::move(init_err);
        return nullptr;
    }

    std::shared_ptr<LspClient> stale;
    std::shared_ptr<LspClient> active;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (workspace_dir_ != ws || servers_.find(language_id) == servers_.end()) {
            stale = std::move(client);
        } else {
            auto cit = clients_.find(language_id);
            if (cit != clients_.end() && cit->second &&
                cit->second->is_running() && cit->second->is_initialized()) {
                active = cit->second;
                stale  = std::move(client);
            } else {
                if (cit != clients_.end()) stale = std::move(cit->second);
                clients_[language_id] = client;
                active                = std::move(client);
            }
        }
    }
    if (stale) stale->stop();
    if (!active && err) {
        *err = "LSP workspace changed during initialization";
    }
    return active;
}

bool LspManager::get_diagnostics(const std::string& rel_path,
                                 std::vector<LspDiagnostic>& out,
                                 int timeout_ms,
                                 std::string* err) {
    out.clear();
    const std::string ws = workspace_dir();
    if (!SafetyPolicy::is_path_within_workspace(ws, rel_path)) {
        if (err) *err = "path escapes workspace: " + rel_path;
        return false;
    }
    const std::string lang = language_for_path(rel_path);
    if (lang.empty()) {
        if (err) *err = "no LSP server registered for file extension: " + rel_path;
        return false;
    }
    auto client = get_or_start_client(lang, timeout_ms, err);
    if (!client) return false;
    return client->get_diagnostics(rel_path, out, timeout_ms, err);
}

bool LspManager::goto_definition(const std::string& rel_path,
                                 int line_1based,
                                 int col_1based,
                                 std::vector<LspLocation>& out,
                                 int timeout_ms,
                                 std::string* err) {
    out.clear();
    const std::string ws = workspace_dir();
    if (!SafetyPolicy::is_path_within_workspace(ws, rel_path)) {
        if (err) *err = "path escapes workspace: " + rel_path;
        return false;
    }
    const std::string lang = language_for_path(rel_path);
    if (lang.empty()) {
        if (err) *err = "no LSP server registered for file extension: " + rel_path;
        return false;
    }
    auto client = get_or_start_client(lang, timeout_ms, err);
    if (!client) return false;
    return client->goto_definition(rel_path, line_1based, col_1based, out, timeout_ms, err);
}

bool LspManager::document_symbols(const std::string& rel_path,
                                  std::vector<LspSymbol>& out,
                                  int timeout_ms,
                                  std::string* err) {
    out.clear();
    const std::string ws = workspace_dir();
    if (!SafetyPolicy::is_path_within_workspace(ws, rel_path)) {
        if (err) *err = "path escapes workspace: " + rel_path;
        return false;
    }
    const std::string lang = language_for_path(rel_path);
    if (lang.empty()) {
        if (err) *err = "no LSP server registered for file extension: " + rel_path;
        return false;
    }
    auto client = get_or_start_client(lang, timeout_ms, err);
    if (!client) return false;
    return client->document_symbols(rel_path, out, timeout_ms, err);
}

bool LspManager::workspace_symbols(const std::string& query,
                                   std::vector<LspSymbol>& out,
                                   const std::string& language_hint,
                                   int timeout_ms,
                                   std::string* err) {
    out.clear();
    if (!language_hint.empty()) {
        std::string lid = to_lower_ascii(language_hint);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (servers_.find(lid) == servers_.end()) {
                auto ext_it = ext_to_lang_.find(lid.front() == '.' ? lid : ("." + lid));
                if (ext_it != ext_to_lang_.end()) lid = ext_it->second;
            }
        }
        auto client = get_or_start_client(lid, timeout_ms, err);
        if (!client) return false;
        return client->workspace_symbols(query, out, timeout_ms, err);
    }

    // 1. If any LSP clients are already running, query all of them.
    std::vector<std::shared_ptr<LspClient>> running;
    std::string fallback_lang;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& [lid, cl] : clients_) {
            (void)lid;
            if (cl && cl->is_running() && cl->is_initialized()) {
                running.push_back(cl);
            }
        }
        if (running.empty()) {
            fallback_lang = detect_workspace_language_unlocked();
        }
    }

    if (!running.empty()) {
        bool any_ok = false;
        std::string last_err;
        for (auto& cl : running) {
            std::vector<LspSymbol> sub;
            std::string sub_err;
            if (cl->workspace_symbols(query, sub, timeout_ms, &sub_err)) {
                any_ok = true;
                for (auto& s : sub) out.push_back(std::move(s));
            } else {
                last_err = std::move(sub_err);
            }
        }
        if (!any_ok && err) *err = last_err.empty() ? "workspace/symbol failed" : last_err;
        return any_ok;
    }

    // 2. Otherwise lazily start the primary detected workspace language server.
    if (fallback_lang.empty()) {
        if (err) *err = "no running or matching installed LSP server found for workspace";
        return false;
    }
    auto client = get_or_start_client(fallback_lang, timeout_ms, err);
    if (!client) return false;
    return client->workspace_symbols(query, out, timeout_ms, err);
}

void LspManager::stop_all() {
    std::vector<std::shared_ptr<LspClient>> to_stop;
    {
        std::lock_guard<std::mutex> lk(mu_);
        to_stop.reserve(clients_.size());
        for (auto& [lid, cl] : clients_) {
            (void)lid;
            if (cl) to_stop.push_back(std::move(cl));
        }
        clients_.clear();
    }
    for (auto& cl : to_stop) cl->stop();
}

} // namespace wh
#endif // !_WIN32
