#pragma once

#include <cstdint>
#include <sys/types.h>
#include <vector>

namespace wh::daemon {

struct DaemonRssSample {
    bool available = false;
    uint64_t daemon_rss_kib = 0;
    uint64_t children_rss_kib = 0;
    uint64_t total_rss_kib = 0;
    uint32_t sampled_children = 0;
};

DaemonRssSample sample_daemon_rss(pid_t self_pid, const std::vector<pid_t>& child_pids);

} // namespace wh::daemon
