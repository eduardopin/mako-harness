#include "harness/ledger.hpp"

#include "harness/sha256.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#else
#include <io.h>
#include <process.h>
#endif

namespace wh {

namespace ledger_detail {

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

uint64_t process_id() {
#ifndef _WIN32
    return static_cast<uint64_t>(::getpid());
#else
    return static_cast<uint64_t>(::_getpid());
#endif
}

bool flush_and_sync(FILE* fp) {
    if (!fp) return false;
    if (std::fflush(fp) != 0) return false;
#ifndef _WIN32
    return ::fsync(fileno(fp)) == 0;
#else
    return ::_commit(_fileno(fp)) == 0;
#endif
}

bool atomic_write_file(const std::filesystem::path& target, const std::string& data) {
    static std::atomic<uint64_t> seq{0};
    std::error_code ec;
    if (target.has_parent_path()) {
        std::filesystem::create_directories(target.parent_path(), ec);
    }
    std::string tmp_name = "." + target.filename().string() + ".tmp." +
                           std::to_string(process_id()) + "." +
                           std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    std::filesystem::path tmp_path = target.parent_path() / tmp_name;

    FILE* fp = std::fopen(tmp_path.string().c_str(), "wb");
    if (!fp) return false;
    bool ok = true;
    if (!data.empty()) {
        ok = (std::fwrite(data.data(), 1, data.size(), fp) == data.size());
    }
    if (ok) ok = flush_and_sync(fp);
    if (std::fclose(fp) != 0) ok = false;

    if (!ok) {
        std::filesystem::remove(tmp_path, ec);
        return false;
    }

    std::filesystem::rename(tmp_path, target, ec);
    if (ec) {
        std::filesystem::remove(target, ec);
        ec.clear();
        std::filesystem::rename(tmp_path, target, ec);
        if (ec) {
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
    }
    return true;
}

std::string shell_quote(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('\'');
    for (char c : s) {
        if (c == '\'') {
            out += "'\\''";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('\'');
    return out;
}

bool is_hex_string(const std::string& s, size_t expected_len) {
    if (s.size() != expected_len) return false;
    for (unsigned char c : s) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

std::string trim_copy(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

// P2-H1: Harden every git invocation in ledger.cpp against malicious .git/config
// modified inside the sandbox (blocks core.fsmonitor, core.hooksPath, core.sshCommand,
// and pager execution in the unsandboxed parent process).
std::string safe_git_in_dir(const std::string& quoted_ws) {
    return "git -C " + quoted_ws +
           " -c core.fsmonitor=false"
           " -c core.hooksPath=/dev/null"
           " -c core.sshCommand=/bin/false"
           " -c core.pager=cat";
}

CmdResult run_cmd(const std::string& cmd) {
    CmdResult res;
#ifndef _WIN32
    FILE* pipe = ::popen(cmd.c_str(), "r");
#else
    FILE* pipe = ::_popen(cmd.c_str(), "r");
#endif
    if (!pipe) return res;
    char buf[4096];
    for (;;) {
        size_t n = std::fread(buf, 1, sizeof(buf), pipe);
        if (n > 0) res.output.append(buf, n);
        if (n < sizeof(buf)) break;
    }
#ifndef _WIN32
    int st = ::pclose(pipe);
    if (st != -1 && WIFEXITED(st)) {
        res.exit_code = WEXITSTATUS(st);
    } else {
        res.exit_code = -1;
    }
#else
    res.exit_code = ::_pclose(pipe);
#endif
    return res;
}

StepStatus step_status_from_str(const std::string& s) {
    if (s == "in_progress") return StepStatus::InProgress;
    if (s == "done")        return StepStatus::Done;
    if (s == "failed")      return StepStatus::Failed;
    if (s == "skipped")     return StepStatus::Skipped;
    return StepStatus::Pending;
}

Json git_state_to_json(const GitState& g) {
    Json j = Json::object();
    j["is_git_repo"] = g.is_git_repo;
    j["branch"]      = g.branch;
    j["head_sha"]    = g.head_sha;
    j["diff_sha256"] = g.diff_sha256;
    Json mod = Json::array();
    for (const auto& f : g.modified_files) mod.push(f);
    j["modified_files"] = std::move(mod);
    Json add = Json::array();
    for (const auto& f : g.added_files) add.push(f);
    j["added_files"] = std::move(add);
    Json unt = Json::array();
    for (const auto& f : g.untracked_files) unt.push(f);
    j["untracked_files"] = std::move(unt);
    return j;
}

GitState git_state_from_json(const Json& j) {
    GitState g;
    if (!j.is_object()) return g;
    g.is_git_repo = j.get("is_git_repo").as_bool(false);
    g.branch      = j.get("branch").as_str();
    g.head_sha    = j.get("head_sha").as_str();
    g.diff_sha256 = j.get("diff_sha256").as_str();
    for (const auto& x : j.get("modified_files").as_arr())  g.modified_files.push_back(x.as_str());
    for (const auto& x : j.get("added_files").as_arr())     g.added_files.push_back(x.as_str());
    for (const auto& x : j.get("untracked_files").as_arr()) g.untracked_files.push_back(x.as_str());
    return g;
}

Json plan_step_to_json(const PlanStep& s) {
    Json j = Json::object();
    j["id"]     = s.id;
    j["title"]  = s.title;
    j["status"] = std::string(step_status_str(s.status));
    return j;
}

PlanStep plan_step_from_json(const Json& j) {
    PlanStep s;
    s.id     = j.get("id").as_str();
    s.title  = j.get("title").as_str();
    s.status = step_status_from_str(j.get("status").as_str("pending"));
    return s;
}

Json test_run_to_json(const TestRunRecord& t) {
    Json j = Json::object();
    j["command"]      = t.command;
    j["exit_code"]    = t.exit_code;
    j["summary"]      = t.summary;
    j["timestamp_ms"] = t.timestamp_ms;
    return j;
}

TestRunRecord test_run_from_json(const Json& j) {
    TestRunRecord t;
    t.command      = j.get("command").as_str();
    t.exit_code    = static_cast<int>(j.get("exit_code").as_int(0));
    t.summary      = j.get("summary").as_str();
    t.timestamp_ms = j.get("timestamp_ms").as_int(0);
    return t;
}

Json edited_file_to_json(const EditedFileRecord& e) {
    Json j = Json::object();
    j["path"]         = e.path;
    j["start_line"]   = e.start_line;
    j["end_line"]     = e.end_line;
    j["reason"]       = e.reason;
    j["timestamp_ms"] = e.timestamp_ms;
    return j;
}

EditedFileRecord edited_file_from_json(const Json& j) {
    EditedFileRecord e;
    e.path         = j.get("path").as_str();
    e.start_line   = static_cast<int>(j.get("start_line").as_int(0));
    e.end_line     = static_cast<int>(j.get("end_line").as_int(0));
    e.reason       = j.get("reason").as_str();
    e.timestamp_ms = j.get("timestamp_ms").as_int(0);
    return e;
}

Json checkpoint_to_json(const Checkpoint& c) {
    Json j = Json::object();
    j["id"]           = c.id;
    j["label"]        = c.label;
    j["tree_sha"]     = c.tree_sha;
    j["head_sha"]     = c.head_sha;
    j["timestamp_ms"] = c.timestamp_ms;
    return j;
}

Checkpoint checkpoint_from_json(const Json& j) {
    Checkpoint c;
    c.id           = static_cast<uint32_t>(j.get("id").as_int(0));
    c.label        = j.get("label").as_str();
    c.tree_sha     = j.get("tree_sha").as_str();
    c.head_sha     = j.get("head_sha").as_str();
    c.timestamp_ms = j.get("timestamp_ms").as_int(0);
    return c;
}

Json handoff_to_json(const HandoffPacket& p) {
    Json j = Json::object();
    j["seq"]             = p.seq;
    j["timestamp_ms"]    = p.timestamp_ms;
    j["prev_ctx_tokens"] = p.prev_ctx_tokens;
    j["new_ctx_tokens"]  = p.new_ctx_tokens;
    j["git"]             = git_state_to_json(p.git);

    Json steps = Json::array();
    for (const auto& s : p.plan_steps) steps.push(plan_step_to_json(s));
    j["plan_steps"] = std::move(steps);

    Json tests = Json::array();
    for (const auto& t : p.recent_tests) tests.push(test_run_to_json(t));
    j["recent_tests"] = std::move(tests);

    Json edits = Json::array();
    for (const auto& e : p.edited_files) edits.push(edited_file_to_json(e));
    j["edited_files"] = std::move(edits);

    Json decs = Json::array();
    for (const auto& d : p.decisions) decs.push(d);
    j["decisions"] = std::move(decs);

    Json refs = Json::array();
    for (const auto& a : p.artifact_refs) refs.push(a);
    j["artifact_refs"] = std::move(refs);

    j["smol_summary"] = p.smol_summary;
    j["file_path"]    = p.file_path;
    return j;
}

HandoffPacket handoff_from_json(const Json& j) {
    HandoffPacket p;
    if (!j.is_object()) return p;
    p.seq             = static_cast<uint32_t>(j.get("seq").as_int(0));
    p.timestamp_ms    = j.get("timestamp_ms").as_int(0);
    p.prev_ctx_tokens = static_cast<uint32_t>(j.get("prev_ctx_tokens").as_int(0));
    p.new_ctx_tokens  = static_cast<uint32_t>(j.get("new_ctx_tokens").as_int(0));
    p.git             = git_state_from_json(j.get("git"));
    for (const auto& s : j.get("plan_steps").as_arr())    p.plan_steps.push_back(plan_step_from_json(s));
    for (const auto& t : j.get("recent_tests").as_arr())  p.recent_tests.push_back(test_run_from_json(t));
    for (const auto& e : j.get("edited_files").as_arr())  p.edited_files.push_back(edited_file_from_json(e));
    for (const auto& d : j.get("decisions").as_arr())     p.decisions.push_back(d.as_str());
    for (const auto& a : j.get("artifact_refs").as_arr()) p.artifact_refs.push_back(a.as_str());
    p.smol_summary    = j.get("smol_summary").as_str();
    p.file_path       = j.get("file_path").as_str();
    return p;
}

std::string relative_subpath_posix(const std::filesystem::path& parent,
                                   const std::filesystem::path& child) {
    std::error_code ec;
    auto abs_parent = std::filesystem::weakly_canonical(parent, ec);
    if (ec) abs_parent = std::filesystem::absolute(parent, ec);
    ec.clear();
    auto abs_child = std::filesystem::weakly_canonical(child, ec);
    if (ec) abs_child = std::filesystem::absolute(child, ec);
    auto rel = abs_child.lexically_relative(abs_parent);
    if (rel.empty()) return {};
    std::string s = rel.generic_string();
    if (s == "." || s == ".." || s.rfind("../", 0) == 0) return {};
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

} // namespace ledger_detail

bool GroundTruthLedger::open(const std::string& workspace_dir, const std::string& harness_dir) {
    std::lock_guard<std::mutex> lk(mu_);
    workspace_dir_ = workspace_dir.empty() ? "." : workspace_dir;
    harness_dir_cfg_ = harness_dir.empty() ? ".harness" : harness_dir;

    std::filesystem::path ws_path(workspace_dir_);
    std::filesystem::path hd_path(harness_dir_cfg_);
    harness_path_ = hd_path.is_absolute() ? hd_path : (ws_path / hd_path);
    wal_path_ = harness_path_ / "ledger.wal";
    harness_rel_posix_ = ledger_detail::relative_subpath_posix(ws_path, harness_path_);

    std::error_code ec;
    std::filesystem::create_directories(harness_path_, ec);
    if (ec) {
        is_open_ = false;
        return false;
    }

    plan_steps_.clear();
    checkpoints_.clear();
    recent_tests_.clear();
    edited_files_.clear();
    decisions_.clear();
    handoffs_.clear();
    next_checkpoint_id_ = 1;
    next_handoff_seq_ = 1;
    corrupt_lines_ignored_ = 0;

    is_open_ = true;
    if (std::filesystem::exists(wal_path_, ec) && !ec) {
        replay_wal_locked();
    }
    return true;
}

bool GroundTruthLedger::is_open() const {
    std::lock_guard<std::mutex> lk(mu_);
    return is_open_;
}

std::string GroundTruthLedger::workspace_dir() const {
    std::lock_guard<std::mutex> lk(mu_);
    return workspace_dir_;
}

std::string GroundTruthLedger::harness_dir() const {
    std::lock_guard<std::mutex> lk(mu_);
    return harness_dir_cfg_;
}

std::string GroundTruthLedger::harness_path() const {
    std::lock_guard<std::mutex> lk(mu_);
    return harness_path_.string();
}

std::string GroundTruthLedger::wal_path() const {
    std::lock_guard<std::mutex> lk(mu_);
    return wal_path_.string();
}

uint32_t GroundTruthLedger::corrupt_lines_ignored() const {
    std::lock_guard<std::mutex> lk(mu_);
    return corrupt_lines_ignored_;
}

uint32_t GroundTruthLedger::next_handoff_seq() const {
    std::lock_guard<std::mutex> lk(mu_);
    return next_handoff_seq_;
}

GitState GroundTruthLedger::capture_git_state() const {
    std::string ws;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ws = workspace_dir_.empty() ? "." : workspace_dir_;
    }
    return capture_git_state_for_dir(ws);
}

GitState GroundTruthLedger::probe_git_state(const std::string& dir) {
    return capture_git_state_for_dir(dir);
}

Checkpoint GroundTruthLedger::create_checkpoint(const std::string& label) {
    std::string ws;
    std::string h_rel;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ws = workspace_dir_.empty() ? "." : workspace_dir_;
        h_rel = harness_rel_posix_;
    }

    Checkpoint ckpt;
    ckpt.label = label;
    ckpt.timestamp_ms = ledger_detail::now_ms();

    const std::string qws  = ledger_detail::shell_quote(ws);
    const std::string gcmd = ledger_detail::safe_git_in_dir(qws);
    auto git_dir_res = ledger_detail::run_cmd(
        "GIT_OPTIONAL_LOCKS=0 " + gcmd + " rev-parse --git-dir 2>/dev/null");
    if (git_dir_res.exit_code != 0) {
        return ckpt;
    }
    std::string git_dir_str = ledger_detail::trim_copy(git_dir_res.output);
    if (git_dir_str.empty()) return ckpt;

    std::filesystem::path git_dir_path(git_dir_str);
    if (!git_dir_path.is_absolute()) {
        git_dir_path = std::filesystem::path(ws) / git_dir_path;
    }
    std::filesystem::path real_index = git_dir_path / "index";

    static std::atomic<uint64_t> tmp_seq{0};
    std::error_code ec;
    std::filesystem::path tmp_base = std::filesystem::temp_directory_path(ec);
    if (ec || tmp_base.empty()) tmp_base = "/tmp";
    std::filesystem::path tmp_idx = tmp_base / (
        "wh_ckpt_idx_" + std::to_string(ledger_detail::process_id()) + "_" +
        std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed)));
    ledger_detail::ScopedTempFile cleanup(tmp_idx);

    if (std::filesystem::exists(real_index, ec) && !ec) {
        std::filesystem::copy_file(real_index, tmp_idx,
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) return ckpt;
    }

    const std::string qidx = ledger_detail::shell_quote(tmp_idx.string());
    std::string cmd = "GIT_INDEX_FILE=" + qidx + " " + gcmd + " add -A 2>/dev/null && ";
    if (!h_rel.empty()) {
        cmd += "GIT_INDEX_FILE=" + qidx + " " + gcmd +
               " rm -r --cached --ignore-unmatch -q -- " +
               ledger_detail::shell_quote(h_rel) + " 2>/dev/null && ";
    }
    cmd += "GIT_INDEX_FILE=" + qidx + " " + gcmd + " write-tree 2>/dev/null";
    auto tree_res = ledger_detail::run_cmd(cmd);
    if (tree_res.exit_code != 0) return ckpt;

    std::string tree_sha = ledger_detail::trim_copy(tree_res.output);
    if (!ledger_detail::is_hex_string(tree_sha, 40)) return ckpt;

    auto head_res = ledger_detail::run_cmd(
        "GIT_OPTIONAL_LOCKS=0 " + gcmd + " rev-parse --short HEAD 2>/dev/null");
    std::string head_sha = (head_res.exit_code == 0) ? ledger_detail::trim_copy(head_res.output) : "";

    {
        std::lock_guard<std::mutex> lk(mu_);
        ckpt.id = next_checkpoint_id_++;
        ckpt.tree_sha = tree_sha;
        ckpt.head_sha = head_sha;
        checkpoints_.push_back(ckpt);

        Json rec = Json::object();
        rec["type"] = "checkpoint";
        rec["data"] = ledger_detail::checkpoint_to_json(ckpt);
        append_record_locked(rec);
    }
    return ckpt;
}

Checkpoint GroundTruthLedger::record_external_checkpoint(const std::string& label,
                                                         const std::string& commit_sha,
                                                         const std::string& head_sha) {
    Checkpoint ckpt;
    ckpt.label        = label;
    ckpt.tree_sha     = commit_sha;
    ckpt.head_sha     = head_sha;
    ckpt.timestamp_ms = ledger_detail::now_ms();
    {
        std::lock_guard<std::mutex> lk(mu_);
        ckpt.id = next_checkpoint_id_++;
        checkpoints_.push_back(ckpt);

        Json rec = Json::object();
        rec["type"] = "checkpoint";
        rec["data"] = ledger_detail::checkpoint_to_json(ckpt);
        append_record_locked(rec);
    }
    return ckpt;
}

bool GroundTruthLedger::restore_checkpoint(uint32_t checkpoint_id) {
    std::string ws;
    std::string h_rel;
    std::string tree_sha;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ws = workspace_dir_.empty() ? "." : workspace_dir_;
        h_rel = harness_rel_posix_;
        for (const auto& c : checkpoints_) {
            if (c.id == checkpoint_id) {
                tree_sha = c.tree_sha;
                break;
            }
        }
    }
    if (!ledger_detail::is_hex_string(tree_sha, 40)) return false;

    static std::atomic<uint64_t> tmp_seq{0};
    std::error_code ec;
    std::filesystem::path tmp_base = std::filesystem::temp_directory_path(ec);
    if (ec || tmp_base.empty()) tmp_base = "/tmp";
    std::filesystem::path tmp_idx = tmp_base / (
        "wh_restore_idx_" + std::to_string(ledger_detail::process_id()) + "_" +
        std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed)));
    ledger_detail::ScopedTempFile cleanup(tmp_idx);

