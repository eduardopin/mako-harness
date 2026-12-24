#include "tools_internal.hpp"
#include "harness/diagnostics.hpp"
#include "harness/platform.hpp"
#include "harness/sandbox_otel.hpp"
#include "harness/sha256.hpp"

#include <atomic>
#include <filesystem>
#include <mutex>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

namespace wh {

ToolResult ToolRegistry::run_command(const std::string& cmd, int timeout_ms) const {
    ToolResult tr;
    tr.name = "run_command";
    tr.command_hint = cmd;

    if (cmd.empty()) {
        tr.exit_code = 1;
        tr.output = "Error: empty command";
        return tr;
    }

    const bool use_sandbox = sandbox_enabled_ || (security_mode_ != SecurityMode::Standard);

    if (use_sandbox) {
#if defined(__linux__)
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path raw_ws(workspace_dir_.empty() ? "." : workspace_dir_);
        fs::path canon_ws_path = fs::weakly_canonical(fs::absolute(raw_ws, ec), ec);
        const std::string ws_canon = (!ec && !canon_ws_path.empty()) ? canon_ws_path.string() : raw_ws.string();

        // Scoped private per-run temp dir (0700) so compilers/tools (g++, python3, mktemp)
        // have a writable TMPDIR while the rest of /tmp remains strictly blocked by Landlock.
        struct ScopedSandboxTmp {
            std::string dir;
            ~ScopedSandboxTmp() {
                if (!dir.empty()) {
                    std::error_code rm_ec;
                    std::filesystem::remove_all(dir, rm_ec);
                }
            }
        } scoped_tmp;

        {
            static std::atomic<uint64_t> s_tmp_seq{0};
            std::error_code tmp_ec;
            fs::path tmp_base = fs::temp_directory_path(tmp_ec);
            if (!tmp_ec && !tmp_base.empty()) {
                tmp_base = fs::weakly_canonical(tmp_base, tmp_ec);
                const auto pid = static_cast<unsigned long>(::getpid());
                for (int attempt = 0; attempt < 32; ++attempt) {
                    const uint64_t seq = s_tmp_seq.fetch_add(1, std::memory_order_relaxed) + 1;
                    std::string cand = (tmp_base / ("mako_sb_" + std::to_string(pid) + "_" + std::to_string(seq))).string();
                    if (::mkdir(cand.c_str(), 0700) == 0) {
                        scoped_tmp.dir = std::move(cand);
                        break;
                    }
                    if (errno != EEXIST) break;
                }
            }
        }

        KernelSandboxConfig kcfg;
        kcfg.enable_landlock                     = true;
        kcfg.enable_seccomp                      = true;
        kcfg.allow_unsupported_kernel_fallback   = (security_mode_ == SecurityMode::Standard);
        kcfg.landlock.workspace_dir              = ws_canon;
        kcfg.landlock.allow_default_system_ro    = true;
        kcfg.landlock.allow_execute_in_workspace = true;
        if (!scoped_tmp.dir.empty()) {
            kcfg.landlock.rw_paths.push_back(scoped_tmp.dir);
            kcfg.env_overrides.emplace_back("TMPDIR", scoped_tmp.dir);
            kcfg.env_overrides.emplace_back("TEMP", scoped_tmp.dir);
            kcfg.env_overrides.emplace_back("TMP", scoped_tmp.dir);
        }

        auto sres = run_sandboxed_exec(kcfg, {"/bin/sh", "-c", cmd}, ws_canon, timeout_ms);
        if (sres.fallback_used && !sres.warning.empty()) {
            static std::once_flag s_warn_once;
            const std::string warn_line = sres.warning + "\n";
            std::call_once(s_warn_once, [&warn_line]() {
                const ssize_t written = ::write(STDERR_FILENO, warn_line.data(), warn_line.size());
                (void)written;
            });
        }
        if (!sres.error.empty() && !sres.sandbox_applied && !sres.fallback_used) {
            tr.exit_code = (sres.exit_code > 0) ? sres.exit_code : 126;
            tr.output = "Error (sandboxed): " + sres.error;
            return tr;
        }
        if (!sres.error.empty() && sres.exit_code < 0) {
            tr.exit_code = 127;
            tr.output = "Error (sandboxed): " + sres.error;
            return tr;
        }
        tr.exit_code = sres.exit_code;
        tr.output = std::move(sres.stdout_output);
        if (!sres.error.empty()) {
            if (!tr.output.empty() && tr.output.back() != '\n') tr.output.push_back('\n');
            tr.output += "[" + sres.error + "]";
        }
#elif defined(_WIN32)
        if (security_mode_ != SecurityMode::Standard) {
            tr.exit_code = 126;
            tr.output = "Error (sandboxed): Kernel sandbox requires Linux";
            return tr;
        }
        auto pres = run_process_isolated("cmd.exe", {"/C", cmd}, workspace_dir_, {}, {}, "", nullptr, timeout_ms);
        if (pres.spawn_failed) {
            tr.exit_code = 127;
            tr.output = "Error: " + pres.error;
            return tr;
        }
        tr.exit_code = pres.exit_code;
        tr.output = pres.stdout_data;
        if (!pres.stderr_data.empty()) {
            if (!tr.output.empty() && tr.output.back() != '\n') tr.output.push_back('\n');
            tr.output += pres.stderr_data;
        }
        if (pres.timed_out) tr.output += "\n[timed out]";
#else
        if (security_mode_ != SecurityMode::Standard) {
            tr.exit_code = 126;
            tr.output = "Error (sandboxed): Kernel sandbox requires Linux";
            return tr;
        }
        static std::once_flag s_nonlinux_warn_once;
        std::call_once(s_nonlinux_warn_once, []() {
            const char msg[] = "[sandbox] Landlock unavailable on this kernel; running with Seccomp-BPF / fallback\n";
            const ssize_t written = ::write(STDERR_FILENO, msg, sizeof(msg) - 1);
            (void)written;
        });
        auto res = detail::run_process_with_stdin({"/bin/sh", "-c", cmd}, "", timeout_ms, workspace_dir_);
        if (!res.spawn_error.empty()) {
            tr.exit_code = 127;
            tr.output = "Error: " + res.spawn_error;
            return tr;
        }
        tr.exit_code = res.exit_code;
        tr.output = std::move(res.output);
        if (res.timed_out) {
            tr.output += "\n[timed out]";
        }
#endif
    } else {
#ifdef _WIN32
        auto pres = run_process_isolated("cmd.exe", {"/C", cmd}, workspace_dir_, {}, {}, "", nullptr, timeout_ms);
        if (pres.spawn_failed) {
            tr.exit_code = 127;
            tr.output = "Error: " + pres.error;
            return tr;
        }
        tr.exit_code = pres.exit_code;
        tr.output = pres.stdout_data;
        if (!pres.stderr_data.empty()) {
            if (!tr.output.empty() && tr.output.back() != '\n') tr.output.push_back('\n');
            tr.output += pres.stderr_data;
        }
        if (pres.timed_out) tr.output += "\n[timed out]";
#else
        auto res = detail::run_process_with_stdin({"/bin/sh", "-c", cmd}, "", timeout_ms, workspace_dir_);
        if (!res.spawn_error.empty()) {
            tr.exit_code = 127;
            tr.output = "Error: " + res.spawn_error;
            return tr;
        }
        tr.exit_code = res.exit_code;
        tr.output = std::move(res.output);
        if (res.timed_out) {
            tr.output += "\n[timed out]";
        }
#endif
    }

    // Ingestion-time log compression: build/test logs >80 lines offload raw output to
    // .mako/artifacts/<sha12>.txt and keep PASS/FAIL summary + error hunks + tail + [artifact:<sha12>].
    size_t line_count = 0;
    for (char c : tr.output) {
        if (c == '\n') ++line_count;
    }
    if (!tr.output.empty() && tr.output.back() != '\n') ++line_count;
    if (line_count > 80) {
        const std::string sha12 = Sha256::hash_hex(tr.output, 12);
        if (tools_detail::store_command_artifact(workspace_dir_, sha12, tr.output)) {
            const auto block = tr.exit_code != 0
                ? format_error_diagnostics_block(extract_error_diagnostics(tr.output)) : std::string{};
            auto lc = compress_log_for_ingestion(
                tr.output, sha12, ".mako/artifacts/" + sha12 + ".txt", 80);
            if (lc.compressed) {
                tr.output      = block + lc.text;
                tr.artifact_id = sha12;
                tr.pruned      = true;
            }
        }
    }
    return tr;
}

} // namespace wh
