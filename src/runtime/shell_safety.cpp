#include "harness/shell_safety.hpp"

#include "harness/config.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <initializer_list>
#include <sstream>
#include <vector>

namespace wh {

namespace {

std::vector<std::string> split_ws_tokens(const std::string& s) {
    std::vector<std::string> toks;
    std::istringstream iss(s);
    std::string tok;
    while (iss >> tok) toks.push_back(tok);
    return toks;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string cmd_basename(const std::string& tok) {
    size_t sl = tok.rfind('/');
    return (sl == std::string::npos) ? tok : tok.substr(sl + 1);
}

// Splits on every operator that starts another command, including a single '&', subshells and
// command substitution. It ignores quoting on purpose: `bash -c 'a; rm b'` must yield `rm b` too.
struct ShellSegment {
    std::string text;
    bool        after_pipe = false;  // a '|' stands between this segment and the previous one
};

std::vector<ShellSegment> split_shell_segments(const std::string& cmd) {
    std::vector<ShellSegment> segs;
    std::string cur;
    bool after_pipe = false;
    auto flush = [&]() {
        std::string t = trim_ws(cur);
        if (!t.empty()) {
            segs.push_back({std::move(t), after_pipe});
            after_pipe = false;
        }
        cur.clear();
    };
    for (size_t i = 0; i < cmd.size(); ++i) {
        const char c = cmd[i];
        const bool dup_fd = c == '&' && i > 0 && (cmd[i - 1] == '>' || cmd[i - 1] == '<');  // 2>&1
        if (dup_fd) {
            cur.push_back(c);
        } else if (c == ';' || c == '\n' || c == '\r' || c == '|' || c == '&' || c == '(' || c == ')' || c == '`') {
            flush();
            after_pipe = after_pipe || c == '|';
        } else {
            cur.push_back(c);
        }
    }
    flush();
    return segs;
}

template <size_t N>
bool is_one_of(const std::string& s, const char* const (&list)[N]) {
    for (const char* item : list) {
        if (s == item) return true;
    }
    return false;
}

// `'rm'`, `"rm"` and `\rm` all run rm.
std::string strip_shell_quoting(const std::string& tok) {
    std::string out;
    for (char c : tok) {
        if (c != '\'' && c != '"' && c != '\\') out.push_back(c);
    }
    return out;
}

std::vector<std::string> unquoted_tokens(const std::string& s) {
    std::vector<std::string> toks;
    for (const auto& raw : split_ws_tokens(s)) {
        std::string t = strip_shell_quoting(raw);
        if (!t.empty()) toks.push_back(std::move(t));
    }
    return toks;
}

// Index of the command word, after leading assignments (A=1) and redirections (2>/dev/null, > log).
size_t command_word_index(const std::vector<std::string>& toks) {
    size_t i = 0;
    while (i < toks.size()) {
        const std::string& t = toks[i];
        const size_t redir = t.find_first_not_of("0123456789");
        if (redir != std::string::npos && (t[redir] == '>' || t[redir] == '<')) {
            const bool operand_next = t.back() == '>' || t.back() == '<' || t.back() == '&';  // `2>& 1`
            i += operand_next ? 2 : 1;
        } else if (t.find('=') != std::string::npos && t[0] != '-') {
            ++i;
        } else {
            break;
        }
    }
    return i;
}

// Commands and shell keywords whose arguments are, or contain, another command.
bool runs_another_command(const std::string& w0) {
    static constexpr const char* kWrappers[] = {
        "env", "sh", "bash", "dash", "zsh", "ksh", "fish", "eval", "exec", "command", "builtin",
        "nohup", "setsid", "nice", "ionice", "chrt", "taskset", "timeout", "time", "stdbuf", "xargs",
        "parallel", "watch", "flock", "busybox", "toybox", "chroot", "unshare", "nsenter", "strace",
        "script", "then", "do", "else", "elif", "if", "while", "until", "!", "{", "trap", "function",
        "coproc"
    };
    return is_one_of(w0, kWrappers);
}

bool is_shell_name(const std::string& w0) {
    static constexpr const char* kShells[] = {"sh", "bash", "dash", "zsh", "ksh", "fish"};
    return is_one_of(w0, kShells);
}

std::string command_name(const std::string& tok) {
    return to_lower_ascii(cmd_basename(tok.substr(0, tok.find_first_of("<>"))));  // `rm>log x`
}

// `command -v curl` only asks where curl is. `command` must be the command word itself, at most after shell
// keywords: in `env -u command -v rm x` it is an operand and rm runs.
bool is_command_lookup(const std::vector<std::string>& toks, size_t idx, size_t k) {
    static constexpr const char* kKeywords[] = {"if", "elif", "while", "until", "then", "do", "else", "!", "{"};
    if (k < idx + 2 || (toks[k - 1] != "-v" && toks[k - 1] != "-V") || toks[k - 2] != "command") return false;
    for (size_t i = idx; i + 2 < k; ++i) {
        if (!is_one_of(toks[i], kKeywords)) return false;
    }
    return true;
}

// `perl -e CODE`, `python3 -c CODE`: the arguments are a program that can start others.
bool runs_inline_code(const std::vector<std::string>& toks, size_t idx) {
    static constexpr const char* kInterpreters[] = {"perl", "ruby", "node", "php", "lua"};
    const std::string w0 = command_name(toks[idx]);
    if (!is_one_of(w0, kInterpreters) && w0.rfind("python", 0) != 0) return false;
    for (size_t k = idx + 1; k < toks.size(); ++k) {
        const std::string& t = toks[k];
        if (t == "--eval" || t == "--print") return true;
        if (t.size() > 1 && t[0] == '-' && t[1] != '-' && std::strchr("ceEpr", t.back())) return true;
    }
    return false;
}

// The command a wrapper starts is a variable: `eval $X`, `sh -c "$X"`, `timeout 5 $X`.
bool wraps_unknown_command(const std::vector<std::string>& toks, size_t idx) {
    for (size_t k = idx + 1; k < toks.size(); ++k) {
        const std::string& t = toks[k];
        if (t[0] == '-' || t.find('=') != std::string::npos || std::isdigit(static_cast<unsigned char>(t[0]))) continue;
        if (runs_another_command(command_name(t))) continue;
        const std::string name = cmd_basename(t);
        return name.size() > 1 && name[0] == '$';
    }
    return false;
}

bool has_side_effect_option(const std::string& w0, const std::vector<std::string>& toks);

// Programs that print, search or read what their arguments name, so `grep "rm -rf" f` runs nothing.
bool only_mentions_arguments(const std::vector<std::string>& toks, size_t idx) {
    static constexpr const char* kText[] = {"echo", "printf", "grep", "egrep", "fgrep", "rg", "which", "whereis",
                                            "ls", "cat", "head", "tail", "wc", "stat", "file"};
    static constexpr const char* kGitText[] = {"commit", "log", "grep", "show", "diff", "tag", "blame"};
    const std::string w0 = command_name(toks[idx]);
    if (has_side_effect_option(w0, toks)) return false;  // `git grep -O'rm -rf'` does run it
    if (is_one_of(w0, kText)) return true;
    return w0 == "git" && idx + 1 < toks.size() && is_one_of(to_lower_ascii(toks[idx + 1]), kGitText);
}

// A destructive command spelled out in the arguments of a program this file does not know as a wrapper:
// `docker exec c rm -rf /x`, `perl -e 'system "rm -rf x"'`. The word alone is not enough (`make rm`).
bool is_destructive_phrase_at(const std::vector<std::string>& toks, size_t k) {
    const std::string w = command_name(toks[k].substr(toks[k].find_last_of("=!") + 1));  // --exec=rm
    if (w == "shutdown" || w == "reboot") return true;
    if (k + 1 >= toks.size()) return false;
    const std::string next = to_lower_ascii(toks[k + 1]);
    const bool short_opts  = next.size() > 1 && next[0] == '-' && next[1] != '-';
    if (w == "rm") return (short_opts && next.find_first_of("rf") != std::string::npos) ||
                          next == "--recursive" || next == "--force";
    if (w == "dd") return next.rfind("if=", 0) == 0 || next.rfind("of=", 0) == 0;
    if (w == "chmod") return next == "777" || (short_opts && k + 2 < toks.size() && toks[k + 2] == "777");
    if (w == "kill") return next == "-9" || next == "-kill";
    if (w == "git") return next == "push" || (k + 2 < toks.size() &&
                           ((next == "reset" && toks[k + 2] == "--hard") ||
                            (next == "clean" && toks[k + 2].rfind("-f", 0) == 0)));
    static constexpr const char* kWithArgument[] = {"sudo", "mkfs", "chown", "killall", "pkill", "curl", "wget",
                                                    "ssh", "scp", "rsync"};
    return is_one_of(w, kWithArgument) || w.rfind("mkfs.", 0) == 0;
}

// `> /dev/sda`, with any spacing or quoting
bool redirects_to_disk_device(const std::string& cmd) {
    static constexpr const char* kDisks[] = {"/dev/sd", "/dev/hd", "/dev/vd", "/dev/nvme", "/dev/mmcblk"};
    for (size_t p = cmd.find('>'); p != std::string::npos; p = cmd.find('>', p + 1)) {
        const size_t t = cmd.find_first_not_of(" \t>|&'\"\\", p);
        if (t == std::string::npos) return false;
        for (const char* d : kDisks) {
            if (cmd.compare(t, std::strlen(d), d) == 0) return true;
        }
    }
    return false;
}

// Undo two spellings the shell removes before it looks for the command: line continuations and $IFS.
std::string join_shell_words(std::string s) {
    auto replace_all = [&s](const std::string& from, const std::string& to) {
        for (size_t p = s.find(from); p != std::string::npos; p = s.find(from, p + to.size())) {
            s.replace(p, from.size(), to);
        }
    };
    replace_all("\\\r\n", "");
    replace_all("\\\n", "");
    replace_all("${IFS}", " ");
    replace_all("$IFS", " ");
    return s;
}

// Judges the command that starts at toks[idx]; it does not look inside wrappers.
bool is_destructive_at(const std::vector<std::string>& toks, size_t idx) {
    static constexpr const char* kAlwaysDestructive[] = {
        "rm", "rmdir", "mv", "chmod", "chown", "chgrp", "dd", "mkfs", "fdisk",
        "parted", "shred", "truncate", "kill", "pkill", "killall", "sudo", "su",
        "doas", "reboot", "shutdown", "halt", "poweroff", "systemctl", "unlink",
        "curl", "wget", "ssh", "scp", "rsync"  // they send or fetch data outside the workspace
    };
    const std::string w0 = command_name(toks[idx]);
    if (is_one_of(w0, kAlwaysDestructive) || w0.rfind("mkfs.", 0) == 0) return true;

    if (w0 == "git") {
        // Skip git's global options: `git -C dir reset --hard` is still a reset.
        size_t s = idx + 1;
        while (s < toks.size() && toks[s][0] == '-') {
            const bool takes_value = toks[s] == "-C" || toks[s] == "-c" || toks[s] == "--git-dir" ||
                                     toks[s] == "--work-tree" || toks[s] == "--namespace";
            if (toks[s] == "-c" && s + 1 < toks.size() && toks[s + 1].find("=!") != std::string::npos) {
                return true;  // -c alias.x='!any command'
            }
            s += takes_value ? 2 : 1;
        }
        if (s >= toks.size()) return false;
        const std::string sub = to_lower_ascii(toks[s]);
        if (sub == "reset" || sub == "clean" || sub == "push" || sub == "rebase" ||
            sub == "filter-branch" || sub == "prune") {
            return true;
        }
        if (sub == "remote") {
            size_t action = s + 1;
            while (action < toks.size() && (toks[action] == "-v" || toks[action] == "--verbose")) ++action;
            if (action < toks.size() && to_lower_ascii(toks[action]) == "show") {
                // Only -n before the option terminator requests cached remote information.
                for (size_t k = action + 1; k < toks.size() && toks[k] != "--"; ++k) {
                    if (toks[k] == "-n") return false;
                }
                return true;
            }
        }
        if (sub == "grep") {  // -O<program> / --open-files-in-pager=<program>
            for (size_t k = s + 1; k < toks.size(); ++k) {
                const bool bundle = toks[k].size() > 1 && toks[k][0] == '-' && toks[k][1] != '-';
                const size_t opt = bundle ? toks[k].find_first_of("OefABCm") : std::string::npos;
                if (toks[k].rfind("--op", 0) == 0 || (opt != std::string::npos && toks[k][opt] == 'O')) return true;
            }
        }
        if (sub == "branch") {
            for (size_t k = s + 1; k < toks.size(); ++k) {
                const bool bundle = toks[k].size() > 1 && toks[k][0] == '-' && toks[k][1] != '-';
                if ((bundle && toks[k].find_first_of("dDmMfC") != std::string::npos) ||  // also -vD, -dr
                    // git accepts unique abbreviations: --delete, --move, --force, --copy
                    toks[k].rfind("--d", 0) == 0 || toks[k].rfind("--mo", 0) == 0 ||
                    toks[k].rfind("--forc", 0) == 0 || toks[k].rfind("--cop", 0) == 0) {
                    return true;
                }
            }
        }
        if (sub == "restore") {  // discards changes, unless it only unstages
            bool staged = false, worktree = false;
            for (size_t k = s + 1; k < toks.size(); ++k) {
                staged   = staged || toks[k] == "--staged" || toks[k] == "-S";
                worktree = worktree || toks[k] == "--worktree" || toks[k] == "-W";
            }
            return !staged || worktree;
        }
        if (sub == "checkout") {
            for (size_t k = s + 1; k < toks.size(); ++k) {
                if (toks[k] == "--" || toks[k] == "-f" || toks[k] == "--force" || toks[k] == ".") {
                    return true;
                }
            }
        }
        if (sub == "stash" && s + 1 < toks.size()) {
            const std::string st_act = to_lower_ascii(toks[s + 1]);
            if (st_act == "drop" || st_act == "clear") return true;
        }
    }
    if (w0 == "rg") {
        for (size_t k = idx + 1; k < toks.size(); ++k) {
            if (toks[k] == "--pre" || toks[k].rfind("--pre=", 0) == 0 || toks[k].rfind("--hostname-bin", 0) == 0) {
                return true;  // rg runs that program
            }
        }
    }
    if (w0 == "find") {
        for (size_t k = idx + 1; k < toks.size(); ++k) {
            if (toks[k] == "-delete" || toks[k] == "-exec" || toks[k] == "-execdir" || toks[k] == "-ok" ||
                toks[k] == "-okdir" || toks[k] == "-fls" || toks[k].rfind("-fprint", 0) == 0) {
                return true;
            }
        }
    }
    if (w0 == "sed") {
        for (size_t k = idx + 1; k < toks.size(); ++k) {
            if (toks[k].rfind("-i", 0) == 0 || toks[k] == "--in-place") return true;
        }
    }
    return false;
}

// Options that make an otherwise read-only command run a program or write a file.
bool has_side_effect_option(const std::string& w0, const std::vector<std::string>& toks) {
    auto long_opt = [&](std::initializer_list<const char*> prefixes) {
        for (size_t k = 1; k < toks.size(); ++k) {
            for (const char* p : prefixes) {
                if (toks[k].rfind(p, 0) == 0) return true;
            }
        }
        return false;
    };
    // Short options can be bundled (`tree -ao f`). A letter in `takes_value` ends the bundle.
    auto short_opt = [&](char opt, const char* takes_value = "") {
        for (size_t k = 1; k < toks.size(); ++k) {
            const std::string& t = toks[k];
            if (t.size() < 2 || t[0] != '-' || t[1] == '-') continue;
            for (size_t c = 1; c < t.size(); ++c) {
                if (t[c] == opt) return true;
                if (std::strchr(takes_value, t[c])) break;
            }
        }
        return false;
    };
    if (w0 == "env") return toks.size() > 1;  // `env cmd` runs cmd
    if (w0 == "rg" || w0 == "tree" || w0 == "date" || w0 == "file" || w0 == "git" || w0 == "find") {
        // `rg $X`, or `find . -{delete,print}` where sh is bash, may expand to any option. HEAD@{1} is fine.
        for (const auto& t : toks) {
            if (t.find('$') != std::string::npos) return true;
            const size_t brace = t.find('{');
            if (brace != std::string::npos && (brace == 0 || t[brace - 1] != '@')) return true;
        }
    }
    if (w0 == "rg")   return long_opt({"--pre", "--hostname-bin"});
    if (w0 == "tree") return short_opt('o') || long_opt({"--o"});
    if (w0 == "date") return short_opt('s', "Idfr") || long_opt({"--s"});
    if (w0 == "file") return short_opt('C') || long_opt({"--c"});
    // git accepts abbreviated long options: --output, --open-files-in-pager, --ext-diff
    if (w0 == "git")  return short_opt('O') || long_opt({"--ou", "--op", "--ext"});
    return false;
}

// `git branch` lists; with a bare name, or any other option, it creates, moves or deletes.
bool is_listing_git_branch(const std::vector<std::string>& toks) {
    static constexpr const char* kPlain[] = {"-a", "-r", "-v", "-vv", "-av", "-avv", "-rv", "-rvv", "--all",
                                             "--remotes", "--verbose", "--show-current"};
    bool filters = false;
    bool has_name = false;
    for (size_t k = 2; k < toks.size(); ++k) {
        const std::string& t = toks[k];
        if (is_one_of(t, kPlain) || t.rfind("--sort=", 0) == 0 || t.rfind("--format=", 0) == 0 ||
            t.rfind("--color", 0) == 0 || t == "--no-color") continue;
        if (t == "-l" || t == "--list" || t == "--contains" || t == "--no-contains" || t == "--merged" ||
            t == "--no-merged" || t == "--points-at") {
            filters = true;
        } else if (t[0] == '-') {
            return false;
        } else {
            has_name = true;
        }
    }
    return filters || !has_name;
}

} // namespace

std::vector<std::string> normalized_shell_commands(const std::string& cmd) {
    std::vector<std::string> commands;
    for (const auto& segment : split_shell_segments(join_shell_words(cmd))) {
        const auto tokens = unquoted_tokens(segment.text);
        size_t word = command_word_index(tokens);
        if (word >= tokens.size()) continue;
        auto append = [&](size_t start) {
            auto text = cmd_basename(tokens[start]);
            for (size_t i = start + 1; i < tokens.size(); ++i) text += " " + tokens[i];
            commands.push_back(std::move(text));
        };
        append(word);
        // Also consider the program after a common wrapper, e.g. env FOO=1 command ...
        if (!runs_another_command(command_name(tokens[word]))) continue;
        while (++word < tokens.size()) {
            const auto& t = tokens[word];
            if (t.starts_with('-') || t.find('=') != std::string::npos ||
                runs_another_command(command_name(t))) continue;
            append(word);
            break;
        }
    }
    return commands;
}

bool is_destructive_shell_command(const std::string& cmd) {
    const std::string trimmed = trim_ws(join_shell_words(cmd));
    if (trimmed.empty()) return false;
    if (redirects_to_disk_device(trimmed)) return true;

    for (const auto& segment : split_shell_segments(trimmed)) {
        const std::string& seg = segment.text;
        auto toks = unquoted_tokens(seg);
        const size_t idx = command_word_index(toks);
        // X='rm -rf y'; eval $X  -- the value is a command for later
        for (size_t k = 0; k < std::min(idx, toks.size()); ++k) {
            if (is_destructive_phrase_at(toks, k)) return true;
        }
        if (idx >= toks.size()) continue;
        if (is_destructive_at(toks, idx)) return true;

        const std::string w0 = command_name(toks[idx]);
        if (segment.after_pipe && is_shell_name(w0)) return true;  // the shell runs what it reads
        if (w0.size() > 1 && w0[0] == '$') return true;  // the command itself is unknown: $X file
        if (w0 == "env") {
            for (auto& t : toks) {  // env -S'rm x', env --split-string='rm x'
                if (t.rfind("-S", 0) == 0) t.erase(0, 2);
                else if (t.rfind("--split-string=", 0) == 0) t.erase(0, 15);
            }
        }
        // In A='b c' rm x the tokens do not tell where the value ends.
        const bool quoted_prefix = idx > 0 && seg.find_first_of("'\"\\") != std::string::npos;
        const bool wrapper = runs_another_command(w0);
        if (wrapper && wraps_unknown_command(toks, idx)) return true;
        if (quoted_prefix || wrapper || runs_inline_code(toks, idx)) {
            // The wrapped command can start at any later word, depending on the wrapper's options.
            // The scan is quadratic, so a huge command asks instead of freezing the UI.
            if (toks.size() > 2000) return true;
            for (size_t k = idx + 1; k < toks.size(); ++k) {
                if (is_command_lookup(toks, idx, k)) continue;
                if (is_destructive_at(toks, k)) return true;
                if (segment.after_pipe && is_shell_name(command_name(toks[k]))) return true;  // | env bash
            }
        }
        if (!only_mentions_arguments(toks, idx)) {
            for (size_t k = idx + 1; k < toks.size(); ++k) {
                if (!is_command_lookup(toks, idx, k) && is_destructive_phrase_at(toks, k)) return true;
            }
        }
    }
    return false;
}

bool is_readonly_shell_command(const std::string& cmd) {
    std::string trimmed = trim_ws(cmd);
    if (trimmed.empty()) return false;
    if (is_destructive_shell_command(trimmed)) return false;

    // Disallow redirection, chaining, piping, or command substitution on zero-approval fast path.
    if (trimmed.find('>') != std::string::npos || trimmed.find('<') != std::string::npos ||
        trimmed.find(';') != std::string::npos || trimmed.find('|') != std::string::npos ||
        trimmed.find('&') != std::string::npos || trimmed.find('`') != std::string::npos ||
        trimmed.find("$(") != std::string::npos || trimmed.find('\n') != std::string::npos ||
        trimmed.find('\r') != std::string::npos) {
        return false;
    }

    auto toks = unquoted_tokens(trimmed);  // the shell removes quotes too: rg "--pre" x
    if (toks.empty()) return false;
    std::string w0 = to_lower_ascii(cmd_basename(toks[0]));
    // A path names a program the user may not expect (./ls); only the system directories are trusted.
    if (toks[0].find('/') != std::string::npos && toks[0] != "/bin/" + w0 && toks[0] != "/usr/bin/" + w0) {
        return false;
    }
    if (has_side_effect_option(w0, toks)) return false;

    static const std::vector<std::string> kSafeReadOnly = {
        "ls", "ll", "la", "pwd", "cat", "head", "tail", "wc", "find", "grep",
        "egrep", "fgrep", "rg", "stat", "file", "tree", "df", "du", "uname",
        "env", "printenv", "which", "whereis", "whoami", "id", "date", "uptime",
        "free", "nproc", "ps", "echo", "printf", "realpath", "readlink",
        "dirname", "basename", "md5sum", "sha256sum", "lsblk", "lscpu"
    };
    for (const auto& s : kSafeReadOnly) {
        if (w0 == s) return true;
    }
    if (w0 == "git" && toks.size() >= 2) {
        std::string sub = to_lower_ascii(toks[1]);
        if (sub == "status" || sub == "log" || sub == "diff" || sub == "show" ||
            sub == "rev-parse" || sub == "ls-files" || sub == "describe" ||
            sub == "shortlog" || sub == "blame" || sub == "grep") {
            return true;
        }
        if (sub == "branch") return is_listing_git_branch(toks);
        if (sub == "remote") {
            if (toks.size() == 2) return true;
            std::string rsub = to_lower_ascii(toks[2]);
            if (rsub == "-v" || rsub == "--verbose") return toks.size() == 3;  // `git remote -v rm x` removes
            return rsub == "get-url" || rsub == "show";
        }
        if (sub == "tag") {
            for (size_t k = 2; k < toks.size(); ++k) {
                if (toks[k] == "-d" || toks[k] == "-f" || toks[k] == "--delete") return false;
            }
            return toks.size() <= 3 && (toks.size() == 2 || toks[2] == "-l" || toks[2] == "--list");
        }
    }
    return false;
}

} // namespace wh