    const std::string qws  = ledger_detail::shell_quote(ws);
    const std::string gcmd = ledger_detail::safe_git_in_dir(qws);
    const std::string qidx = ledger_detail::shell_quote(tmp_idx.string());

    std::string cmd =
        "GIT_INDEX_FILE=" + qidx + " " + gcmd + " read-tree " + tree_sha + " 2>/dev/null && "
        "GIT_INDEX_FILE=" + qidx + " " + gcmd + " checkout-index -a -f 2>/dev/null && "
        "GIT_INDEX_FILE=" + qidx + " " + gcmd + " ls-files -z --others --exclude-standard 2>/dev/null";
    auto res = ledger_detail::run_cmd(cmd);
    if (res.exit_code != 0) return false;

    std::filesystem::path ws_root(ws);
    size_t pos = 0;
    while (pos < res.output.size()) {
        size_t nul = res.output.find('\0', pos);
        std::string rel_file = (nul == std::string::npos)
            ? res.output.substr(pos)
            : res.output.substr(pos, nul - pos);
        pos = (nul == std::string::npos) ? res.output.size() : (nul + 1);

        if (rel_file.empty()) continue;
        if (!h_rel.empty() && (rel_file == h_rel || rel_file.rfind(h_rel + "/", 0) == 0)) {
            continue;
        }
        if (rel_file == ".git" || rel_file.rfind(".git/", 0) == 0) {
            continue;
        }
        std::filesystem::path target = ws_root / rel_file;
        std::filesystem::remove(target, ec);
        ec.clear();

        std::filesystem::path cur = target.parent_path();
        while (!cur.empty() && cur != ws_root) {
            if (!std::filesystem::is_directory(cur, ec) || ec) break;
            if (!std::filesystem::is_empty(cur, ec) || ec) break;
            std::filesystem::remove(cur, ec);
            if (ec) break;
            cur = cur.parent_path();
        }
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        Json rec = Json::object();
        rec["type"]          = "checkpoint_restored";
        rec["checkpoint_id"] = checkpoint_id;
        rec["tree_sha"]      = tree_sha;
        rec["timestamp_ms"]  = ledger_detail::now_ms();
        append_record_locked(rec);
    }
    return true;
}

