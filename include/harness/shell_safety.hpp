#pragma once
// The single lexical shell classifier. The agent's run_command gate (ToolRegistry), the TUI `!cmd` and
// /bg paths, and remote Collie commands all decide with these two functions.
//
// It reads the command text; it does not execute or expand it. It is an approval gate, not a sandbox:
// a script file or an obfuscated program can still do anything the sandbox allows.

#include <string>

namespace wh {

// True when the command destroys data, changes privileges, stops processes, publishes, or reaches the
// network, also behind wrappers, chains, substitutions and quotes. Such a command needs approval.
bool is_destructive_shell_command(const std::string& cmd);

// True only for commands known to just read. Never true for a destructive command.
bool is_readonly_shell_command(const std::string& cmd);

} // namespace wh
