// MAKO Harness v4 — Phase 4 (Decision 2A): Standalone `mako-watchdog` Worker Process
#include "watchdog/watchdog_worker.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

void print_help(const char* prog) {
    std::fprintf(
        stdout,
        "Usage: %s [--socket <path>] [--idle-unload-ms <ms>] [--model <path>] [--foreground] [--help]\n"
        "\n"
        "MAKO Harness v4 on-demand advisory watchdog worker (AF_UNIX 0600 + SO_PEERCRED).\n"
        "Advisory-only invariant: can NEVER autonomously approve tools, edit files, or kill processes.\n"
        "\n"
        "Options:\n"
        "  --socket <path>        AF_UNIX 0600 socket path (default: $XDG_RUNTIME_DIR/mako/watchdog.sock)\n"
        "  --idle-unload-ms <ms>  Idle timeout before unloading model and exiting (default: 600000 ms)\n"
        "  --model <path>         Optional model artifact path for CpuSlmBackend\n"
        "  --foreground           Run in foreground (default)\n"
        "  -h, --help             Show this help message\n",
        prog ? prog : "mako-watchdog");
}

} // namespace

int main(int argc, char** argv) {
    wh::watchdog::WatchdogConfig cfg;
    cfg.handle_signals = true;
    cfg.exit_on_idle   = true;

    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
            print_help(argv[0]);
            return 0;
        }
        if (std::strcmp(arg, "--foreground") == 0) {
            continue;
        }
        if (std::strcmp(arg, "--socket") == 0) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "mako-watchdog: --socket requires a path argument\n");
                return 2;
            }
            cfg.socket_path = argv[++i];
            continue;
        }
        if (std::strcmp(arg, "--idle-unload-ms") == 0) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "mako-watchdog: --idle-unload-ms requires a millisecond value\n");
                return 2;
            }
            char* endp = nullptr;
            const unsigned long long val = std::strtoull(argv[++i], &endp, 10);
            if (!endp || *endp != '\0') {
                std::fprintf(stderr, "mako-watchdog: invalid --idle-unload-ms value\n");
                return 2;
            }
            cfg.idle_unload_ms = static_cast<uint64_t>(val);
            continue;
        }
        if (std::strcmp(arg, "--model") == 0) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "mako-watchdog: --model requires a path argument\n");
                return 2;
            }
            cfg.model_path = argv[++i];
            continue;
        }
        std::fprintf(stderr, "mako-watchdog: unknown option '%s'\n", arg);
        print_help(argv[0]);
        return 2;
    }

    wh::watchdog::WatchdogWorker worker(std::move(cfg));
    std::string err;
    if (!worker.start(&err)) {
        std::fprintf(stderr, "mako-watchdog: failed to start: %s\n", err.c_str());
        return 1;
    }

    return worker.run();
}