void GroundTruthLedger::set_plan_steps(const std::vector<PlanStep>& steps) {
    std::lock_guard<std::mutex> lk(mu_);
    plan_steps_ = steps;
    Json arr = Json::array();
    for (const auto& s : steps) arr.push(ledger_detail::plan_step_to_json(s));
    Json rec = Json::object();
    rec["type"]         = "plan_steps";
    rec["steps"]        = std::move(arr);
    rec["timestamp_ms"] = ledger_detail::now_ms();
    append_record_locked(rec);
}

std::vector<PlanStep> GroundTruthLedger::plan_steps() const {
    std::lock_guard<std::mutex> lk(mu_);
    return plan_steps_;
}

void GroundTruthLedger::record_test_run(const std::string& cmd, int exit_code, const std::string& summary) {
    std::lock_guard<std::mutex> lk(mu_);
    TestRunRecord t;
    t.command      = cmd;
    t.exit_code    = exit_code;
    t.summary      = summary;
    t.timestamp_ms = ledger_detail::now_ms();
    recent_tests_.push_back(t);
    if (recent_tests_.size() > kMaxRecentTests) {
        recent_tests_.erase(recent_tests_.begin());
    }
    Json rec = Json::object();
    rec["type"] = "test_run";
    rec["data"] = ledger_detail::test_run_to_json(t);
    append_record_locked(rec);
}

