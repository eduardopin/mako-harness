#pragma once
// Deterministic safety policies, workspace path confinement, external hooks, and git worktree sandbox.
// Pure C++20, zero external dependencies, zero TTY/UI dependencies.

#include "json.hpp"
#include "sha256.hpp"
#include "types.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace wh {

enum class HookAction : uint8_t {
    Allow = 0,
    Block = 1,
    Ask   = 2,
    Defer = 3,
    Rewrite = 4
};

using HookDecision = HookAction;

inline const char* hook_decision_name(HookDecision d) {
    switch (d) {
        case HookDecision::Allow: return "allow";
        case HookDecision::Block: return "block";
        case HookDecision::Ask:   return "ask";
        case HookDecision::Defer: return "defer";
        case HookDecision::Rewrite: return "rewrite";
    }
    return "block";
}

enum class HookOrigin : uint8_t {
    UserGlobal = 0,
    RepoLocal  = 1,
    InProcess  = 2
};

inline const char* hook_origin_name(HookOrigin o) {
    switch (o) {
        case HookOrigin::UserGlobal: return "user_global";
        case HookOrigin::RepoLocal:  return "repo_local";
        case HookOrigin::InProcess:  return "in_process";
    }
    return "repo_local";
}

struct HookOutcome {
    HookAction  action          = HookAction::Allow;
    std::string reason          = {};
    int         exit_code       = 0;
    std::string ask_id          = {}; // populated when action == HookDecision::Defer
    std::string expected_sha256 = {}; // populated on trusted_hash mismatch
    std::string actual_sha256   = {}; // populated on trusted_hash failure/mismatch
    bool        trust_blocked   = false;
    std::string rewritten_args_json = {};

    HookDecision decision() const { return action; }
    bool is_deferred() const { return action == HookDecision::Defer; }
};

struct HookDefinition {
    std::string              event;          // "pre_tool", "post_tool", "pre_commit", "on_handoff"
    std::string              command;        // shell command or script/executable path
    std::vector<std::string> args;           // optional structured argv arguments
    HookOrigin               origin        = HookOrigin::UserGlobal;
    std::string              workspace_dir;  // repository root for local script resolution
    std::string              id;             // optional logical hook identifier
};

struct HookTrustResult {
    bool        trusted = false;
    bool        pinned  = false;
    std::string hook_key;
    std::string expected_sha256;
    std::string actual_sha256;
    std::string script_path;
    std::string reason;
};

// SHA-256 supply-chain pinning store for hooks (~/.config/mako/trusted_hooks.json or explicit path).
class TrustedHookStore {
    std::string                        store_path_;
    std::map<std::string, std::string> pinned_hashes_; // hook_key -> lowercase 64-hex SHA-256

public:
    TrustedHookStore() = default;
    explicit TrustedHookStore(std::string store_path) : store_path_(std::move(store_path)) {}

    static std::string default_store_path();
    static std::string canonical_hook_key(const HookDefinition& def);
    static std::string compute_file_sha256(const std::string& file_path, bool* ok = nullptr);
    static std::string compute_hook_sha256(const HookDefinition& def, std::string* out_script_path = nullptr);

    const std::string& store_path() const { return store_path_; }
    void set_store_path(std::string path) { store_path_ = std::move(path); }

    bool load(std::string* err = nullptr);
    bool save(std::string* err = nullptr) const;

    // Computes canonical SHA-256 of `def` (including repo script contents if any) and pins it.
    std::string approve_hook(const HookDefinition& def);
    void approve_hash(const std::string& hook_key, const std::string& sha256_hex);
    bool revoke_hook(const HookDefinition& def);
    bool revoke_key(const std::string& hook_key);
    void clear();

    bool has_pin(const std::string& hook_key) const;
    std::string expected_hash(const std::string& hook_key) const;
    size_t size() const { return pinned_hashes_.size(); }

    HookTrustResult verify_hook(const HookDefinition& def,
                                bool require_trusted_for_repo = true,
                                bool require_trusted_for_user = false) const;
};

// Out-of-band approval tracker for PreToolUse HookDecision::Defer pauses.
class DeferredApprovalGate {
    enum class State : uint8_t { Pending = 0, Approved = 1, Denied = 2 };
    struct Entry {
        State       state = State::Pending;
        std::string tool_name;
        std::string reason;
    };
    std::map<std::string, Entry> entries_;

public:
    void record_defer(const std::string& ask_id,
                      const std::string& tool_name,
                      const std::string& reason);
    bool approve(const std::string& ask_id);
    bool deny(const std::string& ask_id);
    bool is_pending(const std::string& ask_id) const;
    bool is_approved(const std::string& ask_id) const;
    bool is_denied(const std::string& ask_id) const;
    // Consumes a one-time approval so a deferred tool call can proceed once approved.
    bool consume_approval(const std::string& ask_id);
    size_t pending_count() const;
};

