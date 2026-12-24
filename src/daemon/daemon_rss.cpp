#include "daemon/daemon_rss.hpp"

#ifdef __linux__
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#endif

namespace wh::daemon {
#ifdef __linux__
namespace {
std::optional<uint64_t> start_ticks(const std::string& root) {
    std::ifstream in(root + "stat");
    std::string stat;
    // comm (field 2) can itself contain closing parentheses, spaces and newlines.
    if (!std::getline(in, stat, '\0')) return {};
    const auto end = stat.rfind(')');
    if (end == std::string::npos) return {};
    std::istringstream fields(stat.substr(end + 1));
    std::string field;
    for (int i = 3; i < 22; ++i) if (!(fields >> field)) return {};
    uint64_t ticks;
    if (!(fields >> ticks)) return {};
    return ticks;
}

std::optional<uint64_t> read_rss(const std::string& root) {
    std::ifstream in(root + "status");
    std::string line;
    while (std::getline(in, line)) {
        if (!line.starts_with("VmRSS:")) continue;
        std::istringstream value(line.substr(6));
        uint64_t kib;
        std::string unit;
        if (value >> kib >> unit && unit == "kB") return kib;
        break;
    }
    return {};
}
} // namespace
#endif

DaemonRssSample sample_daemon_rss(pid_t self_pid, const std::vector<pid_t>& child_pids) {
    DaemonRssSample sample;
#ifdef __linux__
    std::set<std::pair<pid_t, uint64_t>> seen;
    auto sample_once = [&](pid_t pid) -> std::optional<uint64_t> {
        if (pid <= 0) return {};
        const auto root = "/proc/" + std::to_string(pid) + "/";
        auto start = start_ticks(root);
        if (!start || !seen.emplace(pid, *start).second) return {};
        auto rss = read_rss(root);
        // Discard a child that exited or whose PID changed owners during the read.
        if (!rss || start_ticks(root) != start) return {};
        return rss;
    };
    auto daemon = sample_once(self_pid);
    if (!daemon) return sample;
    sample.available = true;
    sample.daemon_rss_kib = *daemon;
    for (pid_t pid : child_pids) {
        if (auto rss = sample_once(pid)) {
            sample.children_rss_kib += *rss;
            ++sample.sampled_children;
        }
    }
    sample.total_rss_kib = sample.daemon_rss_kib + sample.children_rss_kib;
#endif
    return sample;
}
} // namespace wh::daemon