void GroundTruthLedger::record_edited_file(const std::string& path, int start_line, int end_line, const std::string& reason) {
    std::lock_guard<std::mutex> lk(mu_);
    EditedFileRecord e;
    e.path         = path;
    e.start_line   = start_line;
    e.end_line     = end_line;
    e.reason       = reason;
    e.timestamp_ms = ledger_detail::now_ms();
    edited_files_.push_back(e);
    if (edited_files_.size() > kMaxEditedFiles) {
        edited_files_.erase(edited_files_.begin());
    }
    Json rec = Json::object();
    rec["type"] = "edited_file";
    rec["data"] = ledger_detail::edited_file_to_json(e);
    append_record_locked(rec);
}

void GroundTruthLedger::record_decision(const std::string& decision) {
    std::lock_guard<std::mutex> lk(mu_);
    decisions_.push_back(decision);
    Json rec = Json::object();
    rec["type"]         = "decision";
    rec["decision"]     = decision;
    rec["timestamp_ms"] = ledger_detail::now_ms();
    append_record_locked(rec);
}

void GroundTruthLedger::record_handoff(const HandoffPacket& pkt) {
    std::lock_guard<std::mutex> lk(mu_);
    handoffs_.push_back(pkt);
    if (pkt.seq >= next_handoff_seq_) {
        next_handoff_seq_ = pkt.seq + 1;
    }
    Json rec = Json::object();
    rec["type"] = "handoff";
    rec["data"] = ledger_detail::handoff_to_json(pkt);
    append_record_locked(rec);
}