namespace detail {

int64_t hook_steady_ms();
ssize_t write_pipe_nosigpipe(int fd, const void* buf, size_t len);

struct ExecResult {
    int         exit_code = -1;
    std::string output;
    bool        timed_out = false;
    std::string spawn_error;
};

ExecResult run_process_with_stdin(const std::vector<std::string>& argv_vec,
                                  const std::string& stdin_data,
                                  int timeout_ms,
                                  const std::string& cwd = "");

} // namespace detail

class SafetyPolicy {
    SafetyMode               mode_          = SafetyMode::AskWrites;
    std::string              workspace_dir_ = ".";
    std::vector<std::string> allowed_read_roots_ = {"."};

public:
    SafetyPolicy() = default;

    explicit SafetyPolicy(const HarnessConfig& cfg)
        : mode_(cfg.safety_mode),
          workspace_dir_(cfg.workspace_dir.empty() ? "." : cfg.workspace_dir),
          allowed_read_roots_(cfg.allowed_read_roots) {}

    SafetyPolicy(SafetyMode mode, std::string workspace_dir)
        : mode_(mode),
          workspace_dir_(workspace_dir.empty() ? "." : std::move(workspace_dir)) {}

    SafetyMode mode() const { return mode_; }
    void set_mode(SafetyMode m) { mode_ = m; }

    const std::string& workspace_dir() const { return workspace_dir_; }
    void set_workspace_dir(std::string dir) { workspace_dir_ = std::move(dir); }

    static bool is_read_only_tool(const std::string& tool_name);
    static bool is_write_or_exec_tool(const std::string& tool_name) {
        return !is_read_only_tool(tool_name);
    }

    // Resolves canonical/lexical paths and verifies target stays strictly inside workspace.
    // Blocks ../ traversal, prefix-name tricks (/ws vs /ws2), and symlinks escaping workspace.
    static bool is_path_within_workspace(const std::string& workspace, const std::string& target);

    HookOutcome check_tool(const std::string& tool_name, const std::string& target_path = "") const;
};

using InProcHookFn = std::function<HookOutcome(const std::string& event,
                                               const std::string& tool_name,
                                               const Json& payload)>;

class HookRunner {
    struct InProcHookEntry {
        std::string  id;
        std::string  event; // "pre_tool", "post_tool", "pre_commit", "on_handoff", or "*"
        InProcHookFn fn;
    };

    std::string                  pre_tool_cmd_;
    std::string                  post_tool_cmd_;
    std::string                  pre_commit_cmd_;
    std::string                  on_handoff_cmd_;
    HookOrigin                   pre_tool_origin_   = HookOrigin::UserGlobal;
    HookOrigin                   post_tool_origin_  = HookOrigin::UserGlobal;
    HookOrigin                   pre_commit_origin_ = HookOrigin::UserGlobal;
    HookOrigin                   on_handoff_origin_ = HookOrigin::UserGlobal;
    std::string                  cwd_;
    const TrustedHookStore*      trust_store_                         = nullptr;
    bool                         require_trusted_hash_for_repo_hooks_ = true;
    bool                         require_trusted_hash_for_user_hooks_ = false;
    bool                         block_all_repo_hooks_                = false;
    std::vector<InProcHookEntry> inproc_hooks_;

    HookOutcome run_inproc_hooks(const std::string& event,
                                 const std::string& tool_name,
                                 const Json& payload) const;

public:
    HookRunner() = default;

    explicit HookRunner(const HarnessConfig& cfg)
        : pre_tool_cmd_(cfg.pre_tool_hook),
          post_tool_cmd_(cfg.post_tool_hook),
          pre_commit_cmd_(cfg.pre_commit_hook),
          on_handoff_cmd_(cfg.on_handoff_hook),
          pre_tool_origin_(cfg.config_from_repo ? HookOrigin::RepoLocal : HookOrigin::UserGlobal),
          post_tool_origin_(cfg.config_from_repo ? HookOrigin::RepoLocal : HookOrigin::UserGlobal),
          pre_commit_origin_(cfg.config_from_repo ? HookOrigin::RepoLocal : HookOrigin::UserGlobal),
          on_handoff_origin_(cfg.config_from_repo ? HookOrigin::RepoLocal : HookOrigin::UserGlobal),
          cwd_(cfg.workspace_dir),
          require_trusted_hash_for_repo_hooks_(true),
          block_all_repo_hooks_(cfg.security_mode == SecurityMode::SafeMode) {}

