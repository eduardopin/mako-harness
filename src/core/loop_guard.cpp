#include "harness/loop_guard.hpp"

#include "harness/json.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>

namespace wh {

namespace {

using Words = std::vector<std::string>;

bool is_space(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }
bool is_digit(char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; }
bool is_word_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

template <size_t N>
bool one_of(const std::string& w, const char* const (&list)[N]) {
    return std::any_of(std::begin(list), std::end(list), [&](const char* s) { return w == s; });
}

std::string basename_of(const std::string& w) {
    const size_t slash = w.find_last_of('/');
    return (slash == std::string::npos) ? w : w.substr(slash + 1);
}

// Splits into simple commands at unquoted | & ; and newline. Returns false when the line can write a
// file or run something this lexer cannot see (redirection, substitution, subshell, heredoc).
bool split_stages(std::string_view cmd, std::vector<Words>& stages) {
    Words cur;
    std::string tok;
    bool in_tok = false;
    auto flush_tok = [&]() {
        if (in_tok) cur.push_back(std::move(tok));
        tok.clear();
        in_tok = false;
    };
    auto flush_stage = [&]() {
        flush_tok();
        if (!cur.empty()) stages.push_back(std::move(cur));
        cur.clear();
    };

    char quote = '\0';
    for (size_t i = 0; i < cmd.size(); ++i) {
        const char c    = cmd[i];
        const char next = (i + 1 < cmd.size()) ? cmd[i + 1] : '\0';
        if (quote != '\0') {
            if (c == quote) { quote = '\0'; continue; }
            if (quote == '"') {
                if (c == '`' || (c == '$' && next == '(')) return false;
                if (c == '\\' && next != '\0') { tok.push_back(next); ++i; continue; }
            }
            tok.push_back(c);
            continue;
        }
        if (c == '\\' && next != '\0') {
            if (next != '\n') { tok.push_back(next); in_tok = true; }
            ++i;
            continue;
        }
        if (c == '\'' || c == '"') { quote = c; in_tok = true; continue; }
        if (c == '`' || c == '(' || c == ')') return false;
        if (c == '#' && !in_tok) {
            while (i + 1 < cmd.size() && cmd[i + 1] != '\n') ++i;
            continue;
        }
        if (c == '<') {
            if (next == '<' || next == '(') return false;
            flush_tok();
            continue;
        }
        if (c == '>' || (c == '&' && next == '>')) {
            // Only fd duplication (2>&1) and /dev/null keep the command read-only.
            if (in_tok && std::all_of(tok.begin(), tok.end(), is_digit)) { tok.clear(); in_tok = false; }
            size_t j = i + (c == '&' ? 2 : 1);
            if (j < cmd.size() && cmd[j] == '>') ++j;
            if (j + 1 < cmd.size() && cmd[j] == '&' && is_digit(cmd[j + 1])) { i = j + 1; continue; }
            while (j < cmd.size() && (cmd[j] == ' ' || cmd[j] == '\t')) ++j;
            static constexpr std::string_view kNull = "/dev/null";
            const size_t end = j + kNull.size();
            if (cmd.substr(j, kNull.size()) != kNull ||
                (end < cmd.size() && (is_word_char(cmd[end]) || cmd[end] == '/' || cmd[end] == '.'))) {
                return false;
            }
            flush_tok();
            i = end - 1;
            continue;
        }
        if (c == '|' || c == '&' || c == ';' || c == '\n') { flush_stage(); continue; }
        if (is_space(c)) { flush_tok(); continue; }
        tok.push_back(c);
        in_tok = true;
    }
    flush_stage();
    return true;
}

bool is_env_assignment(const std::string& w) {
    const size_t eq = w.find('=');
    return eq != std::string::npos && eq > 0 && !is_digit(w[0]) &&
           std::all_of(w.begin(), w.begin() + static_cast<std::ptrdiff_t>(eq), is_word_char);
}

bool sed_writes(const Words& w, size_t i) {
    for (; i < w.size(); ++i) {
        const std::string& a = w[i];
        if (a.rfind("--in-place", 0) == 0) return true;
        if (a.size() > 1 && a[0] == '-' && a[1] != '-') {
            for (size_t k = 1; k < a.size(); ++k) {
                if (a[k] == 'i') return true;
                if (a[k] == 'e' || a[k] == 'f' || a[k] == 'l') break; // the rest is the option value
            }
            continue;
        }
        // `1,5w out` / `s/a/b/w out` write a file from inside the script.
        for (size_t k = 0; k + 1 < a.size(); ++k) {
            if (a[k] == 'w' && a[k + 1] == ' ' &&
                (k == 0 || is_digit(a[k - 1]) || std::string_view("/$;{,").find(a[k - 1]) != std::string_view::npos)) {
                return true;
            }
        }
    }
    return false;
}

bool git_inspects(const Words& w, size_t i) {
    while (i < w.size() && !w[i].empty() && w[i][0] == '-') {
        i += (w[i] == "-C" || w[i] == "-c") ? 2 : 1;
    }
    if (i >= w.size()) return false;
    static constexpr const char* kSubs[] = {
        "status", "diff", "log", "show", "blame", "grep", "rev-parse", "rev-list", "ls-files",
        "ls-tree", "shortlog", "describe", "cat-file"};
    if (w[i] == "branch") {
        static constexpr const char* kList[] = {"-a", "-r", "-v", "-vv", "--list", "--show-current"};
        return std::all_of(w.begin() + static_cast<std::ptrdiff_t>(i) + 1, w.end(),
                           [](const std::string& a) { return one_of(a, kList); });
    }
    return one_of(w[i], kSubs) &&
           std::none_of(w.begin() + static_cast<std::ptrdiff_t>(i) + 1, w.end(),
                        [](const std::string& a) { return a.rfind("--output", 0) == 0; });
}

bool stage_inspects(const Words& w, size_t i = 0) {
    static constexpr const char* kPrefixes[] = {"do", "then", "else", "if", "while", "until", "!", "time", "command"};
    while (i < w.size() && (one_of(w[i], kPrefixes) || is_env_assignment(w[i]))) ++i;
    if (i >= w.size()) return true;

    const std::string prog = basename_of(w[i]);
    const auto args_begin  = w.begin() + static_cast<std::ptrdiff_t>(i) + 1;
    const auto any_arg     = [&](auto pred) { return std::any_of(args_begin, w.end(), pred); };

    static constexpr const char* kInspect[] = {
        "cat", "grep", "egrep", "fgrep", "zgrep", "head", "tail", "wc", "ls", "ll", "nl", "tac", "cut",
        "tr", "uniq", "column", "diff", "cmp", "comm", "stat", "file", "tree", "du", "df", "pwd", "echo",
        "printf", "true", "test", "[", "basename", "dirname", "realpath", "readlink", "which", "jq",
        "strings", "xxd", "od", "hexdump", "md5sum", "sha256sum", "cd", "for", "done", "fi"};
    if (one_of(prog, kInspect)) return true;
    if (prog == "rg") return !any_arg([](const std::string& a) { return a.rfind("--pre", 0) == 0; });
    if (prog == "sed") return !sed_writes(w, i + 1);
    if (prog == "git") return git_inspects(w, i + 1);
    if (prog == "sort") {
        return !any_arg([](const std::string& a) { return a.rfind("-o", 0) == 0 || a.rfind("--output", 0) == 0; });
    }
    if (prog == "awk" || prog == "gawk") {
        return !any_arg([](const std::string& a) {
            return a.find('>') != std::string::npos || a.find('|') != std::string::npos ||
                   a.find("system") != std::string::npos;
        });
    }
    if (prog == "find") {
        static constexpr const char* kWrites[] = {"-delete", "-fprint", "-fprint0", "-fprintf", "-fls"};
        static constexpr const char* kExec[]   = {"-exec", "-execdir", "-ok", "-okdir"};
        for (size_t k = i + 1; k < w.size(); ++k) {
            if (one_of(w[k], kWrites)) return false;
            if (one_of(w[k], kExec)) return stage_inspects(w, k + 1);
        }
        return true;
    }
    if (prog == "xargs") {
        size_t k = i + 1;
        while (k < w.size() && !w[k].empty() && w[k][0] == '-') {
            static constexpr const char* kValued[] = {"-n", "-I", "-P", "-L", "-d"};
            k += one_of(w[k], kValued) ? 2 : 1;
        }
        return stage_inspects(w, k);
    }
    if (prog == "timeout") {
        size_t k = i + 1;
        while (k < w.size() && !w[k].empty() && w[k][0] == '-') ++k;
        return k + 1 < w.size() && stage_inspects(w, k + 1);
    }
    return false;
}

std::string shell_command_of(const ToolCall& call) {
    Json args;
    if (!Json::try_parse(call.arguments_json, args) || !args.is_object()) return {};
    for (const char* key : {"cmd", "command"}) {
        if (args.has(key) && args.get(key).is_string()) return args.get(key).as_str();
    }
    return {};
}

enum class CallEffect { Inspect, Neutral, Poll, Progress };

CallEffect effect_of(const ToolCall& call) {
    static constexpr const char* kInspect[] = {
        "read_file", "read_file_hashline", "list_files", "search_files", "grep_files", "grep_search",
        "find_files", "read_artifact", "repo_map", "lsp_definition", "lsp_symbols"};
    static constexpr const char* kNeutral[] = {"tool_search", "load_skill", "memory_recall", "update_steps",
                                             "lsp_diagnostics"};
    if (one_of(call.name, kInspect)) return CallEffect::Inspect;
    if (one_of(call.name, kNeutral)) return CallEffect::Neutral;
    if (call.name == "run_command") {
        const auto cmd = shell_command_of(call);
        if (is_poll_shell_command(cmd)) return CallEffect::Poll;
        if (is_inspection_shell_command(cmd)) return CallEffect::Inspect;
    }
    return CallEffect::Progress;
}

} // namespace

bool is_poll_shell_command(std::string_view cmd) {
    std::vector<Words> stages;
    if (!split_stages(cmd, stages)) return false;
    bool poll = false;
    for (const auto& w : stages) {
        const auto prog = basename_of(w.front());
        if ((prog == "sleep" && w.size() > 1) || prog == "wait" ||
            (prog == "gh" && w.size() >= 3 && w[1] == "run" && w[2] == "watch") ||
            (prog == "kubectl" && w.size() >= 3 && w[1] == "rollout" && w[2] == "status") ||
            (prog == "docker" && w.size() >= 2 && w[1] == "wait")) {
            poll = true;
        } else if (!stage_inspects(w)) {
            return false;
        }
    }
    return poll;
}

bool is_inspection_shell_command(std::string_view cmd) {
    std::vector<Words> stages;
    return split_stages(cmd, stages) && !stages.empty() &&
           std::all_of(stages.begin(), stages.end(), [](const Words& w) { return stage_inspects(w); });
}

std::string shell_command_template(std::string_view cmd) {
    std::string out;
    out.reserve(cmd.size());
    for (size_t i = 0; i < cmd.size(); ++i) {
        const char c = cmd[i];
        if (c == '"' || c == '\'') {
            size_t j = i + 1;
            while (j < cmd.size() && cmd[j] != c) j += (c == '"' && cmd[j] == '\\') ? 2 : 1;
            out += "<STR>";
            i = j;
        } else if (is_digit(c) && (i == 0 || !is_word_char(cmd[i - 1]))) {
            while (i + 1 < cmd.size() && is_digit(cmd[i + 1])) ++i;
            out += "<NUM>";
        } else if (is_space(c)) {
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

LoopGuard::RoundVerdict LoopGuard::observe_round(const std::vector<ToolCall>& calls) {
    bool progressed = false;
    bool polling = false;
    bool inspected  = false;
    bool comparable = !calls.empty();
    std::vector<std::string> templates;
    for (const auto& c : calls) {
        const CallEffect e = effect_of(c);
        progressed |= (e == CallEffect::Progress);
        polling |= (e == CallEffect::Poll);
        inspected  |= (e == CallEffect::Inspect);
        comparable &= (e == CallEffect::Inspect || c.name == "run_command" ||
                       (e == CallEffect::Neutral && c.name != "update_steps"));
        if (e == CallEffect::Inspect) {
            templates.push_back(c.name == "run_command" ? shell_command_template(shell_command_of(c)) : std::string{});
        }
    }

    // Compare complete, ordered batches so parallel reads count as one round.
    round_results_.clear();
    if (polling) comparable = false;
    results_pending_ = comparable ? calls.size() : 0;
    if (!comparable) {
        identical_rounds_ = 0;
        last_results_.clear();
    }

    RoundVerdict v;
    if (!polling || progressed) poll_rounds_ = 0;
    if (polling && !progressed) {
        // The batch at the cap still runs. Only the following round loses tools.
        if (++poll_rounds_ >= kMaxPollRounds) {
            v.force_wrapup = true;
            v.warning = "[MAKO:LOOP_GUARD] Limite de " + std::to_string(kMaxPollRounds) +
                        " rodadas de espera atingido. Resuma o ultimo estado observado.";
        }
        return v;
    }
    if (progressed) {
        last_template_.clear();
        consecutive_same_template_   = 0;
        consecutive_readonly_rounds_ = 0;
        return v;
    }
    if (!inspected) return v;

    ++consecutive_readonly_rounds_;
    const bool repeats = !last_template_.empty() &&
                         std::find(templates.begin(), templates.end(), last_template_) != templates.end();
    if (repeats) {
        ++consecutive_same_template_;
    } else {
        // Native read tools have an empty template: they end a shell streak without starting one.
        last_template_             = templates.back();
        consecutive_same_template_ = last_template_.empty() ? 0u : 1u;
    }

    v.force_wrapup = consecutive_same_template_ >= kTemplateForceStrikes ||
                     consecutive_readonly_rounds_ >= kReadonlyForceRounds;
    std::string what;
    if (consecutive_same_template_ >= kTemplateWarnStrikes) {
        what = std::to_string(consecutive_same_template_) + " comandos seguidos com a mesma estrutura (" +
               last_template_.substr(0, 120) + ")";
    } else if (consecutive_readonly_rounds_ >= kReadonlyWarnRounds) {
        what = std::to_string(consecutive_readonly_rounds_) + " rodadas seguidas so de leitura";
    }
    if (!what.empty()) {
        v.warning = "[MAKO:LOOP_GUARD] " + what +
                    " sem nenhuma edicao ou teste. PARE a inspecao repetitiva: aplique uma edicao concreta "
                    "(edit_file / write_file), rode um teste, ou entregue agora a resposta final.";
    }
    return v;
}

std::string LoopGuard::observe_result(const ToolCall& call, const std::string& output, int exit_code) {
    Json args;
    const std::string canonical =
        Json::try_parse(call.arguments_json, args) ? args.dump() : call.arguments_json;
    const auto effect = effect_of(call);
    const std::string key = call.name + '\n' + canonical;
    if (exit_code != 0) {
        if (key != last_failure_) {
            last_failure_ = key;
            failure_strikes_ = 0;
        }
        ++failure_strikes_;
    } else if (effect == CallEffect::Progress || key == last_failure_) {
        // A failed build is not progress. A successful edit invalidates the old failure.
        last_failure_.clear();
        failure_strikes_ = 0;
    }
    if (effect == CallEffect::Poll && exit_code == 0) return {};
    const std::string sig = call.name + '\n' + Sha256::hash_hex(canonical, 32) + '\n' +
                            std::to_string(exit_code) + '\n' + Sha256::hash_hex(output, 32);

    if (results_pending_ > 0) {
        round_results_ += sig + '\n';
        if (--results_pending_ == 0) {
            identical_rounds_ = round_results_ == last_results_ ? identical_rounds_ + 1 : 1;
            last_results_ = std::move(round_results_);
        }
    }

    const auto it          = seen_results_.find(sig);
    const uint32_t strikes = (it == seen_results_.end() ? 0u : it->second) + 1u;
    // State may have changed, so earlier reads are fresh again; only the call itself stays comparable.
    if (effect == CallEffect::Progress) seen_results_.clear();
    seen_results_[sig] = strikes;
    if (exit_code != 0 && failure_strikes_ >= 2) {
        return "[MAKO:LOOP_GUARD] " + call.name + " com os mesmos argumentos falhou " +
               std::to_string(failure_strikes_) + " vezes consecutivas. NAO repita a chamada. "
               "Edite o codigo (edit_file / write_file) ou mude de abordagem.";
    }
    if (strikes < kNoopStrikes) return {};

    return "[MAKO:LOOP_GUARD] Chamada identica repetida (" + std::to_string(strikes) + "x): " + call.name +
           " com os mesmos argumentos devolveu exatamente a mesma saida (exit=" + std::to_string(exit_code) +
           "), ou seja, efeito zero. NAO repita: inspecione com read_file, edite com edit_file ou mude de abordagem.";
}

} // namespace wh