std::vector<Checkpoint> GroundTruthLedger::checkpoints() const {
    std::lock_guard<std::mutex> lk(mu_);
    return checkpoints_;
}

std::vector<TestRunRecord> GroundTruthLedger::recent_tests() const {
    std::lock_guard<std::mutex> lk(mu_);
    return recent_tests_;
}

std::vector<EditedFileRecord> GroundTruthLedger::edited_files() const {
    std::lock_guard<std::mutex> lk(mu_);
    return edited_files_;
}

std::vector<std::string> GroundTruthLedger::decisions() const {
    std::lock_guard<std::mutex> lk(mu_);
    return decisions_;
}

std::vector<HandoffPacket> GroundTruthLedger::handoffs() const {
    std::lock_guard<std::mutex> lk(mu_);
    return handoffs_;
}

std::string GroundTruthLedger::render_ground_truth_markdown() const {
    GitState git = capture_git_state();
    return render_ground_truth_markdown(git);
}

std::string GroundTruthLedger::render_ground_truth_markdown(const GitState& git) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::ostringstream os;
    os << "## Ground Truth Ledger (Deterministic)\n";

    if (git.is_git_repo) {
        os << "- **Git:** branch=`" << (git.branch.empty() ? "(detached)" : git.branch)
           << "` HEAD=`" << (git.head_sha.empty() ? "(unborn)" : git.head_sha) << "`"
           << " modified=" << git.modified_files.size()
           << " added=" << git.added_files.size()
           << " untracked=" << git.untracked_files.size();
        if (!git.diff_sha256.empty()) {
            os << " diff_sha=`" << git.diff_sha256.substr(0, 12) << "`";
        }
        os << "\n";
        if (!git.modified_files.empty()) {
            os << "  - Modified: ";
            size_t limit = std::min<size_t>(git.modified_files.size(), 12);
            for (size_t i = 0; i < limit; ++i) {
                if (i) os << ", ";
                os << git.modified_files[i];
            }
            if (git.modified_files.size() > limit) {
                os << " (+" << (git.modified_files.size() - limit) << " more)";
            }
            os << "\n";
        }
        if (!git.added_files.empty()) {
            os << "  - Added: ";
            size_t limit = std::min<size_t>(git.added_files.size(), 12);
            for (size_t i = 0; i < limit; ++i) {
                if (i) os << ", ";
                os << git.added_files[i];
            }
            if (git.added_files.size() > limit) {
                os << " (+" << (git.added_files.size() - limit) << " more)";
            }
            os << "\n";
        }
    } else {
        os << "- **Git:** (not a git repository)\n";
    }

    if (!checkpoints_.empty()) {
        const auto& c = checkpoints_.back();
        os << "- **Latest Checkpoint:** #" << c.id << " \"" << c.label
           << "\" tree=`" << c.tree_sha.substr(0, std::min<size_t>(12, c.tree_sha.size())) << "`\n";
    }

    if (!plan_steps_.empty()) {
        os << "\n### Plan Steps\n";
        for (const auto& s : plan_steps_) {
            const char* box = "[ ]";
            switch (s.status) {
                case StepStatus::Pending:    box = "[ ]"; break;
                case StepStatus::InProgress: box = "[>]"; break;
                case StepStatus::Done:       box = "[x]"; break;
                case StepStatus::Failed:     box = "[!]"; break;
                case StepStatus::Skipped:    box = "[-]"; break;
            }
            os << "- " << box << " ";
            if (!s.id.empty()) os << "(" << s.id << ") ";
            os << s.title << "\n";
        }
    }

    if (!recent_tests_.empty()) {
        os << "\n### Recent Test Runs\n";
        size_t start = recent_tests_.size() > 5 ? recent_tests_.size() - 5 : 0;
        for (size_t i = start; i < recent_tests_.size(); ++i) {
            const auto& t = recent_tests_[i];
            os << "- `" << t.command << "` -> exit=" << t.exit_code;
            if (!t.summary.empty()) os << " | " << t.summary;
            os << "\n";
        }
    }

    if (!edited_files_.empty()) {
        os << "\n### Edited Files\n";
        size_t start = edited_files_.size() > 15 ? edited_files_.size() - 15 : 0;
        for (size_t i = start; i < edited_files_.size(); ++i) {
            const auto& e = edited_files_[i];
            os << "- `" << e.path << ":" << e.start_line << "-" << e.end_line << "`";
            if (!e.reason.empty()) os << " — " << e.reason;
            os << "\n";
        }
    }

    if (!decisions_.empty()) {
        os << "\n### Decisions\n";
        size_t start = decisions_.size() > 15 ? decisions_.size() - 15 : 0;
        for (size_t i = start; i < decisions_.size(); ++i) {
            os << "- " << decisions_[i] << "\n";
        }
    }

    return os.str();
}

