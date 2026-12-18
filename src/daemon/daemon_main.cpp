#include "daemon/ipc_protocol.hpp"
#include "daemon/mako_daemon.hpp"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

void print_help(const char* prog) {
    std::fprintf(stdout,
                 "Usage: %s [--socket <path>] [--db <path>] [--foreground] [--help]\n"
                 "\n"
                 "MAKO Harness v4 session & PTY daemon (mako-ipc v%d over AF_UNIX).\n"
                 "\n"
                 "Options:\n"
                 "  --socket <path>   AF_UNIX socket path (default: $XDG_RUNTIME_DIR/mako/daemon.sock)\n"
                 "  --db <path>       SQLite WAL persistence DB path (default: <socket_dir>/mako.db)\n"
                 "  --foreground      Run in foreground (default)\n"
                 "  -h, --help        Show this help message\n",
                 prog ? prog : "mako-daemon",
                 wh::daemon::kIpcProtocolVersion);
}

} // namespace

int main(int argc, char** argv) {
    wh::daemon::DaemonConfig cfg;
    cfg.handle_signals = true;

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
                std::fprintf(stderr, "mako-daemon: --socket requires a path argument\n");
                return 2;
            }
            cfg.socket_path = argv[++i];
            continue;
        }
        if (std::strcmp(arg, "--db") == 0) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "mako-daemon: --db requires a path argument\n");
                return 2;
            }
            cfg.db_path = argv[++i];
            continue;
        }
        std::fprintf(stderr, "mako-daemon: unknown option '%s'\n", arg);
        print_help(argv[0]);
        return 2;
    }

    wh::daemon::MakoDaemon daemon(std::move(cfg));
    std::string err;
    if (!daemon.start(&err)) {
        std::fprintf(stderr, "mako-daemon: failed to start: %s\n", err.c_str());
        return 1;
    }

    return daemon.run();
}
