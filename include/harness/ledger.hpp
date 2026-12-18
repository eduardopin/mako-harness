#pragma once
// Level 1 Compaction: Crash-safe Ground Truth Ledger (append-only SHA-256 WAL + git write-tree checkpoints).
// Pure C++20, zero external dependencies, zero POSIX TTY / UI dependencies.

#include "json.hpp"
#include "types.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace wh {

namespace ledger_detail {

int64_t now_ms();
uint64_t process_id();
bool flush_and_sync(FILE* fp);
bool atomic_write_file(const std::filesystem::path& target, const std::string& data);
std::string shell_quote(const std::string& s);
bool is_hex_string(const std::string& s, size_t expected_len);
std::string trim_copy(const std::string& s);

struct CmdResult {
    int         exit_code = -1;
    std::string output;
};

CmdResult run_cmd(const std::string& cmd);
StepStatus step_status_from_str(const std::string& s);

Json git_state_to_json(const GitState& g);
GitState git_state_from_json(const Json& j);
Json plan_step_to_json(const PlanStep& s);
PlanStep plan_step_from_json(const Json& j);
Json test_run_to_json(const TestRunRecord& t);
TestRunRecord test_run_from_json(const Json& j);
Json edited_file_to_json(const EditedFileRecord& e);
EditedFileRecord edited_file_from_json(const Json& j);
Json checkpoint_to_json(const Checkpoint& c);
Checkpoint checkpoint_from_json(const Json& j);
Json handoff_to_json(const HandoffPacket& p);
HandoffPacket handoff_from_json(const Json& j);

std::string relative_subpath_posix(const std::filesystem::path& parent,
                                   const std::filesystem::path& child);

struct ScopedTempFile {
    std::filesystem::path path;
    explicit ScopedTempFile(std::filesystem::path p) : path(std::move(p)) {}
    ~ScopedTempFile() {
        std::error_code ec;
        if (!path.empty()) std::filesystem::remove(path, ec);
    }
    ScopedTempFile(const ScopedTempFile&) = delete;
    ScopedTempFile& operator=(const ScopedTempFile&) = delete;
};

} // namespace ledger_detail

class GroundTruthLedger {
public:
    GroundTruthLedger() = default;

    bool open(const std::string& workspace_dir, const std::string& harness_dir = ".harness");
    bool is_open() const;
    std::string workspace_dir() const;
    std::string harness_dir() const;
    std::string harness_path() const;
    std::string wal_path() const;
    uint32_t corrupt_lines_ignored() const;
    uint32_t next_handoff_seq() const;

    GitState capture_git_state() const;
    static GitState probe_git_state(const std::string& dir);

    Checkpoint create_checkpoint(const std::string& label);
    Checkpoint record_external_checkpoint(const std::string& label,
                                          const std::string& commit_sha,
                                          const std::string& head_sha = "");
    bool restore_checkpoint(uint32_t checkpoint_id);

    void set_plan_steps(const std::vector<PlanStep>& steps);
    std::vector<PlanStep> plan_steps() const;

    void record_test_run(const std::string& cmd, int exit_code, const std::string& summary);
    void record_edited_file(const std::string& path, int start_line, int end_line, const std::string& reason);
    void record_decision(const std::string& decision);
    void record_handoff(const HandoffPacket& pkt);

    std::vector<Checkpoint> checkpoints() const;
    std::vector<TestRunRecord> recent_tests() const;
    std::vector<EditedFileRecord> edited_files() const;
    std::vector<std::string> decisions() const;
    std::vector<HandoffPacket> handoffs() const;

    std::string render_ground_truth_markdown() const;
    std::string render_ground_truth_markdown(const GitState& git) const;

private:
    static constexpr size_t kMaxRecentTests = 32;
    static constexpr size_t kMaxEditedFiles = 64;

    mutable std::mutex    mu_;
    bool                  is_open_ = false;
    std::string           workspace_dir_;
    std::string           harness_dir_cfg_ = ".harness";
    std::filesystem::path harness_path_;
    std::filesystem::path wal_path_;
    std::string           harness_rel_posix_;

    std::vector<PlanStep>         plan_steps_;
    std::vector<Checkpoint>       checkpoints_;
    std::vector<TestRunRecord>    recent_tests_;
    std::vector<EditedFileRecord> edited_files_;
    std::vector<std::string>      decisions_;
    std::vector<HandoffPacket>    handoffs_;
    uint32_t                      next_checkpoint_id_    = 1;
    uint32_t                      next_handoff_seq_      = 1;
    uint32_t                      corrupt_lines_ignored_ = 0;

    static GitState capture_git_state_for_dir(const std::string& ws);
    bool append_record_locked(const Json& rec);
    static bool parse_wal_line(const std::string& raw_line, Json& out);
    void apply_record_locked(const Json& rec);
    void replay_wal_locked();
};

} // namespace wh
