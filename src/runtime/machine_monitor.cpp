#include "harness/machine_monitor.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <utility>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <mach/vm_statistics.h>
#include <sys/sysctl.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace wh {

namespace {

bool parse_ascii_u64(const std::string& s, uint64_t& out) {
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
    uint64_t val = 0;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
        uint64_t digit = static_cast<uint64_t>(s[i] - '0');
        if (val > (UINT64_MAX - digit) / 10ull) {
            val = UINT64_MAX;
        } else {
            val = val * 10ull + digit;
        }
        ++i;
    }
    out = val;
    return true;
}

bool parse_ascii_float(const std::string& s, float& out) {
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i >= s.size()) return false;

    bool neg = false;
    if (s[i] == '-') {
        neg = true;
        ++i;
    } else if (s[i] == '+') {
        ++i;
    }

    bool any_digit = false;
    double val = 0.0;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
        any_digit = true;
        val = val * 10.0 + static_cast<double>(s[i] - '0');
        ++i;
    }
    if (i < s.size() && s[i] == '.') {
        ++i;
        double scale = 0.1;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
            any_digit = true;
            val += static_cast<double>(s[i] - '0') * scale;
            scale *= 0.1;
            ++i;
        }
    }
    if (!any_digit) return false;

    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
        size_t exp_pos = i + 1;
        bool exp_neg = false;
        if (exp_pos < s.size() && (s[exp_pos] == '-' || s[exp_pos] == '+')) {
            exp_neg = (s[exp_pos] == '-');
            ++exp_pos;
        }
        int exp_val = 0;
        bool exp_digits = false;
        while (exp_pos < s.size() && std::isdigit(static_cast<unsigned char>(s[exp_pos]))) {
            exp_digits = true;
            if (exp_val < 1000) exp_val = exp_val * 10 + (s[exp_pos] - '0');
            ++exp_pos;
        }
        if (exp_digits) {
            val *= std::pow(10.0, exp_neg ? -exp_val : exp_val);
        }
    }

    if (neg) val = -val;
    if (!std::isfinite(val)) return false;
    out = static_cast<float>(val);
    return true;
}

std::pair<bool, std::pair<float, float>> parse_psi_avg10(const std::string& content) {
    bool parsed_any = false;
    float some10 = 0.0f;
    float full10 = 0.0f;

    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        std::istringstream ls(line);
        std::string kind;
        if (!(ls >> kind)) continue;
        if (kind != "some" && kind != "full") continue;

        std::string tok;
        while (ls >> tok) {
            constexpr const char* kPrefix = "avg10=";
            if (tok.rfind(kPrefix, 0) == 0) {
                float v = 0.0f;
                if (parse_ascii_float(tok.substr(6), v)) {
                    if (v < 0.0f) v = 0.0f;
                    if (kind == "some") some10 = v;
                    else                full10 = v;
                    parsed_any = true;
                }
                break;
            }
        }
    }
    return {parsed_any, {some10, full10}};
}

std::string read_proc_file_optional(const char* path) {
    std::ifstream f(path, std::ios::in | std::ios::binary);
    if (!f.is_open()) return {};

    std::string out;
    char buf[4096];
    while (f) {
        f.read(buf, sizeof(buf));
        std::streamsize n = f.gcount();
        if (n > 0) out.append(buf, static_cast<size_t>(n));
    }
    return out;
}

} // namespace

