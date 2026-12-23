#include "harness/sandbox_otel.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>

namespace wh {

SandboxBackend detect_available_sandbox() {
#if defined(__linux__)
    if (!find_executable_in_path("bwrap").empty()) {
        return SandboxBackend::Bubblewrap;
    }
#endif
    return SandboxBackend::None;
}

WrappedCommand wrap_command_in_sandbox(const SandboxConfig& cfg,
                                       const std::string& executable,
                                       const std::vector<std::string>& args) {
    if (cfg.backend == SandboxBackend::None || executable.empty()) {
        return WrappedCommand{executable, args, false};
    }

    if (cfg.backend == SandboxBackend::Bubblewrap) {
        WrappedCommand out;
        out.executable = "bwrap";
        out.sandboxed  = true;

        // Build argv directly (zero shell invocation / zero shell injection).
        out.args.reserve(args.size() + 20);
        out.args.push_back("--die-with-parent");

        if (cfg.read_only_root) {
            out.args.push_back("--ro-bind");
        } else {
            out.args.push_back("--bind");
        }
        out.args.push_back("/");
        out.args.push_back("/");

        out.args.push_back("--dev");
        out.args.push_back("/dev");

        out.args.push_back("--proc");
        out.args.push_back("/proc");

        out.args.push_back("--tmpfs");
        out.args.push_back("/tmp");

        if (!cfg.workspace_dir.empty()) {
            out.args.push_back("--bind");
            out.args.push_back(cfg.workspace_dir);
            out.args.push_back(cfg.workspace_dir);

            out.args.push_back("--chdir");
            out.args.push_back(cfg.workspace_dir);
        }

        if (cfg.block_network) {
            out.args.push_back("--unshare-net");
        }

        out.args.push_back("--");
        out.args.push_back(executable);
        for (const auto& a : args) {
            out.args.push_back(a);
        }
        return out;
    }

    return WrappedCommand{executable, args, false};
}

namespace {

uint64_t next_random_u64() {
    static std::atomic<uint64_t> s_seq{1};
    thread_local std::mt19937_64 rng([]() {
        std::random_device rd;
        const uint64_t t = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const uint64_t seq = s_seq.fetch_add(0x9E3779B97F4A7C15ULL, std::memory_order_relaxed);
        std::seed_seq seeds{
            rd(), rd(),
            static_cast<uint32_t>(t), static_cast<uint32_t>(t >> 32),
            static_cast<uint32_t>(seq), static_cast<uint32_t>(seq >> 32)
        };
        return std::mt19937_64(seeds);
    }());
    uint64_t v = rng();
    if (v == 0) v = 1; // W3C Trace Context forbids all-zero trace/span IDs
    return v;
}

void append_hex_u64(std::string& out, uint64_t v) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (int shift = 60; shift >= 0; shift -= 4) {
        out.push_back(kHex[(v >> shift) & 0xFU]);
    }
}

} // namespace

std::string generate_trace_id() {
    std::string out;
    out.reserve(32);
    append_hex_u64(out, next_random_u64());
    append_hex_u64(out, next_random_u64());
    return out;
}

std::string generate_span_id() {
    std::string out;
    out.reserve(16);
    append_hex_u64(out, next_random_u64());
    return out;
}

bool JsonlTraceExporter::record_span_slow(const TraceSpan& span) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!enabled_.load(std::memory_order_relaxed) || output_path_.empty()) {
        return false;
    }

    const std::filesystem::path file_path(output_path_);
    const std::filesystem::path parent = file_path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
    }

    const int64_t duration_ms = (span.end_ms >= span.start_ms) ? (span.end_ms - span.start_ms) : 0;
    const std::string status  = span.ok ? "OK" : "ERROR";
    const std::string tid     = span.trace_id.empty() ? generate_trace_id() : span.trace_id;
    const std::string sid     = span.span_id.empty() ? generate_span_id() : span.span_id;

    Json obj = Json::object();
    obj["trace_id"]       = tid;
    obj["span_id"]        = sid;
    obj["parent_span_id"] = span.parent_span_id;
    obj["name"]           = span.name;
    obj["profile_id"]     = span.profile_id;
    obj["start_ms"]       = span.start_ms;
    obj["end_ms"]         = span.end_ms;
    obj["duration_ms"]    = duration_ms;
    obj["status"]         = status;
    obj["ok"]             = span.ok;
    obj["verdict"]        = span.verdict;
    if (!span.error.empty()) {
        obj["error"] = span.error;
    }

    // Top-level OTel GenAI / Langfuse semantic fields for direct JSONL consumption.
    obj["gen_ai.request.model"]                 = span.model;
    obj["gen_ai.usage.input_tokens"]            = span.prompt_tokens;
    obj["gen_ai.usage.cache_read_input_tokens"] = span.cached_tokens;
    obj["gen_ai.usage.output_tokens"]           = span.completion_tokens;

    // Nested OTel attributes block for standard OTel collectors.
    Json attrs = Json::object();
    attrs["gen_ai.request.model"]                 = span.model;
    attrs["gen_ai.usage.input_tokens"]            = span.prompt_tokens;
    attrs["gen_ai.usage.cache_read_input_tokens"] = span.cached_tokens;
    attrs["gen_ai.usage.output_tokens"]           = span.completion_tokens;
    attrs["harness.profile_id"]                   = span.profile_id;
    attrs["harness.verdict"]                      = span.verdict;
    obj["attributes"] = std::move(attrs);

    std::ofstream ofs(file_path, std::ios::out | std::ios::app | std::ios::binary);
    if (!ofs.is_open()) {
        return false;
    }
    const std::string line = obj.dump();
    ofs.write(line.data(), static_cast<std::streamsize>(line.size()));
    ofs.put('\n');
    ofs.flush();
    if (!ofs.good()) {
        return false;
    }
    spans_written_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void JsonlTraceExporter::enable(const std::string& path) {
    std::lock_guard<std::mutex> lk(mu_);
    output_path_ = path;
    enabled_.store(!output_path_.empty(), std::memory_order_release);
}

