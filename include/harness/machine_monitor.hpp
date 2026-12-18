#pragma once
// Pure C++20 read-only Linux /proc machine health & PSI telemetry for warp-harness.
// Inspired directly by eduardopin/agentcenter/src/machine.rs.
// Zero external dependencies, zero POSIX TTY / UI dependencies.

#include "types.hpp"

#include <cstdint>
#include <string>

namespace wh {

inline const char* pressure_level_name(uint8_t level) {
    switch (level) {
        case 0:  return "OK";
        case 1:  return "WARN";
        case 2:  return "STALL";
        default: return "UNKNOWN";
    }
}

MachineHealth parse_proc_meminfo_and_psi(const std::string& meminfo,
                                         const std::string& loadavg,
                                         const std::string& psi_mem,
                                         const std::string& psi_io);

MachineHealth sample_machine_health();

} // namespace wh