GitState GroundTruthLedger::capture_git_state_for_dir(const std::string& ws) {
    GitState g;
    const std::string qws  = ledger_detail::shell_quote(ws);
    const std::string gcmd = ledger_detail::safe_git_in_dir(qws);

    auto inside = ledger_detail::run_cmd(
        "GIT_OPTIONAL_LOCKS=0 " + gcmd + " rev-parse --is-inside-work-tree 2>/dev/null");
    if (inside.exit_code != 0 || ledger_detail::trim_copy(inside.output) != "true") {
        g.is_git_repo = false;
        return g;
    }
    g.is_git_repo = true;

    auto br = ledger_detail::run_cmd(
        "GIT_OPTIONAL_LOCKS=0 " + gcmd + " rev-parse --abbrev-ref HEAD 2>/dev/null");
    if (br.exit_code == 0) {
        g.branch = ledger_detail::trim_copy(br.output);
    }
    if (g.branch.empty() || g.branch == "HEAD") {
        auto sym = ledger_detail::run_cmd(
            "GIT_OPTIONAL_LOCKS=0 " + gcmd + " symbolic-ref --short HEAD 2>/dev/null");
        if (sym.exit_code == 0 && !ledger_detail::trim_copy(sym.output).empty()) {
            g.branch = ledger_detail::trim_copy(sym.output);
        }
    }

    auto hd = ledger_detail::run_cmd(
        "GIT_OPTIONAL_LOCKS=0 " + gcmd + " rev-parse --short HEAD 2>/dev/null");
    if (hd.exit_code == 0) {
        g.head_sha = ledger_detail::trim_copy(hd.output);
    }

    auto st = ledger_detail::run_cmd(
        "GIT_OPTIONAL_LOCKS=0 " + gcmd + " status --porcelain 2>/dev/null");
    if (st.exit_code == 0) {
        std::istringstream iss(st.output);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.size() < 4) continue;
            char x = line[0];
            char y = line[1];
            std::string path = line.substr(3);
            if (x == 'R' || y == 'R' || x == 'C' || y == 'C') {
                auto arrow = path.find(" -> ");
                if (arrow != std::string::npos) path = path.substr(arrow + 4);
            }
            if (x == '?' && y == '?') {
                g.untracked_files.push_back(path);
            } else if (x == 'A') {
                g.added_files.push_back(path);
            } else {
                g.modified_files.push_back(path);
            }
        }
    }

    auto df = ledger_detail::run_cmd(
        "GIT_OPTIONAL_LOCKS=0 " + gcmd + " diff --no-ext-diff --no-textconv 2>/dev/null");
    if (df.exit_code == 0) {
        g.diff_sha256 = Sha256::hash_hex(df.output);
    }
    return g;
}