MachineHealth parse_proc_meminfo_and_psi(const std::string& meminfo,
                                         const std::string& loadavg,
                                         const std::string& psi_mem,
                                         const std::string& psi_io) {
    MachineHealth mh;

    bool has_mem_total = false;
    bool has_mem_avail = false;
    bool has_mem_free  = false;
    uint64_t mem_free_kb = 0;

    // 1. Parse /proc/meminfo (values in kB -> bytes)
    {
        std::istringstream iss(meminfo);
        std::string line;
        while (std::getline(iss, line)) {
            const size_t colon = line.find(':');
            if (colon == std::string::npos) continue;

            std::string key = line.substr(0, colon);
            size_t ks = 0;
            while (ks < key.size() && std::isspace(static_cast<unsigned char>(key[ks]))) ++ks;
            size_t ke = key.size();
            while (ke > ks && std::isspace(static_cast<unsigned char>(key[ke - 1]))) --ke;
            key = key.substr(ks, ke - ks);

            uint64_t kb = 0;
            if (!parse_ascii_u64(line.substr(colon + 1), kb)) continue;

            if (key == "MemTotal") {
                mh.mem_total_bytes = kb * 1024ull;
                has_mem_total = true;
            } else if (key == "MemAvailable") {
                mh.mem_avail_bytes = kb * 1024ull;
                has_mem_avail = true;
            } else if (key == "MemFree") {
                mem_free_kb = kb;
                has_mem_free = true;
            } else if (key == "SwapTotal") {
                mh.swap_total_bytes = kb * 1024ull;
            } else if (key == "SwapFree") {
                mh.swap_free_bytes = kb * 1024ull;
            }
        }
    }

    if (has_mem_total && !has_mem_avail && has_mem_free) {
        mh.mem_avail_bytes = mem_free_kb * 1024ull;
    }

    if (mh.mem_total_bytes > 0) {
        const uint64_t used = (mh.mem_total_bytes >= mh.mem_avail_bytes)
                                  ? (mh.mem_total_bytes - mh.mem_avail_bytes)
                                  : 0ull;
        const double pct = 100.0 * static_cast<double>(used) / static_cast<double>(mh.mem_total_bytes);
        mh.mem_used_pct = static_cast<float>(std::clamp(pct, 0.0, 100.0));
    }

    if (mh.swap_total_bytes > 0) {
        const uint64_t swap_used = (mh.swap_total_bytes >= mh.swap_free_bytes)
                                       ? (mh.swap_total_bytes - mh.swap_free_bytes)
                                       : 0ull;
        const double pct = 100.0 * static_cast<double>(swap_used) / static_cast<double>(mh.swap_total_bytes);
        mh.swap_used_pct = static_cast<float>(std::clamp(pct, 0.0, 100.0));
    }

    // 2. Parse /proc/loadavg (load_1m load_5m ...)
    bool has_loadavg = false;
    {
        std::istringstream iss(loadavg);
        std::string t1, t2;
        if (iss >> t1) {
            float v1 = 0.0f;
            if (parse_ascii_float(t1, v1)) {
                mh.load_1m = std::max(0.0f, v1);
                has_loadavg = true;
            }
            if (iss >> t2) {
                float v2 = 0.0f;
                if (parse_ascii_float(t2, v2)) {
                    mh.load_5m = std::max(0.0f, v2);
                }
            }
        }
    }

    // 3. Parse /proc/pressure/memory and /proc/pressure/io
    const auto [has_psi_mem, mem_psi] = parse_psi_avg10(psi_mem);
    mh.psi_mem_some10 = mem_psi.first;
    mh.psi_mem_full10 = mem_psi.second;

    const auto [has_psi_io, io_psi] = parse_psi_avg10(psi_io);
    mh.psi_io_some10 = io_psi.first;

    mh.available = (mh.mem_total_bytes > 0) || has_loadavg || has_psi_mem || has_psi_io;

    // 4. Pressure classification (AgentCenter thresholds)
    if (mh.psi_mem_full10 >= 5.0f || mh.psi_mem_some10 >= 25.0f || mh.mem_used_pct >= 92.0f) {
        mh.pressure_level = 2; // STALL
    } else if (mh.psi_mem_some10 >= 5.0f || mh.mem_used_pct >= 80.0f || mh.swap_used_pct >= 50.0f) {
        mh.pressure_level = 1; // WARN
    } else {
        mh.pressure_level = 0; // OK
    }

    return mh;
}

MachineHealth sample_machine_health() {
#if defined(__APPLE__)
    MachineHealth mh;

    int mib[2] = {CTL_HW, HW_MEMSIZE};
    uint64_t total_mem = 0;
    size_t len = sizeof(total_mem);
    if (::sysctl(mib, 2, &total_mem, &len, nullptr, 0) == 0 && total_mem > 0) {
        mh.mem_total_bytes = total_mem;
        mh.available = true;
    }

    vm_size_t page_size = 4096;
    host_page_size(mach_host_self(), &page_size);
    vm_statistics64_data_t vm_stat{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64,
                          reinterpret_cast<host_info64_t>(&vm_stat), &count) == KERN_SUCCESS) {
        const uint64_t ps = static_cast<uint64_t>(page_size);
        const uint64_t avail_pages =
            static_cast<uint64_t>(vm_stat.free_count) +
            static_cast<uint64_t>(vm_stat.inactive_count) +
            static_cast<uint64_t>(vm_stat.purgeable_count);
        uint64_t avail_bytes = avail_pages * ps;
        if (mh.mem_total_bytes > 0 && avail_bytes > mh.mem_total_bytes) {
            avail_bytes = mh.mem_total_bytes;
        }
        mh.mem_avail_bytes = avail_bytes;
        if (mh.mem_total_bytes > 0) {
            const uint64_t used = mh.mem_total_bytes - mh.mem_avail_bytes;
            const double pct = 100.0 * static_cast<double>(used) / static_cast<double>(mh.mem_total_bytes);
            mh.mem_used_pct = static_cast<float>(std::clamp(pct, 0.0, 100.0));
        }
        mh.available = true;
    }

    int swap_mib[2] = {CTL_VM, VM_SWAPUSAGE};
    struct xsw_usage swap_info{};
    size_t swap_len = sizeof(swap_info);
    if (::sysctl(swap_mib, 2, &swap_info, &swap_len, nullptr, 0) == 0 && swap_info.xsu_total > 0) {
        mh.swap_total_bytes = static_cast<uint64_t>(swap_info.xsu_total);
        mh.swap_free_bytes  = static_cast<uint64_t>(swap_info.xsu_avail);
        const uint64_t swap_used = (mh.swap_total_bytes >= mh.swap_free_bytes)
                                       ? (mh.swap_total_bytes - mh.swap_free_bytes)
                                       : 0ull;
        const double pct = 100.0 * static_cast<double>(swap_used) / static_cast<double>(mh.swap_total_bytes);
        mh.swap_used_pct = static_cast<float>(std::clamp(pct, 0.0, 100.0));
    }

    double loads[3] = {0.0, 0.0, 0.0};
    int nloads = ::getloadavg(loads, 3);
    if (nloads >= 1) {
        mh.load_1m = static_cast<float>(std::max(0.0, loads[0]));
        mh.available = true;
    }
    if (nloads >= 2) {
        mh.load_5m = static_cast<float>(std::max(0.0, loads[1]));
    }

    if (mh.mem_used_pct >= 92.0f) {
        mh.pressure_level = 2; // STALL
    } else if (mh.mem_used_pct >= 80.0f || mh.swap_used_pct >= 50.0f) {
        mh.pressure_level = 1; // WARN
    } else {
        mh.pressure_level = 0; // OK
    }

    return mh;