bool JsonlTraceExporter::enable_checked(const std::string& path, std::string& err) {
    errno = 0;
    std::ofstream probe(path, std::ios::out | std::ios::app | std::ios::binary);
    if (!probe.is_open()) {
        err = "cannot write trace file '" + path + "': " +
              (errno != 0 ? std::strerror(errno) : "open failed");
        return false;
    }
    probe.close();
    enable(path);
    return true;
}

std::string JsonlTraceExporter::output_path() const {
    std::lock_guard<std::mutex> lk(mu_);
    return output_path_;
}

// ============================================================================
// 3. Security Modes (--restricted / --safe-mode)
// ============================================================================

namespace {

std::string normalize_flag_token(std::string s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    s = s.substr(a, b - a);
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string generate_safe_mode_ask_id(const std::string& tool_name) {
    static std::atomic<uint64_t> s_seq{1};
    const uint64_t n = s_seq.fetch_add(1, std::memory_order_relaxed);
    return "safe_" + tool_name + "_" + std::to_string(n);
}

} // namespace

SecurityModeProfile SecurityModePolicy::profile_for(SecurityMode mode) {
    SecurityModeProfile p;
    p.mode = mode;
    switch (mode) {
        case SecurityMode::Standard:
            p.enforce_landlock            = false;
            p.enforce_seccomp             = false;
            p.allow_shell_exec            = true;
            p.allow_workspace_writes      = true;
            p.allow_external_writes       = false;
            p.defer_all_mutations         = false;
            p.require_pinned_repo_hooks   = true;
            p.block_all_repo_hooks        = false;
            p.block_untrusted_mcp_servers = false;
            return p;
        case SecurityMode::Restricted:
            p.enforce_landlock            = true;
            p.enforce_seccomp             = true;
            p.allow_shell_exec            = false;
            p.allow_workspace_writes      = true;
            p.allow_external_writes       = false;
            p.defer_all_mutations         = false;
            p.require_pinned_repo_hooks   = true;
            p.block_all_repo_hooks        = false;
            p.block_untrusted_mcp_servers = false;
            return p;
        case SecurityMode::SafeMode:
            p.enforce_landlock            = true;
            p.enforce_seccomp             = true;
            p.allow_shell_exec            = false;
            p.allow_workspace_writes      = false;
            p.allow_external_writes       = false;
            p.defer_all_mutations         = true;
            p.require_pinned_repo_hooks   = true;
            p.block_all_repo_hooks        = true;
            p.block_untrusted_mcp_servers = true;
            return p;
    }
    return p;
}

bool SecurityModePolicy::parse_mode(const std::string& name_or_flag, SecurityMode& out) {
    const std::string s = normalize_flag_token(name_or_flag);
    if (s == "standard" || s == "--standard" || s == "default") {
        out = SecurityMode::Standard;
        return true;
    }
    if (s == "restricted" || s == "--restricted") {
        out = SecurityMode::Restricted;
        return true;
    }
    if (s == "safe" || s == "safe-mode" || s == "safe_mode" || s == "--safe-mode" || s == "--safe") {
        out = SecurityMode::SafeMode;
        return true;
    }
    return false;
}

bool SecurityModePolicy::is_read_only_tool(const std::string& tool_name) {
    if (SafetyPolicy::is_read_only_tool(tool_name)) return true;
    return tool_name == "read_file_hashline" ||
           tool_name == "tool_search" ||
           tool_name == "git_log" ||
           tool_name == "list_dir";
}

bool SecurityModePolicy::is_shell_or_exec_tool(const std::string& tool_name) {
    return tool_name == "run_command" ||
           tool_name == "bash" ||
           tool_name == "sh" ||
           tool_name == "shell" ||
           tool_name == "exec" ||
           tool_name == "execute" ||
           tool_name == "terminal" ||
           tool_name == "run_shell" ||
           tool_name == "spawn_process";
}

bool SecurityModePolicy::is_workspace_edit_tool(const std::string& tool_name) {
    return tool_name == "edit_file" ||
           tool_name == "edit_file_hashline" ||
           tool_name == "write_file" ||
           tool_name == "create_file" ||
           tool_name == "patch_file" ||
           tool_name == "apply_patch" ||
           tool_name == "delete_file" ||
           tool_name == "rename_file" ||
           tool_name == "mkdir";
}

bool SecurityModePolicy::is_mcp_tool(const std::string& tool_name) {
    return tool_name.rfind("mcp__", 0) == 0 ||
           tool_name.rfind("mcp:", 0) == 0 ||
           tool_name.rfind("mcp.", 0) == 0;
}

HookOutcome SecurityModePolicy::evaluate_tool(SecurityMode mode,
                                              const std::string& tool_name,
                                              const std::string& target_path,
                                              const std::string& workspace_dir,
                                              bool mcp_server_trusted) {
    const bool has_path = !target_path.empty();
    const bool path_ok  = !has_path ||
                          (!workspace_dir.empty() &&
                           SafetyPolicy::is_path_within_workspace(workspace_dir, target_path));

    if (mode == SecurityMode::Standard) {
        if (has_path && !workspace_dir.empty() && !path_ok) {
            return {HookDecision::Block,
                    "Path outside workspace in standard mode: " + target_path, 2};
        }
        return {HookDecision::Allow, "", 0};
    }

    if (mode == SecurityMode::Restricted) {
        if (is_shell_or_exec_tool(tool_name)) {
            return {HookDecision::Block,
                    "Shell/exec tool blocked in --restricted mode: " + tool_name, 2};
        }
        if (has_path && !path_ok) {
            return {HookDecision::Block,
                    "External path access blocked in --restricted mode: " + target_path, 2};
        }
        if (is_read_only_tool(tool_name)) {
            return {HookDecision::Allow, "", 0};
        }
        if (is_workspace_edit_tool(tool_name)) {
            if (!has_path) {
                return {HookDecision::Block,
                        "Workspace edit tool requires an explicit in-workspace target path in --restricted mode: " +
                            tool_name,
                        2};
            }
            return {HookDecision::Allow, "Workspace-confined edit allowed in --restricted mode", 0};
        }
        return {HookDecision::Block,
                "Non-read-only tool blocked in --restricted mode: " + tool_name, 2};
    }

    // SecurityMode::SafeMode (--safe-mode)
    if (is_mcp_tool(tool_name) && !mcp_server_trusted) {
        return {HookDecision::Block,
                "Untrusted MCP tool blocked in --safe-mode: " + tool_name, 2};
    }
    if (has_path && !workspace_dir.empty() && !path_ok) {
        return {HookDecision::Block,
                "External path blocked in --safe-mode: " + target_path, 2};
    }
    if (is_read_only_tool(tool_name)) {
        return {HookDecision::Allow, "", 0};
    }

    HookOutcome deferred;
    deferred.action    = HookDecision::Defer;
    deferred.reason    = "Explicit approval required in --safe-mode for mutating/exec tool: " + tool_name;
    deferred.exit_code = 0;
    deferred.ask_id    = generate_safe_mode_ask_id(tool_name);
    return deferred;
}

HookOutcome SecurityModePolicy::evaluate_hook(SecurityMode mode,
                                              HookOrigin origin,
                                              bool is_pinned_and_verified) {
    if (origin == HookOrigin::InProcess) {
        return {HookDecision::Allow, "", 0};
    }
    if (mode == SecurityMode::SafeMode) {
        if (origin == HookOrigin::RepoLocal) {
            HookOutcome out;
            out.action        = HookDecision::Block;
            out.reason        = "All repo-local hooks are blocked in --safe-mode";
            out.exit_code     = 126;
            out.trust_blocked = true;
            return out;
        }
        return {HookDecision::Allow, "", 0};
    }
    if (mode == SecurityMode::Restricted) {
        if (origin == HookOrigin::RepoLocal && !is_pinned_and_verified) {
            HookOutcome out;
            out.action        = HookDecision::Block;
            out.reason        = "Unpinned repo-local hook disabled in --restricted mode";
            out.exit_code     = 126;
            out.trust_blocked = true;
            return out;
        }
        return {HookDecision::Allow, "", 0};
    }
    // Standard mode: still honors verified repo hooks if pinning enforced.
    if (origin == HookOrigin::RepoLocal && !is_pinned_and_verified) {
        HookOutcome out;
        out.action        = HookDecision::Block;
        out.reason        = "Unpinned repo-local hook blocked (trusted_hash required)";
        out.exit_code     = 126;
        out.trust_blocked = true;
        return out;
    }
    return {HookDecision::Allow, "", 0};
}

HookOutcome SecurityModePolicy::evaluate_mcp_server(SecurityMode mode,
                                                    const std::string& server_name,
                                                    bool is_trusted) {
    if (mode == SecurityMode::SafeMode && !is_trusted) {
        return {HookDecision::Block,
                "Untrusted MCP server blocked in --safe-mode: " + server_name, 2};
    }
    return {HookDecision::Allow, "", 0};
}

} // namespace wh