bool GroundTruthLedger::append_record_locked(const Json& rec) {
    if (!is_open_ || wal_path_.empty()) return false;
    std::string payload = rec.dump();
    std::string sha = Sha256::hash_hex(payload);
    std::string line = std::to_string(payload.size()) + " " + sha + " " + payload + "\n";

    FILE* fp = std::fopen(wal_path_.string().c_str(), "ab");
    if (!fp) return false;
    bool ok = (std::fwrite(line.data(), 1, line.size(), fp) == line.size());
    if (ok) ok = ledger_detail::flush_and_sync(fp);
    if (std::fclose(fp) != 0) ok = false;
    return ok;
}

bool GroundTruthLedger::parse_wal_line(const std::string& raw_line, Json& out) {
    std::string line = raw_line;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) return false;

    size_t sp1 = line.find(' ');
    if (sp1 == std::string::npos || sp1 == 0) return false;
    size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) return false;

    size_t expected_len = 0;
    for (size_t i = 0; i < sp1; ++i) {
        char c = line[i];
        if (c < '0' || c > '9') return false;
        if (expected_len > (size_t(1) << 28)) return false;
        expected_len = expected_len * 10 + static_cast<size_t>(c - '0');
    }

    std::string sha = line.substr(sp1 + 1, sp2 - (sp1 + 1));
    if (!ledger_detail::is_hex_string(sha, 64)) return false;

    std::string payload = line.substr(sp2 + 1);
    if (payload.size() != expected_len) return false;
    if (Sha256::hash_hex(payload) != sha) return false;

    Json parsed;
    if (!Json::try_parse(payload, parsed) || !parsed.is_object()) return false;
    out = std::move(parsed);
    return true;
}

