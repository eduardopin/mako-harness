#pragma once
// MAKO Harness v4 (Track F2A): Cline-Style Isolated Shadow Git 3-Way CheckpointTracker
// Operates exclusively inside <workspace>/.mako/checkpoints.git via GIT_DIR + GIT_WORK_TREE.
// Never touches or corrupts the user's real .git/ directory, index, HEAD, or commits.

#include "storage/mako_store.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace wh::storage {

inline constexpr size_t kDefaultShadowMaxFileBytes = 10u * 1024u * 1024u; // 10 MiB

enum class RestoreMode {
    FilesOnly,        // Restores workspace files from shadow commit; leaves conversation DAG untouched
    ConversationOnly, // Returns linked turn_id (and optionally forks MakoStore); never touches disk files
    Both              // Atomically restores workspace files and returns/forks linked turn_id
};

struct SnapshotResult {
    bool        ok         = false;
    bool        created    = false; // false when worktree had no changes (skipped empty no-op commit)
    std::string commit_hash;
    size_t      file_count = 0;
    std::string label;
    std::string turn_id;
    std::string error;
};

struct RestoreResult {
    bool        ok              = false;
    RestoreMode mode            = RestoreMode::FilesOnly;
    std::string checkpoint_hash;
    std::string linked_turn_id;
    std::string forked_turn_id; // populated if MakoStore* was provided for ConversationOnly/Both
    size_t      files_restored  = 0;
    size_t      files_removed   = 0;
    std::string error;
};

struct CheckpointInfo {
    std::string commit_hash;
    std::string label;
    std::string turn_id;
    int64_t     timestamp_sec = 0;
};

class CheckpointTracker {
public:
    explicit CheckpointTracker(std::string workspace_dir,
                               size_t      max_file_bytes = kDefaultShadowMaxFileBytes);

    // Initialize isolated bare shadow git repo at <workspace>/.mako/checkpoints.git
    // and populate info/exclude with default excludes + .makoignore + oversized files.
    bool init(std::string* out_err = nullptr);

    // Refresh <shadow_git>/info/exclude (default excludes + .makoignore + >max_file_bytes files).
    bool refresh_excludes(std::string* out_err = nullptr);

    // Stage worktree into shadow index and create a shadow commit.
    // Skips empty no-op commits cleanly (returns ok=true, created=false, commit_hash=HEAD).
    SnapshotResult snapshot(const std::string& label, const std::string& turn_id);

    // Unified diff between checkpoint_hash and current workspace.
    std::optional<std::string> diff_since(const std::string& checkpoint_hash,
                                          std::string*       out_err = nullptr) const;

    // 3-Way Restore: FilesOnly, ConversationOnly, or Both.
    // When store != nullptr and mode is ConversationOnly or Both, automatically calls
    // store->fork_from(linked_turn_id) and records forked_turn_id.
    RestoreResult restore(const std::string& checkpoint_hash,
                          RestoreMode        mode,
                          MakoStore*         store   = nullptr,
                          std::string*       out_err = nullptr);

    // Inspect recent shadow checkpoints.
    std::vector<CheckpointInfo> list_checkpoints(int limit = 50) const;

    // Resolve linked turn_id from a shadow checkpoint commit message.
    std::optional<std::string> get_checkpoint_turn_id(const std::string& checkpoint_hash) const;

    const std::string& workspace_dir() const { return workspace_dir_; }
    const std::string& shadow_git_dir() const { return shadow_git_dir_; }
    size_t             max_file_bytes() const { return max_file_bytes_; }

private:
    struct GitRunResult {
        int         exit_code = -1;
        std::string stdout_str;
        std::string stderr_str;
    };

    GitRunResult run_git(const std::vector<std::string>& args, bool with_work_tree = true) const;
    std::optional<std::string> resolve_commit_hash(const std::string& ref,
                                                   std::string*       out_err = nullptr) const;
    std::vector<std::string>   list_tree_files(const std::string& commit_hash) const;
    std::vector<std::string>   list_cached_files() const;

    std::string workspace_dir_;
    std::string shadow_git_dir_;
    size_t      max_file_bytes_ = kDefaultShadowMaxFileBytes;
};

} // namespace wh::storage