#elif defined(_WIN32)
    MachineHealth mh;
    MEMORYSTATUSEX st{};
    st.dwLength = sizeof(st);
    if (::GlobalMemoryStatusEx(&st)) {
        mh.available       = true;
        mh.mem_total_bytes = static_cast<uint64_t>(st.ullTotalPhys);
        mh.mem_avail_bytes = static_cast<uint64_t>(st.ullAvailPhys);
        if (mh.mem_total_bytes > 0) {
            const uint64_t used = (mh.mem_total_bytes >= mh.mem_avail_bytes)
                                      ? (mh.mem_total_bytes - mh.mem_avail_bytes)
                                      : 0ull;
            const double pct = 100.0 * static_cast<double>(used) / static_cast<double>(mh.mem_total_bytes);
            mh.mem_used_pct = static_cast<float>(std::clamp(pct, 0.0, 100.0));
        } else {
            mh.mem_used_pct = static_cast<float>(std::clamp<DWORD>(st.dwMemoryLoad, 0, 100));
        }

        if (st.ullTotalPageFile > st.ullTotalPhys) {
            mh.swap_total_bytes = static_cast<uint64_t>(st.ullTotalPageFile - st.ullTotalPhys);
            const uint64_t avail_pf = static_cast<uint64_t>(st.ullAvailPageFile);
            const uint64_t used_pf  = (st.ullTotalPageFile >= avail_pf)
                                          ? static_cast<uint64_t>(st.ullTotalPageFile - avail_pf)
                                          : 0ull;
            const uint64_t used_phys = (mh.mem_total_bytes >= mh.mem_avail_bytes)
                                           ? (mh.mem_total_bytes - mh.mem_avail_bytes)
                                           : 0ull;
            const uint64_t swap_used = (used_pf > used_phys) ? (used_pf - used_phys) : 0ull;
            mh.swap_free_bytes = (mh.swap_total_bytes >= swap_used)
                                     ? (mh.swap_total_bytes - swap_used)
                                     : 0ull;
            if (mh.swap_total_bytes > 0) {
                const double pct = 100.0 * static_cast<double>(swap_used) /
                                   static_cast<double>(mh.swap_total_bytes);
                mh.swap_used_pct = static_cast<float>(std::clamp(pct, 0.0, 100.0));
            }
        }

        if (mh.mem_used_pct >= 92.0f) {
            mh.pressure_level = 2; // STALL
        } else if (mh.mem_used_pct >= 80.0f || mh.swap_used_pct >= 50.0f) {
            mh.pressure_level = 1; // WARN
        } else {
            mh.pressure_level = 0; // OK
        }
    }
    return mh;
#else
    const std::string meminfo = read_proc_file_optional("/proc/meminfo");
    const std::string loadavg = read_proc_file_optional("/proc/loadavg");
    const std::string psi_mem = read_proc_file_optional("/proc/pressure/memory");
    const std::string psi_io  = read_proc_file_optional("/proc/pressure/io");
    return parse_proc_meminfo_and_psi(meminfo, loadavg, psi_mem, psi_io);
#endif
}

} // namespace wh
