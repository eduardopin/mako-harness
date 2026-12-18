#pragma once
// Native AgenFK CLI integration layer for warp-harness (cg-har).
// Pure C++20, zero external dependencies, zero background polling.
//
// SAFEGUARDS:
//   - NEVER reads or writes .agenfk/db.sqlite directly.
//   - NEVER sends HTTP/curl requests directly to AgenFK's internal server.
//   - ALL operations go strictly through the official `agenfk` CLI via
//     run_process_isolated() with zero shell injection and bounded timeout <= 5000 ms.
//   - NEVER advances an item forward via `agenfk update --status`; forward
//     transitions go strictly through `agenfk verify <id> --evidence <text>`.

#include "json.hpp"
#include "platform.hpp"
#include "types.hpp"

#include <algorithm>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace wh {

struct AgenFkProject {
    std::string id;
    std::string name;
    std::string description;
    std::string project_root;
    std::string verify_command;
    std::string flow_id;
};

struct AgenFkItem {
    std::string id;
    std::string short_id;
    std::string type;
    std::string title;
    std::string status;
    std::string branch_name;
    std::string project_id;
    std::string description;
    std::string jira_item;
};

struct AgenFkFlowStep {
    std::string name;
    std::string label;
    std::string exit_criteria;
};

struct AgenFkActionResult {
    bool        ok = false;
    std::string message;
    std::string raw_stdout;
    int         exit_code = -1;
};

namespace agenfk_detail {

bool is_forbidden_status_mutation(const std::vector<std::string>& args);

} // namespace agenfk_detail

std::string build_card_prompt(const AgenFkItem& item,
                              const std::string& gatekeeper_output = "");

std::vector<std::pair<std::string, std::string>> scan_local_project_dirs(
    const std::string& root_dir = "");

class AgenFkClient {
public:
    static constexpr int kMinTimeoutMs      = 100;
    static constexpr int kMaxTimeoutMs      = 5000;
    static constexpr int kDefaultTimeoutMs  = 5000;
    static constexpr int kUiTimeoutMs       = 2500;

    using ExecFn = std::function<IsolatedProcessResult(
        const std::string& binary,
        const std::vector<std::string>& args,
        const std::string& cwd,
        int timeout_ms)>;

    AgenFkClient();

    explicit AgenFkClient(std::string binary_path,
                          ExecFn exec_fn = nullptr,
                          int timeout_ms = kDefaultTimeoutMs);

    void set_binary_path(std::string path) { binary_path_ = std::move(path); }
    const std::string& binary_path() const { return binary_path_; }

    void set_exec_fn(ExecFn fn) { exec_fn_ = std::move(fn); }

    void set_timeout_ms(int ms) { timeout_ms_ = clamp_timeout(ms); }
    int timeout_ms() const { return timeout_ms_; }

    bool is_available() const;

    std::vector<AgenFkProject> list_projects(std::string* err_out = nullptr) const;
    std::string current_project(const std::string& cwd, std::string* err_out = nullptr) const;
    std::vector<AgenFkItem> list_items(const std::string& project_id,
                                       bool active_only = true,
                                       std::string* err_out = nullptr) const;
    std::vector<AgenFkFlowStep> get_flow(const std::string& project_id,
                                         std::string* err_out = nullptr) const;

    AgenFkActionResult gatekeeper(const std::string& item_id,
                                  const std::string& intent,
                                  const std::string& cwd = ".") const;

    AgenFkActionResult verify_item(const std::string& item_id,
                                   const std::string& evidence,
                                   const std::string& cwd = ".") const;

    AgenFkActionResult comment_item(const std::string& item_id,
                                    const std::string& text,
                                    const std::string& cwd = ".") const;

    AgenFkActionResult create_item(const std::string& project_id,
                                   const std::string& type,
                                   const std::string& title,
                                   const std::string& cwd = ".") const;

    AgenFkActionResult open_ui(const std::string& item_id = "") const;

    static std::string build_card_prompt(const AgenFkItem& item,
                                         const std::string& gatekeeper_output = "") {
        return wh::build_card_prompt(item, gatekeeper_output);
    }

private:
    std::string binary_path_;
    ExecFn      exec_fn_;
    int         timeout_ms_ = kDefaultTimeoutMs;

    static int clamp_timeout(int ms) {
        if (ms <= 0) return kDefaultTimeoutMs;
        return std::clamp(ms, kMinTimeoutMs, kMaxTimeoutMs);
    }

    static void clear_err(std::string* err_out) {
        if (err_out != nullptr) err_out->clear();
    }

    static void set_err(std::string* err_out, const std::string& msg) {
        if (err_out != nullptr) *err_out = msg;
    }

    static AgenFkActionResult make_error_result(const std::string& msg);

    IsolatedProcessResult exec_cli(const std::vector<std::string>& args,
                                   const std::string& cwd,
                                   int timeout_override_ms = 0) const;

    static bool check_proc_ok(const IsolatedProcessResult& proc, std::string* err_out);
    static AgenFkActionResult to_action_result(const IsolatedProcessResult& proc);
};

} // namespace wh