void GroundTruthLedger::apply_record_locked(const Json& rec) {
    std::string type = rec.get("type").as_str();
    if (type == "plan_steps") {
        plan_steps_.clear();
        for (const auto& s : rec.get("steps").as_arr()) {
            plan_steps_.push_back(ledger_detail::plan_step_from_json(s));
        }
    } else if (type == "checkpoint") {
        Checkpoint c = ledger_detail::checkpoint_from_json(rec.get("data"));
        if (c.id > 0) {
            checkpoints_.push_back(c);
            if (c.id >= next_checkpoint_id_) next_checkpoint_id_ = c.id + 1;
        }
    } else if (type == "test_run") {
        recent_tests_.push_back(ledger_detail::test_run_from_json(rec.get("data")));
        if (recent_tests_.size() > kMaxRecentTests) {
            recent_tests_.erase(recent_tests_.begin());
        }
    } else if (type == "edited_file") {
        edited_files_.push_back(ledger_detail::edited_file_from_json(rec.get("data")));
        if (edited_files_.size() > kMaxEditedFiles) {
            edited_files_.erase(edited_files_.begin());
        }
    } else if (type == "decision") {
        decisions_.push_back(rec.get("decision").as_str());
    } else if (type == "handoff") {
        HandoffPacket p = ledger_detail::handoff_from_json(rec.get("data"));
        handoffs_.push_back(p);
        if (p.seq >= next_handoff_seq_) next_handoff_seq_ = p.seq + 1;
    }
}

void GroundTruthLedger::replay_wal_locked() {
    std::ifstream in(wal_path_, std::ios::binary);
    if (!in) return;

    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    size_t pos = 0;
    size_t last_valid_end = 0;
    bool trailing_corrupt = false;

    while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        size_t line_end = (nl == std::string::npos) ? content.size() : nl;
        size_t next_pos = (nl == std::string::npos) ? content.size() : (nl + 1);

        std::string raw_line = content.substr(pos, line_end - pos);
        if (raw_line.empty() || (raw_line.size() == 1 && raw_line[0] == '\r')) {
            pos = next_pos;
            continue;
        }

        Json rec;
        if (nl != std::string::npos && parse_wal_line(raw_line, rec)) {
            apply_record_locked(rec);
            last_valid_end = next_pos;
            trailing_corrupt = false;
        } else {
            ++corrupt_lines_ignored_;
            trailing_corrupt = true;
        }
        pos = next_pos;
    }

    if (trailing_corrupt && last_valid_end < content.size()) {
        std::error_code ec;
        std::filesystem::resize_file(wal_path_, last_valid_end, ec);
        if (!ec) {
            FILE* fp = std::fopen(wal_path_.string().c_str(), "rb+");
            if (fp) {
                ledger_detail::flush_and_sync(fp);
                std::fclose(fp);
            }
        }
    }
}

} // namespace wh