    void set_pre_tool_hook(std::string cmd, HookOrigin origin = HookOrigin::UserGlobal) {
        pre_tool_cmd_    = std::move(cmd);
        pre_tool_origin_ = origin;
    }
    void set_post_tool_hook(std::string cmd, HookOrigin origin = HookOrigin::UserGlobal) {
        post_tool_cmd_    = std::move(cmd);
        post_tool_origin_ = origin;
    }
    void set_pre_commit_hook(std::string cmd, HookOrigin origin = HookOrigin::UserGlobal) {
        pre_commit_cmd_    = std::move(cmd);
        pre_commit_origin_ = origin;
    }
    void set_on_handoff_hook(std::string cmd, HookOrigin origin = HookOrigin::UserGlobal) {
        on_handoff_cmd_    = std::move(cmd);
        on_handoff_origin_ = origin;
    }
    void set_cwd(std::string cwd) { cwd_ = std::move(cwd); }

    void set_trust_store(const TrustedHookStore* store) { trust_store_ = store; }
    const TrustedHookStore* trust_store() const { return trust_store_; }

    void set_require_trusted_hash_for_repo_hooks(bool require) {
        require_trusted_hash_for_repo_hooks_ = require;
    }
    bool require_trusted_hash_for_repo_hooks() const {
        return require_trusted_hash_for_repo_hooks_;
    }

    void set_require_trusted_hash_for_user_hooks(bool require) {
        require_trusted_hash_for_user_hooks_ = require;
    }
    bool require_trusted_hash_for_user_hooks() const {
        return require_trusted_hash_for_user_hooks_;
    }

    void set_block_all_repo_hooks(bool block) { block_all_repo_hooks_ = block; }
    bool block_all_repo_hooks() const { return block_all_repo_hooks_; }

    // Register a zero-overhead in-process C++ hook (no fork()/exec()).
    // `event` may be "pre_tool", "post_tool", "pre_commit", "on_handoff", or "*".
    void register_inproc_hook(std::string event, InProcHookFn fn, std::string id = "");
    bool unregister_inproc_hook(const std::string& id);
    void clear_inproc_hooks();
    size_t inproc_hook_count() const { return inproc_hooks_.size(); }
    bool has_pre_tool_hooks() const {
        if (!pre_tool_cmd_.empty()) return true;
        for (const auto& hook : inproc_hooks_)
            if (hook.event == "pre_tool" || hook.event == "*" || hook.event == "PreToolUse") return true;
        return false;
    }

    // Runs an external hook command via /bin/sh -c with JSON payload delivered strictly on stdin.
    // pre_tool can also return {"decision":"rewrite","arguments":{...}}.
    // Supports JSON response {"decision":"defer"|"block"|"ask"|"allow","reason":"...","ask_id":"..."}.
    // Exit 0 -> Allow (unless JSON decision overrides); Exit 2 -> Block with reason; other non-zero -> Block.
    static HookOutcome run_command_hook(const std::string& command,
                                        const Json& payload,
                                        int timeout_ms = 10000,
                                        const std::string& cwd = "");

    static HookOutcome run_command_hook_argv(const std::vector<std::string>& argv,
                                             const Json& payload,
                                             int timeout_ms = 10000,
                                             const std::string& cwd = "");

    // Verifies TrustedHookStore pinning (BEFORE fork/exec) and runs `def`.
    HookOutcome run_hook_definition(const HookDefinition& def,
                                    const Json& payload,
                                    int timeout_ms = 10000) const;

    HookOutcome run_pre_tool(const std::string& tool_name, const Json& arguments, int timeout_ms = 10000) const;
    HookOutcome run_post_tool(const std::string& tool_name, const ToolResult& result, int timeout_ms = 10000) const;
    HookOutcome run_pre_commit(const GitState& git, const std::string& commit_msg, int timeout_ms = 15000) const;
    HookOutcome run_on_handoff(const HandoffPacket& packet, int timeout_ms = 10000) const;
};

class WorktreeSandbox {
public:
    static bool is_valid_branch_name(const std::string& branch);

    static bool create_isolated_worktree(const std::string& repo_dir,
                                         const std::string& branch_name,
                                         std::string& out_path,
                                         std::string& err);

    static bool remove_worktree(const std::string& repo_dir,
                                const std::string& wt_path,
                                std::string* err_out = nullptr);
};

} // namespace wh
