// Comprehensive unit tests for Workstream P1 (Cross-Platform OS Layer):
//   - Platform detection (WSL2, WSL1, native Linux, capabilities)
//   - Home directory & tilde expansion (~, ~/..., non-tilde, trailing slashes)
//   - Default state dir (XDG_STATE_HOME / HOME fallback) & Collie socket path
//   - Executable discovery in PATH (found, missing, explicit path)
//   - Isolated process execution (env_overrides, env_unset, parent env untouched,
//     stdin_data piping, live on_stdout_line streaming, stderr capture, cwd isolation,
//     zero shell injection, non-zero exit code, missing binary error, timeout kill)
//   - Cross-platform sample_machine_health() live smoke test

#include "harness/machine_monitor.hpp"
#include "harness/platform.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace {

int g_tests_run    = 0;
int g_tests_passed = 0;
int g_tests_failed = 0;

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        ++g_tests_run;                                                                        \
        if (cond) {                                                                           \
            ++g_tests_passed;                                                                 \
        } else {                                                                              \
            ++g_tests_failed;                                                                 \
            std::fprintf(stderr, "[FAIL] %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__,      \
                         #cond);                                                              \
        }                                                                                     \
    } while (0)

#if !defined(_WIN32)
// RAII helper to temporarily modify an env var in tests and always restore it.
struct ScopedEnvVar {
    std::string key;
    bool had_old = false;
    std::string old_val;

    explicit ScopedEnvVar(const char* k) : key(k) {
        const char* v = std::getenv(k);
        if (v != nullptr) {
            had_old = true;
            old_val = v;
        }
    }

    void set(const std::string& val) {
        ::setenv(key.c_str(), val.c_str(), 1);
    }

    void unset() {
        ::unsetenv(key.c_str());
    }

    ~ScopedEnvVar() {
        if (had_old) {
            ::setenv(key.c_str(), old_val.c_str(), 1);
        } else {
            ::unsetenv(key.c_str());
        }
    }
};
#endif

// ============================================================================
// 1. Platform Detection & Capabilities
// ============================================================================

void test_platform_classification() {
    // WSL2 kernel banner
    const std::string wsl2 =
        "Linux version 5.15.146.1-microsoft-standard-WSL2 (root@65c757a075e2) "
        "(gcc (GCC) 11.2.0, GNU ld (GNU Binutils) 2.37) #1 SMP Thu Jan 11 04:09:03 UTC 2024";
    CHECK(wh::classify_platform_from_proc_version(wsl2) == wh::PlatformKind::LinuxWSL);

    // WSL1 kernel banner (capitalized Microsoft, no "wsl")
    const std::string wsl1 =
        "Linux version 4.4.0-19041-Microsoft (Microsoft@Microsoft.com) "
        "(gcc version 5.4.0 (GCC) ) #4355-Microsoft Thu Apr 12 17:37:00 PST 2024";
    CHECK(wh::classify_platform_from_proc_version(wsl1) == wh::PlatformKind::LinuxWSL);

    // Custom kernel with WSL token only (case-insensitive)
    const std::string custom_wsl = "Linux version 6.6.10-custom-WsL-kernel #1 SMP";
    CHECK(wh::classify_platform_from_proc_version(custom_wsl) == wh::PlatformKind::LinuxWSL);

    // Native Ubuntu/Linux kernel banner
    const std::string native_linux =
        "Linux version 6.8.0-45-generic (buildd@lcy02-amd64-044) "
        "(x86_64-linux-gnu-gcc-13 (Ubuntu 13.2.0-23ubuntu4) 13.2.0) #45-Ubuntu SMP";
    CHECK(wh::classify_platform_from_proc_version(native_linux) == wh::PlatformKind::Linux);

    // Empty string defaults cleanly to Linux
    CHECK(wh::classify_platform_from_proc_version("") == wh::PlatformKind::Linux);

    // platform_kind_name check
    CHECK(std::string(wh::platform_kind_name(wh::PlatformKind::Linux)) == "Linux");
    CHECK(std::string(wh::platform_kind_name(wh::PlatformKind::LinuxWSL)) == "WSL2");
    CHECK(std::string(wh::platform_kind_name(wh::PlatformKind::MacOS)) == "macOS");
    CHECK(std::string(wh::platform_kind_name(wh::PlatformKind::Windows)) == "Windows");

    // Live detect_platform() & query_platform_capabilities()
    const wh::PlatformKind detected = wh::detect_platform();
#if defined(_WIN32)
    CHECK(detected == wh::PlatformKind::Windows);
#elif defined(__APPLE__)
    CHECK(detected == wh::PlatformKind::MacOS);
#else
    CHECK(detected == wh::PlatformKind::Linux || detected == wh::PlatformKind::LinuxWSL);
#endif

    const wh::PlatformCapabilities caps = wh::query_platform_capabilities();
    CHECK(caps.os == detected);
#if !defined(_WIN32)
    CHECK(caps.has_unix_sockets);
#endif
    CHECK(!caps.summary.empty());
    CHECK(caps.summary.find(wh::platform_kind_name(detected)) != std::string::npos);
}

// ============================================================================
// 2. Home Directory, Tilde Expansion, State Dir & Socket Path
// ============================================================================

void test_paths_and_state_dirs() {
    const std::string home = wh::home_directory();
    CHECK(!home.empty());
    CHECK(wh::expand_user_path("~") == home);
    CHECK(wh::expand_user_path("") == "");
    CHECK(wh::expand_user_path("/abs/path/file.txt") == "/abs/path/file.txt");
    CHECK(wh::expand_user_path("relative/path.txt") == "relative/path.txt");
    CHECK(wh::expand_user_path("~otheruser/config") == "~otheruser/config");

    const std::string expanded_sub = wh::expand_user_path("~/.config/warp-harness");
    CHECK(expanded_sub.rfind(home, 0) == 0);
    CHECK(expanded_sub.find("/.config/warp-harness") != std::string::npos);

#if !defined(_WIN32)
    // Test trailing slash normalization in HOME
    {
        ScopedEnvVar home_guard("HOME");
        home_guard.set("/tmp/wh_fake_home/");
        CHECK(wh::home_directory() == "/tmp/wh_fake_home/");
        CHECK(wh::expand_user_path("~/sub/dir") == "/tmp/wh_fake_home/sub/dir");
        CHECK(wh::expand_user_path("~") == "/tmp/wh_fake_home/");
    }

#if !defined(__APPLE__)
    // Linux/WSL XDG_STATE_HOME vs ~/.local/state fallback
    {
        ScopedEnvVar xdg_guard("XDG_STATE_HOME");
        ScopedEnvVar home_guard("HOME");
        home_guard.set("/tmp/wh_user_home");

        xdg_guard.set("/tmp/wh_custom_xdg/");
        CHECK(wh::default_state_dir() == "/tmp/wh_custom_xdg/warp-harness");
        CHECK(wh::default_collie_socket_path() == "/tmp/wh_custom_xdg/warp-harness/collie.sock");

        xdg_guard.unset();
        CHECK(wh::default_state_dir() == "/tmp/wh_user_home/.local/state/warp-harness");
        CHECK(wh::default_collie_socket_path() ==
              "/tmp/wh_user_home/.local/state/warp-harness/collie.sock");
    }
#endif
#endif

    // Live default_state_dir / default_collie_socket_path invariants
    const std::string state_dir = wh::default_state_dir();
    const std::string sock_path = wh::default_collie_socket_path();
    CHECK(!state_dir.empty());
    CHECK(state_dir.find("warp-harness") != std::string::npos);
    CHECK(sock_path.rfind(state_dir, 0) == 0);
    CHECK(sock_path.find("collie.sock") != std::string::npos);
}

// ============================================================================
// 3. Executable Discovery in PATH
// ============================================================================

void test_find_executable_in_path() {
    CHECK(wh::find_executable_in_path("").empty());
    CHECK(wh::find_executable_in_path("definitely_nonexistent_wh_binary_xyz_998877").empty());

#if !defined(_WIN32)
    const std::string sh_path = wh::find_executable_in_path("sh");
    CHECK(!sh_path.empty());
    CHECK(sh_path.size() >= 3);
    CHECK(sh_path.substr(sh_path.size() - 3) == "/sh");
    CHECK(::access(sh_path.c_str(), X_OK) == 0);

    // Explicit path lookup
    const std::string explicit_sh = wh::find_executable_in_path(sh_path);
    CHECK(explicit_sh == sh_path);

    // Directory path must NOT match as executable
    CHECK(wh::find_executable_in_path("/tmp").empty());
#endif
}

// ============================================================================
// 4. Isolated Process Execution
// ============================================================================

void test_run_process_isolated() {
#if !defined(_WIN32)
    // 4a. env_overrides injection & parent env untouched
    {
        ScopedEnvVar guard("WH_P1_INJECTED_ONLY");
        guard.unset();
        CHECK(std::getenv("WH_P1_INJECTED_ONLY") == nullptr);

        auto res = wh::run_process_isolated(
            "sh",
            {"-c", "printf '%s|%s' \"$WH_P1_INJECTED_ONLY\" \"$WH_P1_SECOND\""},
            "",
            {{"WH_P1_INJECTED_ONLY", "alpha_value"}, {"WH_P1_SECOND", "beta 42"}},
            {},
            "");

        CHECK(!res.spawn_failed);
        CHECK(!res.timed_out);
        CHECK(res.exit_code == 0);
        CHECK(res.stdout_data == "alpha_value|beta 42");
        CHECK(res.stderr_data.empty());
        // Parent process environment MUST remain completely untouched!
        CHECK(std::getenv("WH_P1_INJECTED_ONLY") == nullptr);
        CHECK(std::getenv("WH_P1_SECOND") == nullptr);
    }

    // 4b. env_unset strips variable in child while keeping parent intact
    {
        ScopedEnvVar guard("WH_P1_PARENT_SECRET");
        guard.set("must_stay_in_parent");

        auto res = wh::run_process_isolated(
            "sh",
            {"-c", "printf '[%s]' \"$WH_P1_PARENT_SECRET\""},
            "",
            {},
            {"WH_P1_PARENT_SECRET"},
            "");

        CHECK(!res.spawn_failed);
        CHECK(!res.timed_out);
        CHECK(res.exit_code == 0);
        CHECK(res.stdout_data == "[]");
        const char* after = std::getenv("WH_P1_PARENT_SECRET");
        CHECK(after != nullptr && std::string(after) == "must_stay_in_parent");
    }

    // 4c. env_overrides takes precedence over env_unset for the same key
    {
        ScopedEnvVar guard("WH_P1_REPLACE_KEY");
        guard.set("old_parent_val");

        auto res = wh::run_process_isolated(
            "sh",
            {"-c", "printf '%s' \"$WH_P1_REPLACE_KEY\""},
            "",
            {{"WH_P1_REPLACE_KEY", "new_child_val"}},
            {"WH_P1_REPLACE_KEY"},
            "");

        CHECK(res.exit_code == 0);
        CHECK(res.stdout_data == "new_child_val");
        const char* after = std::getenv("WH_P1_REPLACE_KEY");
        CHECK(after != nullptr && std::string(after) == "old_parent_val");
    }

    // 4d. stdin_data piping
    {
        const std::string payload = "line one\nline two\nline three with spaces 123!\n";
        auto res = wh::run_process_isolated("cat", {}, "", {}, {}, payload);
        CHECK(!res.spawn_failed);
        CHECK(!res.timed_out);
        CHECK(res.exit_code == 0);
        CHECK(res.stdout_data == payload);
        CHECK(res.stderr_data.empty());
    }

    // 4e. on_stdout_line live streaming (lines arrive as produced, not after exit)
    {
        std::vector<std::string> lines;
        std::vector<std::chrono::steady_clock::time_point> timestamps;

        auto res = wh::run_process_isolated(
            "sh",
            {"-c", "echo line_one; sleep 0.06; echo line_two; sleep 0.06; printf 'line_three'"},
            "",
            {},
            {},
            "",
            [&](const std::string& line) {
                lines.push_back(line);
                timestamps.push_back(std::chrono::steady_clock::now());
            },
            5000);

        CHECK(!res.spawn_failed);
        CHECK(!res.timed_out);
        CHECK(res.exit_code == 0);
        CHECK(lines.size() == 3);
        if (lines.size() == 3) {
            CHECK(lines[0] == "line_one");
            CHECK(lines[1] == "line_two");
            CHECK(lines[2] == "line_three");
            const auto delta_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      timestamps[2] - timestamps[0])
                                      .count();
            // Line 1 must have arrived well before line 3 (proving incremental streaming)
            CHECK(delta_ms >= 50);
        }
    }

    // 4f. Concurrent stdout & stderr capture
    {
        auto res = wh::run_process_isolated(
            "sh",
            {"-c", "echo out_hello; echo err_world >&2"},
            "",
            {},
            {},
            "");
        CHECK(res.exit_code == 0);
        CHECK(res.stdout_data == "out_hello\n");
        CHECK(res.stderr_data == "err_world\n");
    }

    // 4g. cwd isolation (child runs in /tmp while parent cwd is unchanged)
    {
        char before_cwd[4096] = {};
        CHECK(::getcwd(before_cwd, sizeof(before_cwd)) != nullptr);

        auto res = wh::run_process_isolated("pwd", {}, "/tmp", {}, {}, "");
        CHECK(!res.spawn_failed);
        CHECK(res.exit_code == 0);
        CHECK(res.stdout_data.find("tmp") != std::string::npos);

        char after_cwd[4096] = {};
        CHECK(::getcwd(after_cwd, sizeof(after_cwd)) != nullptr);
        CHECK(std::strcmp(before_cwd, after_cwd) == 0);
    }

    // 4h. Zero shell injection: metacharacters in args are passed verbatim
    {
        auto res = wh::run_process_isolated(
            "printf",
            {"%s", "; echo INJECTED && whoami"},
            "",
            {},
            {},
            "");
        CHECK(!res.spawn_failed);
        CHECK(res.exit_code == 0);
        CHECK(res.stdout_data == "; echo INJECTED && whoami");
    }

    // 4i. Non-zero exit code propagation
    {
        auto res = wh::run_process_isolated("sh", {"-c", "exit 42"}, "", {}, {}, "");
        CHECK(!res.spawn_failed);
        CHECK(!res.timed_out);
        CHECK(res.exit_code == 42);
    }

    // 4j. Missing binary reports spawn_failed = true with error
    {
        auto res = wh::run_process_isolated(
            "/nonexistent_wh_p1_binary_xyz_99999",
            {"--version"},
            "",
            {},
            {},
            "");
        CHECK(res.spawn_failed);
        CHECK(!res.timed_out);
        CHECK(res.exit_code == -1);
        CHECK(!res.error.empty());
    }

    // 4k. Invalid cwd reports spawn_failed = true with error
    {
        auto res = wh::run_process_isolated(
            "sh",
            {"-c", "echo hi"},
            "/nonexistent_wh_p1_dir_xyz_99999",
            {},
            {},
            "");
        CHECK(res.spawn_failed);
        CHECK(res.exit_code == -1);
        CHECK(!res.error.empty());
    }

    // 4l. Empty executable reports spawn_failed = true
    {
        auto res = wh::run_process_isolated("", {}, "", {}, {}, "");
        CHECK(res.spawn_failed);
        CHECK(!res.error.empty());
    }

    // 4m. timeout_ms kills a long-running child (and its sub-children) cleanly
    {
        const auto t0 = std::chrono::steady_clock::now();
        auto res = wh::run_process_isolated(
            "sh",
            {"-c", "echo started; sleep 30"},
            "",
            {},
            {},
            "",
            nullptr,
            150);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();

        CHECK(!res.spawn_failed);
        CHECK(res.timed_out);
        CHECK(res.exit_code == -1);
        CHECK(!res.error.empty());
        CHECK(elapsed_ms >= 100 && elapsed_ms < 3000);
    }
#endif
}

// ============================================================================
// 5. Cross-Platform Machine Health Smoke Test
// ============================================================================

void test_machine_health_live_smoke() {
    const wh::MachineHealth mh = wh::sample_machine_health();
    CHECK(mh.available);
    CHECK(mh.mem_total_bytes > 0);
    CHECK(mh.mem_used_pct >= 0.0f && mh.mem_used_pct <= 100.0f);
    CHECK(mh.pressure_level <= 2);
}

} // namespace

int main() {
    test_platform_classification();
    test_paths_and_state_dirs();
    test_find_executable_in_path();
    test_run_process_isolated();
    test_machine_health_live_smoke();

    std::printf("test_p1_platform: %d/%d checks passed (%d failed)\n",
                g_tests_passed, g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
