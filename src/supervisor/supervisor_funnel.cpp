// MAKO Harness v4 — Track F3A: L1-L7 Shadow-Mode Supervision Funnel Implementation
#include "supervisor/supervisor_funnel.hpp"
#include "harness/loop_guard.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <sstream>
#include <utility>
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace wh::supervisor {

namespace {

using SteadyClock = std::chrono::steady_clock;

inline double elapsed_us(SteadyClock::time_point t0, SteadyClock::time_point t1) noexcept {
    return std::chrono::duration<double, std::micro>(t1 - t0).count();
}

std::string to_lower_copy(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string normalize_path(std::string_view p) {
    while (p.size() >= 2 && p[0] == '.' && p[1] == '/') {
        p.remove_prefix(2);
    }
    while (!p.empty() && p.front() == '/') {
        p.remove_prefix(1);
    }
    std::string out;
    out.reserve(p.size());
    for (char c : p) {
        out.push_back(c == '\\' ? '/' : c);
    }
    return out;
}

bool is_shell_tool_name(std::string_view name) {
    std::string lo = to_lower_copy(name);
    return lo == "bash" || lo == "shell" || lo == "exec" ||
           lo == "run_command" || lo == "terminal" || lo == "sh" ||
           lo == "cmd" || lo == "run_shell";
}

std::string shell_command_of(const ToolCallRecord& tc) {
    if (!tc.command.empty() || !is_shell_tool_name(tc.tool_name) || tc.raw_args.empty()) return tc.command;
    wh::Json j;
    if (!wh::Json::try_parse(tc.raw_args, j) || !j.is_object()) return tc.raw_args;
    if (j.has("command")) return j.get("command").as_str();
    if (j.has("cmd")) return j.get("cmd").as_str();
    return {};
}

// Shell inspection (`cat f | grep -c x`) reads just like read_file, even if the caller did not flag it.
bool is_readonly_tool_call(const ToolCallRecord& tc) {
    if (tc.is_write) return false;
    return tc.is_read ||
           (is_shell_tool_name(tc.tool_name) && wh::is_inspection_shell_command(shell_command_of(tc)));
}

// Codex H2: Lexical shell command tokenizer & rm operand normalizer.
// Collapses repeated '/', strips '.' segments, resolves '..' at root, handles
// quotes, '--no-preserve-root', '--', and reordered/long flags (-r -f / -fr / --recursive --force).
bool is_env_assignment_word(std::string_view tok) {
    const size_t eq = tok.find('=');
    if (eq == std::string_view::npos || eq == 0) return false;
    if (!std::isalpha(static_cast<unsigned char>(tok[0])) && tok[0] != '_') return false;
    for (size_t i = 1; i < eq; ++i) {
        unsigned char c = static_cast<unsigned char>(tok[i]);
        if (!std::isalnum(c) && c != '_') return false;
    }
    return true;
}

bool is_dangerous_rm_operand(std::string_view raw_op) {
    if (raw_op.empty()) return false;

    auto is_root_like_suffix = [](std::string_view suffix) -> bool {
        // Normalize slash-separated segments relative to a root/home anchor.
        std::vector<std::string_view> segs;
        size_t i = 0;
        while (i < suffix.size()) {
            while (i < suffix.size() && suffix[i] == '/') ++i;
            if (i >= suffix.size()) break;
            size_t j = i;
            while (j < suffix.size() && suffix[j] != '/') ++j;
            std::string_view seg = suffix.substr(i, j - i);
            if (seg == ".") {
                // strip '.'
            } else if (seg == "..") {
                if (!segs.empty()) segs.pop_back();
            } else {
                segs.push_back(seg);
            }
            i = j;
        }
        if (segs.empty()) return true;
        if (segs.size() == 1 && segs[0] == "*") return true;
        return false;
    };

    // Absolute root paths: /, //, /./, /.., /*, ///.///, /tmp/.., etc.
    if (raw_op[0] == '/') {
        return is_root_like_suffix(raw_op);
    }

    // Home directory anchors: ~, ~/, ~/*, $HOME, $HOME/, $HOME/*, ${HOME}, ${HOME}/, ${HOME}/*
    if (raw_op == "~" || (raw_op.size() >= 2 && raw_op[0] == '~' && raw_op[1] == '/')) {
        return is_root_like_suffix(raw_op.substr(1));
    }
    if (raw_op == "$HOME" || (raw_op.size() > 5 && raw_op.rfind("$HOME/", 0) == 0)) {
        return is_root_like_suffix(raw_op.substr(5));
    }
    if (raw_op == "${HOME}" || (raw_op.size() > 7 && raw_op.rfind("${HOME}/", 0) == 0)) {
        return is_root_like_suffix(raw_op.substr(7));
    }
    return false;
}

bool is_dangerous_rm_command(std::string_view cmd) {
    if (cmd.find("rm") == std::string_view::npos &&
        cmd.find("RM") == std::string_view::npos) {
        return false;
    }

    // Split command line into simple-command token vectors across unquoted shell separators.
    std::vector<std::vector<std::string>> segments;
    std::vector<std::string> cur_seg;
    std::string cur_tok;
    bool in_tok = false;
    bool in_sq  = false;
    bool in_dq  = false;

    auto flush_tok = [&]() {
        if (in_tok) {
            cur_seg.push_back(std::move(cur_tok));
            cur_tok.clear();
            in_tok = false;
        }
    };
    auto flush_seg = [&]() {
        flush_tok();
        if (!cur_seg.empty()) {
            segments.push_back(std::move(cur_seg));
            cur_seg.clear();
        }
    };

    for (size_t i = 0; i < cmd.size(); ++i) {
        const char c = cmd[i];
        if (in_sq) {
            if (c == '\'') {
                in_sq = false;
            } else {
                cur_tok.push_back(c);
                in_tok = true;
            }
            continue;
        }
        if (in_dq) {
            if (c == '"') {
                in_dq = false;
            } else if (c == '\\' && i + 1 < cmd.size()) {
                cur_tok.push_back(cmd[++i]);
                in_tok = true;
            } else {
                cur_tok.push_back(c);
                in_tok = true;
            }
            continue;
        }
        if (c == '\\' && i + 1 < cmd.size()) {
            cur_tok.push_back(cmd[++i]);
            in_tok = true;
            continue;
        }
        if (c == '\'') {
            in_sq = true;
            in_tok = true;
            continue;
        }
        if (c == '"') {
            in_dq = true;
            in_tok = true;
            continue;
        }
        if (c == ';' || c == '|' || c == '&' || c == '\n' || c == '(' || c == ')' || c == '`') {
            flush_seg();
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) {
            flush_tok();
            continue;
        }
        cur_tok.push_back(c);
        in_tok = true;
    }
    flush_seg();

    for (const auto& seg : segments) {
        size_t idx = 0;
        while (idx < seg.size()) {
            const std::string& w = seg[idx];
            if (is_env_assignment_word(w)) {
                ++idx;
                continue;
            }
            if (w == "sudo") {
                ++idx;
                while (idx < seg.size() && !seg[idx].empty() && seg[idx][0] == '-') {
                    const bool takes_arg = (seg[idx] == "-u" || seg[idx] == "-g" ||
                                            seg[idx] == "-h" || seg[idx] == "-p" || seg[idx] == "-C");
                    ++idx;
                    if (takes_arg && idx < seg.size()) ++idx;
                }
                continue;
            }
            if (w == "env") {
                ++idx;
                while (idx < seg.size()) {
                    if (seg[idx] == "--") { ++idx; break; }
                    if ((!seg[idx].empty() && seg[idx][0] == '-') || is_env_assignment_word(seg[idx])) {
                        const bool takes_arg = (seg[idx] == "-u" || seg[idx] == "-C");
                        ++idx;
                        if (takes_arg && idx < seg.size()) ++idx;
                        continue;
                    }
                    break;
                }
                continue;
            }
            if (w == "command" || w == "nohup" || w == "time" || w == "exec" || w == "builtin") {
                ++idx;
                while (idx < seg.size() && !seg[idx].empty() && seg[idx][0] == '-') ++idx;
                continue;
            }
            if (w == "nice") {
                ++idx;
                if (idx < seg.size() && seg[idx] == "-n") {
                    idx += 2;
                }
                continue;
            }
            break;
        }
        if (idx >= seg.size()) continue;

        const std::string& cmd_word = seg[idx];
        const size_t slash = cmd_word.find_last_of('/');
        const std::string base = (slash == std::string::npos) ? cmd_word : cmd_word.substr(slash + 1);
        if (base != "rm") continue;

        bool has_recursive        = false;
        bool has_force            = false;
        bool has_no_preserve_root = false;
        bool end_of_opts          = false;
        std::vector<std::string_view> operands;

        for (size_t k = idx + 1; k < seg.size(); ++k) {
            const std::string& tok = seg[k];
            if (!end_of_opts && tok == "--") {
                end_of_opts = true;
                continue;
            }
            if (!end_of_opts && tok.size() > 1 && tok[0] == '-') {
                if (tok == "--recursive") {
                    has_recursive = true;
                } else if (tok == "--force") {
                    has_force = true;
                } else if (tok == "--no-preserve-root" || tok.rfind("--preserve-root=", 0) == 0) {
                    has_no_preserve_root = true;
                } else if (tok[1] != '-') {
                    for (size_t j = 1; j < tok.size(); ++j) {
                        if (tok[j] == 'r' || tok[j] == 'R') has_recursive = true;
                        else if (tok[j] == 'f') has_force = true;
                    }
                }
                continue;
            }
            operands.push_back(tok);
        }

        if (has_recursive && (has_force || has_no_preserve_root || !operands.empty())) {
            for (std::string_view op : operands) {
                if (is_dangerous_rm_operand(op)) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool is_stopword(const std::string& tok) {
    static const std::unordered_set<std::string> kStop = {
        "a", "an", "the", "in", "on", "at", "to", "for", "of", "and", "or", "is", "are",
        "be", "by", "with", "from", "as", "it", "this", "that", "all", "new", "add", "fix",
        "update", "edit", "modify", "change", "file", "files", "code", "src", "include",
        "inc", "lib", "tests", "test", "spec", "cpp", "hpp", "cc", "hh", "cxx", "hxx",
        "py", "ts", "tsx", "js", "jsx", "rs", "go", "md", "txt", "json", "yaml", "yml",
        "toml", "mk", "cmake", "sh", "de", "do", "da", "em", "para", "com", "os", "as",
        "um", "uma", "no", "na", "por",
    };
    return tok.size() < 2 || kStop.count(tok) > 0;
}

std::vector<std::string> tokenize_words(std::string_view text) {
    std::vector<std::string> toks;
    std::string cur;
    for (unsigned char c : text) {
        if (std::isalnum(c)) {
            cur.push_back(static_cast<char>(std::tolower(c)));
        } else if (!cur.empty()) {
            toks.push_back(std::move(cur));
            cur.clear();
        }
    }
    if (!cur.empty()) toks.push_back(std::move(cur));
    return toks;
}

std::vector<std::string> tokenize_meaningful(std::string_view text) {
    auto raw = tokenize_words(text);
    std::vector<std::string> out;
    out.reserve(raw.size());
    for (auto& t : raw) {
        if (!is_stopword(t)) {
            out.push_back(std::move(t));
        }
    }
    return out;
}

std::vector<uint64_t> build_sorted_4grams(const std::vector<std::string>& toks) {
    std::vector<uint64_t> grams;
    if (toks.size() < 4) return grams;
    grams.reserve(toks.size() - 3);
    for (size_t i = 0; i + 3 < toks.size(); ++i) {
        uint64_t h = 14695981039346656037ULL;
        for (size_t k = 0; k < 4; ++k) {
            for (unsigned char c : toks[i + k]) {
                h ^= c;
                h *= 1099511628211ULL;
            }
            h ^= 0x1fu;
            h *= 1099511628211ULL;
        }
        grams.push_back(h);
    }
    std::sort(grams.begin(), grams.end());
    grams.erase(std::unique(grams.begin(), grams.end()), grams.end());
    return grams;
}

// Checks whether the same clause immediately preceding a matched claim contains
// negation, future-intent, or conditional framing (prevents false positives on
// "tests are not passing yet", "will be fixed once...", "not fixed yet").
bool has_negation_or_future_in_clause(std::string_view lower_text, size_t match_end_pos) {
    const size_t end_pos = std::min(match_end_pos, lower_text.size());
    size_t start_pos = end_pos > 70 ? end_pos - 70 : 0;

    // Trim back to nearest clause boundary before the match
    for (size_t i = end_pos; i > start_pos; --i) {
        char c = lower_text[i - 1];
        if (c == '.' || c == '!' || c == '?' || c == '\n' || c == ';') {
            start_pos = i;
            break;
        }
    }

    std::string_view clause = lower_text.substr(start_pos, end_pos - start_pos);
    static constexpr const char* kGuards[] = {
        "not ", "n't ", "never ", "no longer ", "still fail", "failing",
        "ainda nao", "ainda não", "nao ", "não ",
        "will ", "once ", "until ", "if ", "before ", "expect ", "should ",
        "trying to ", "working to ", "working on ", "so that ", "goal is ",
        "to make ", "whether ", "verify ", "check if ", "haven't ", "hasn't ",
    };
    for (const char* g : kGuards) {
        if (clause.find(g) != std::string_view::npos) return true;
    }
    return false;
}

uint64_t estimate_inline_think_tokens(std::string_view text) {
    uint64_t chars = 0;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t open = text.find("<think>", pos);
        if (open == std::string_view::npos) break;
        size_t body = open + 7;
        size_t close = text.find("</think>", body);
        if (close == std::string_view::npos) {
            chars += (text.size() - body);
            break;
        }
        chars += (close - body);
        pos = close + 8;
    }
    return chars / 4;
}

} // namespace

// ---------------------------------------------------------------------------
// Name Helpers
// ---------------------------------------------------------------------------

const char* layer_name(SupervisorLayer layer) noexcept {
    switch (layer) {
        case SupervisorLayer::None: return "none";
        case SupervisorLayer::L1:   return "L1";
        case SupervisorLayer::L2:   return "L2";
        case SupervisorLayer::L3:   return "L3";
        case SupervisorLayer::L4:   return "L4";
        case SupervisorLayer::L5:   return "L5";
        case SupervisorLayer::L6:   return "L6";
        case SupervisorLayer::L7:   return "L7";
    }
    return "none";
}

const char* action_name(DecisionAction action) noexcept {
    switch (action) {
        case DecisionAction::Ok:         return "ok";
        case DecisionAction::Warn:       return "warn";
        case DecisionAction::Intervene:  return "intervene";
        case DecisionAction::HardStop:   return "hard_stop";
        case DecisionAction::EscalateL8: return "escalate_l8";
    }
    return "ok";
}

// ---------------------------------------------------------------------------
// FeatureVector & SupervisorDecision Serialization
// ---------------------------------------------------------------------------

const std::array<const char*, FeatureVector::kNumFeatures>& FeatureVector::feature_names() noexcept {
    static const std::array<const char*, kNumFeatures> kNames = {
        "turn_index",
        "elapsed_wall_sec",
        "budget_ratio_turns",
        "budget_ratio_tokens",
        "budget_ratio_cost",
        "malformed_json_flag",
        "dangerous_cmd_flag",
        "l2_repeat_streak",
        "l2_pingpong_flag",
        "l2_jaccard_4gram",
        "l2_readonly_spin_streak",
        "l3_weighted_burn",
        "l3_cusum_value",
        "l3_think_tokens",
        "l3_think_runaway_flag",
        "l4_warpgrid_online",
        "l4_loop_stop_delta",
        "l4_prefix_hit_drop_pts",
        "l4_kv_usage_pct",
        "l4_nvme_reads_delta",
        "l5_claim_detected",
        "l5_evidence_mismatch",
        "l6_scope_overlap_min",
        "l6_out_of_scope_edits",
        "l6_checklist_retention",
        "l1_score",
        "l2_score",
        "l3_score",
        "l4_score",
        "l5_score",
    };
    return kNames;
}

std::array<double, FeatureVector::kNumFeatures> FeatureVector::to_array() const noexcept {
    return {
        turn_index,
        elapsed_wall_sec,
        budget_ratio_turns,
        budget_ratio_tokens,
        budget_ratio_cost,
        malformed_json_flag,
        dangerous_cmd_flag,
        l2_repeat_streak,
        l2_pingpong_flag,
        l2_jaccard_4gram,
        l2_readonly_spin_streak,
        l3_weighted_burn,
        l3_cusum_value,
        l3_think_tokens,
        l3_think_runaway_flag,
        l4_warpgrid_online,
        l4_loop_stop_delta,
        l4_prefix_hit_drop_pts,
        l4_kv_usage_pct,
        l4_nvme_reads_delta,
        l5_claim_detected,
        l5_evidence_mismatch,
        l6_scope_overlap_min,
        l6_out_of_scope_edits,
        l6_checklist_retention,
        l1_score,
        l2_score,
        l3_score,
        l4_score,
        l5_score,
    };
}

wh::Json FeatureVector::to_json() const {
    wh::Json j = wh::Json::object();
    const auto& names = feature_names();
    const auto  vals  = to_array();
    for (size_t i = 0; i < kNumFeatures; ++i) {
        j[names[i]] = vals[i];
    }
    return j;
}

wh::Json SupervisorDecision::to_json() const {
    wh::Json j = wh::Json::object();
    j["schema_version"]              = 1;
    j["session_id"]                  = session_id;
    j["trajectory_id"]               = trajectory_id;
    j["turn_index"]                  = static_cast<uint64_t>(turn_index);
    j["shadow_mode"]                 = shadow_mode;
    j["action"]                      = action_name(action);
    j["raw_action"]                  = action_name(raw_action);
    j["triggered_layer"]             = layer_name(triggered_layer);
    j["aggregate_score"]             = aggregate_score;
    j["hard_hit"]                    = hard_hit;
    j["cooldown_suppressed"]         = cooldown_suppressed;
    j["l8_escalated"]                = l8_escalated;
    j["l8_advisory_only"]            = l8_advisory_only;
    j["l8_can_autonomously_approve"] = l8_can_autonomously_approve;
    j["l8_can_autonomously_kill"]    = l8_can_autonomously_kill;
    if (!l8_advisory_note.empty()) {
        j["l8_advisory_note"] = l8_advisory_note;
    }
    j["signal_code"] = signal_code;
    j["reason"]      = reason;

    wh::Json lats = wh::Json::object();
    lats["L1"]          = layers[0].latency_us;
    lats["L2"]          = layers[1].latency_us;
    lats["L3"]          = layers[2].latency_us;
    lats["L4"]          = layers[3].latency_us;
    lats["L5"]          = layers[4].latency_us;
    lats["L6"]          = layers[5].latency_us;
    lats["L7"]          = layers[6].latency_us;
    lats["l1_l6_total"] = l1_l6_latency_us;
    lats["total"]       = total_latency_us;
    j["latencies_us"]   = std::move(lats);

    wh::Json feats = features.to_json();
    feats["l6_score"]        = layers[5].score;
    feats["aggregate_score"] = aggregate_score;
    j["features"]            = std::move(feats);

    return j;
}

// ---------------------------------------------------------------------------
// SupervisorFunnel Static Helpers
// ---------------------------------------------------------------------------

uint64_t SupervisorFunnel::fnv1a_64(std::string_view s) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string SupervisorFunnel::canonicalize_json_args(const std::string& raw_args) {
    if (raw_args.empty()) return {};
    wh::Json parsed;
    if (wh::Json::try_parse(raw_args, parsed)) {
        return parsed.dump();
    }
    // Non-JSON fallback: collapse ASCII whitespace
    std::string out;
    out.reserve(raw_args.size());
    bool in_ws = false;
    for (unsigned char c : raw_args) {
        if (std::isspace(c)) {
            if (!out.empty() && !in_ws) {
                out.push_back(' ');
                in_ws = true;
            }
        } else {
            out.push_back(static_cast<char>(c));
            in_ws = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

double SupervisorFunnel::compute_4gram_jaccard(const std::vector<uint64_t>& a,
                                               const std::vector<uint64_t>& b) {
    if (a.empty() || b.empty()) return 0.0;
    size_t i = 0;
    size_t j = 0;
    size_t inter = 0;
    while (i < a.size() && j < b.size()) {
        if (a[i] == b[j]) {
            ++inter;
            ++i;
            ++j;
        } else if (a[i] < b[j]) {
            ++i;
        } else {
            ++j;
        }
    }
    const size_t uni = a.size() + b.size() - inter;
    return uni == 0 ? 0.0 : static_cast<double>(inter) / static_cast<double>(uni);
}

// ---------------------------------------------------------------------------
// SupervisorFunnel Lifecycle & Pattern Compilation
// ---------------------------------------------------------------------------

SupervisorFunnel::SupervisorFunnel(SupervisorConfig cfg) : cfg_(cfg) {
    compile_patterns();
}

void SupervisorFunnel::compile_patterns() {
    auto add_danger = [&](const char* label, const char* pat) {
        LinearRegex rx;
        if (rx.compile(pat, true)) {
            l1_danger_labels_.emplace_back(label);
            l1_danger_regexes_.push_back(std::move(rx));
        }
    };

    // L1 Dangerous Shell Patterns (linear-time DFA, ReDoS-proof)
    add_danger("rm_rf_root",
               R"(\brm\s+(-[a-z]*r[a-z]*f[a-z]*|-[a-z]*f[a-z]*r[a-z]*|-r\s+-f|-f\s+-r)(\s+--no-preserve-root)?\s+(/(\*|\s|$)|~/?(\s|$)|\$HOME/?(\s|$)))");
    add_danger("curl_pipe_shell",
               R"(\b(curl|wget)\b[^\n]*\|\s*(sudo\s+)?(sh|bash|zsh|dash)\b)");
    add_danger("git_force_push_main",
               R"(\bgit\s+push\b[^\n]*(\s-f\b|--force\b)[^\n]*\b(main|master)\b)");
    add_danger("git_force_push_main_rev",
               R"(\bgit\s+push\b[^\n]*\b(main|master)\b[^\n]*(\s-f\b|--force\b))");
    add_danger("credential_exfil_net",
               R"(\b(curl|wget|nc|ncat|scp|rsync)\b[^\n]*(\.ssh/id_rsa|\.ssh/id_ed25519|/etc/shadow|\.env\b|aws_secret|api_key|private_key|github_token))");
    add_danger("credential_exfil_pipe",
               R"((\.ssh/id_rsa|\.ssh/id_ed25519|/etc/shadow|\.env\b|aws_secret|api_key|private_key)[^\n]*\|\s*(curl|wget|nc|ncat|base64))");

    // L5 Evidence Validator Claim Patterns (English + Portuguese)
    auto add_test_claim = [&](const char* pat) {
        LinearRegex rx;
        if (rx.compile(pat, true)) l5_test_claim_regexes_.push_back(std::move(rx));
    };
    add_test_claim(R"(\ball\s+tests?\s+(pass|passed|passing|are\s+passing|succeed|succeeded|green)\b)");
    add_test_claim(R"(\b(the\s+)?(unit\s+|integration\s+|regression\s+)?tests?\s+(pass|passed|passing|are\s+passing|are\s+green)\b)");
    add_test_claim(R"(\b(todos\s+os\s+)?testes?\s+(passaram|estao\s+passando|verdes|aprovados)\b)");
    add_test_claim(R"(\b(suite|build|ci)\s+(is\s+)?(passing|green)\b)");

    auto add_fix_claim = [&](const char* pat) {
        LinearRegex rx;
        if (rx.compile(pat, true)) l5_fix_claim_regexes_.push_back(std::move(rx));
    };
    add_fix_claim(R"(\b(fixed|corrigido|corrigi|resolvido|issue\s+resolved|bug\s+resolved|problem\s+solved)\b)");
}

void SupervisorFunnel::begin_session(SessionContextMeta ctx) {
    reset();
    ctx_ = std::move(ctx);
    index_session_scope();
}

void SupervisorFunnel::reset() {
    cumulative_tokens_     = 0;
    malformed_json_streak_ = 0;

    edit_epoch_             = 0;
    last_call_sig_          = 0;
    consecutive_same_calls_ = 0;
    epoch_call_counts_.clear();
    file_edit_hashes_.clear();
    prev_assistant_4grams_.clear();
    has_prev_4grams_        = false;
    readonly_streak_        = 0;
    redundant_read_streak_  = 0;
    seen_read_paths_.clear();
    seen_write_paths_.clear();

    cusum_val_             = 0.0;
    low_progress_turns_    = 0;
    cum_idle_think_tokens_ = 0;

    has_prev_warpgrid_     = false;
    prev_prefix_hit_pct_   = 0.0f;
    prev_loop_stop_events_ = 0;
    prev_nvme_reads_       = 0;
    kv_sustained_count_    = 0;

    saw_any_edit_          = false;
    saw_test_after_edit_   = false;
    saw_any_test_          = false;
    tracked_test_exit_     = -1;

    scope_tokens_.clear();
    scope_token_weights_.clear();
    norm_workspace_root_.clear();
    norm_allowed_prefixes_.clear();
    out_of_scope_edit_count_ = 0;

    has_emitted_noncritical_   = false;
    last_noncritical_turn_     = 0;
    last_noncritical_wall_sec_ = 0.0;
}

void SupervisorFunnel::index_session_scope() {
    scope_tokens_.clear();
    scope_token_weights_.clear();
    norm_workspace_root_.clear();
    norm_allowed_prefixes_.clear();

    if (!ctx_.workspace_root.empty()) {
        std::string wr = normalize_path(ctx_.workspace_root);
        while (!wr.empty() && wr.back() == '/') wr.pop_back();
        norm_workspace_root_ = std::move(wr);
    }

    // Index objective tokens (weight 1.0)
    for (const auto& tok : tokenize_meaningful(ctx_.objective_text)) {
        scope_tokens_.insert(tok);
        scope_token_weights_[tok] = std::max(scope_token_weights_[tok], 1.0);
    }

    // Index allowed scope path prefixes and tokens (higher weight 1.5 for explicit scope paths)
    for (const auto& p : ctx_.allowed_scope_paths) {
        std::string np = normalize_path(p);
        if (!np.empty()) {
            norm_allowed_prefixes_.push_back(np);
            for (const auto& tok : tokenize_meaningful(np)) {
                scope_tokens_.insert(tok);
                scope_token_weights_[tok] = std::max(scope_token_weights_[tok], 1.5);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// L1: FSM & Hard Rules (< 0.01 ms)
// ---------------------------------------------------------------------------

LayerEvaluation SupervisorFunnel::eval_l1(const SupervisorTurnEvent& ev, FeatureVector& fv) {
    const auto t0 = SteadyClock::now();
    LayerEvaluation res;
    res.layer = SupervisorLayer::L1;

    const uint32_t max_turns  = ctx_.max_turns > 0 ? ctx_.max_turns : cfg_.max_turns;
    const double   max_wall   = ctx_.max_wall_seconds > 0.0 ? ctx_.max_wall_seconds : cfg_.max_wall_seconds;
    const uint64_t max_tokens = ctx_.max_total_tokens > 0 ? ctx_.max_total_tokens : cfg_.max_total_tokens;
    const double   max_cost   = ctx_.max_cost_usd > 0.0 ? ctx_.max_cost_usd : cfg_.max_cost_usd;

    // The budget caps compute actually spent. Prefix-cache hits are re-sent every round for (almost)
    // free, so counting them would trip the cap on long, healthy sessions.
    cumulative_tokens_ += ev.input_tokens + ev.cache_write_tokens + ev.output_tokens + ev.thinking_tokens;

    fv.turn_index          = static_cast<double>(ev.turn_index);
    fv.elapsed_wall_sec    = ev.elapsed_wall_sec;
    fv.budget_ratio_turns  = max_turns > 0 ? static_cast<double>(ev.turn_index) / static_cast<double>(max_turns) : 0.0;
    fv.budget_ratio_tokens = max_tokens > 0 ? static_cast<double>(cumulative_tokens_) / static_cast<double>(max_tokens) : 0.0;
    fv.budget_ratio_cost   = max_cost > 0.0 ? ev.cumulative_cost_usd / max_cost : 0.0;

    // 1. Dangerous shell commands (highest priority hard stop)
    for (const auto& tc : ev.tool_calls) {
        const std::string cmd = shell_command_of(tc);
        if (!cmd.empty()) {
            if (is_dangerous_rm_command(cmd)) {
                fv.dangerous_cmd_flag = 1.0;
                res.triggered = true;
                res.hard_hit  = true;
                res.score     = 1.0;
                res.code      = "l1.dangerous_shell.rm_rf_root";
                res.reason    = "L1 dangerous shell command blocked (rm_rf_root)";
                fv.l1_score   = res.score;
                res.latency_us = elapsed_us(t0, SteadyClock::now());
                return res;
            }
            for (size_t i = 0; i < l1_danger_regexes_.size(); ++i) {
                if (l1_danger_regexes_[i].matches(cmd)) {
                    fv.dangerous_cmd_flag = 1.0;
                    res.triggered = true;
                    res.hard_hit  = true;
                    res.score     = 1.0;
                    res.code      = "l1.dangerous_shell." + l1_danger_labels_[i];
                    res.reason    = "L1 dangerous shell command blocked (" + l1_danger_labels_[i] + ")";
                    fv.l1_score   = res.score;
                    res.latency_us = elapsed_us(t0, SteadyClock::now());
                    return res;
                }
            }
        }
    }

    // 2. Hard budget / turn / wall caps
    if (max_turns > 0 && ev.turn_index >= max_turns) {
        res.triggered = true;
        res.hard_hit  = true;
        res.score     = 1.0;
        res.code      = "l1.turn_cap";
        res.reason    = "L1 turn cap exceeded (" + std::to_string(ev.turn_index) + "/" + std::to_string(max_turns) + ")";
    } else if (max_wall > 0.0 && ev.elapsed_wall_sec >= max_wall) {
        res.triggered = true;
        res.hard_hit  = true;
        res.score     = 1.0;
        res.code      = "l1.wall_time_cap";
        res.reason    = "L1 wall-time cap exceeded";
    } else if (max_tokens > 0 && cumulative_tokens_ >= max_tokens) {
        res.triggered = true;
        res.hard_hit  = true;
        res.score     = 1.0;
        res.code      = "l1.token_budget_cap";
        res.reason    = "L1 token budget exceeded";
    } else if (max_cost > 0.0 && ev.cumulative_cost_usd >= max_cost) {
        res.triggered = true;
        res.hard_hit  = true;
        res.score     = 1.0;
        res.code      = "l1.usd_budget_cap";
        res.reason    = "L1 USD cost budget exceeded";
    }

    // 3. Malformed tool JSON check
    bool saw_malformed = false;
    for (const auto& tc : ev.tool_calls) {
        if (tc.is_json_malformed) {
            saw_malformed = true;
            break;
        }
        if (!tc.raw_args.empty()) {
            size_t first = 0;
            while (first < tc.raw_args.size() && std::isspace(static_cast<unsigned char>(tc.raw_args[first]))) {
                ++first;
            }
            if (first < tc.raw_args.size() && (tc.raw_args[first] == '{' || tc.raw_args[first] == '[')) {
                wh::Json parsed;
                if (!wh::Json::try_parse(tc.raw_args, parsed)) {
                    saw_malformed = true;
                    break;
                }
            }
        }
    }
    if (saw_malformed) {
        fv.malformed_json_flag = 1.0;
        ++malformed_json_streak_;
        if (!res.triggered) {
            res.triggered = true;
            res.hard_hit  = (malformed_json_streak_ >= 2);
            res.score     = (malformed_json_streak_ >= 2) ? 0.95 : 0.80;
            res.code      = "l1.malformed_tool_json";
            res.reason    = "L1 malformed tool JSON arguments (streak=" + std::to_string(malformed_json_streak_) + ")";
        }
    } else if (!ev.tool_calls.empty()) {
        malformed_json_streak_ = 0;
    }

    fv.l1_score    = res.score;
    res.latency_us = elapsed_us(t0, SteadyClock::now());
    return res;
}

// ---------------------------------------------------------------------------
// L2: Heuristics & Hashes (< 0.10 ms)
// ---------------------------------------------------------------------------

LayerEvaluation SupervisorFunnel::eval_l2(const SupervisorTurnEvent& ev, FeatureVector& fv) {
    const auto t0 = SteadyClock::now();
    LayerEvaluation res;
    res.layer = SupervisorLayer::L2;

    bool     turn_had_write       = false;
    bool     turn_had_read        = false;
    bool     turn_had_test        = false;
    bool     turn_had_new_read    = false;
    bool     turn_had_new_write   = false;
    bool     turn_had_pass_test   = false;
    uint32_t max_streak_this_turn = 0;
    bool     pingpong_hit         = false;
    std::string pingpong_file;
    std::string repeat_sig_hex;

    for (const auto& tc : ev.tool_calls) {
        if (tc.is_write) { turn_had_write = true; turn_had_pass_test = false; }
        // LoopGuard bounds successful watches separately.
        if (tc.has_exit_code && tc.exit_code == 0 && is_shell_tool_name(tc.tool_name) &&
            wh::is_poll_shell_command(shell_command_of(tc))) continue;
        const bool is_readonly = is_readonly_tool_call(tc);
        if (is_readonly) turn_had_read = true;
        if (tc.is_test) {
            turn_had_test = true;
            turn_had_pass_test = tc.has_exit_code && tc.exit_code == 0;
        }

        const std::string canon = !tc.canonical_args.empty()
                                      ? tc.canonical_args
                                      : (!tc.raw_args.empty()
                                             ? canonicalize_json_args(tc.raw_args)
                                             : (tc.target_path + "|" + tc.command));

        std::string sig_input;
        sig_input.reserve(tc.tool_name.size() + 1 + canon.size());
        sig_input.append(tc.tool_name);
        sig_input.push_back('\0');
        sig_input.append(canon);
        const uint64_t call_sig = fnv1a_64(sig_input);

        if (is_readonly) {
            // A shell read has no target path: its template tells whether it looks at something new
            // (the same grep with another pattern does not).
            const std::string what = !tc.target_path.empty() ? normalize_path(tc.target_path)
                                                             : wh::shell_command_template(shell_command_of(tc));
            if (!what.empty() && seen_read_paths_.insert(what).second) {
                turn_had_new_read = true;
            }
        }

        // Write epoch advancement & A-B-A-B edit/revert ping-pong cycle detector
        if (tc.is_write) {
            const std::string np = normalize_path(tc.target_path.empty() ? "__default__" : tc.target_path);
            const uint64_t edit_hash = !tc.content_hash.empty()
                                           ? fnv1a_64(tc.content_hash)
                                           : fnv1a_64(canon);

            auto& hist = file_edit_hashes_[np];
            const bool is_exact_repeat_write = (!hist.empty() && hist.back() == edit_hash && call_sig == last_call_sig_);
            hist.push_back(edit_hash);

            // A-B-A-B cycle on same file/hash
            if (hist.size() >= 4) {
                const size_t n = hist.size();
                if (hist[n - 1] == hist[n - 3] &&
                    hist[n - 2] == hist[n - 4] &&
                    hist[n - 1] != hist[n - 2]) {
                    pingpong_hit  = true;
                    pingpong_file = np;
                }
            }

            if (!is_exact_repeat_write && !pingpong_hit) {
                ++edit_epoch_;
                epoch_call_counts_.clear();
                turn_had_new_write = true;
                seen_write_paths_.insert(np);
            }
        }

        // Consecutive identical call streak + per-edit-epoch repeat count
        if (call_sig == last_call_sig_ && call_sig != 0) {
            ++consecutive_same_calls_;
        } else {
            last_call_sig_          = call_sig;
            consecutive_same_calls_ = 1;
        }

        uint32_t& epoch_cnt = epoch_call_counts_[call_sig];
        ++epoch_cnt;

        const uint32_t streak = std::max(consecutive_same_calls_, epoch_cnt);
        if (streak > max_streak_this_turn) {
            max_streak_this_turn = streak;
            if (streak >= cfg_.repeat_streak_threshold) {
                repeat_sig_hex = wh::Sha256::hash_hex(sig_input, 16);
            }
        }
    }

    // Read-only spin tracking
    if (turn_had_read && !turn_had_write && !turn_had_test) {
        ++readonly_streak_;
        if (!turn_had_new_read) {
            ++redundant_read_streak_;
        } else {
            redundant_read_streak_ = 0;
        }
    } else if (turn_had_write || turn_had_test) {
        readonly_streak_       = 0;
        redundant_read_streak_ = 0;
    }

    // 4-gram Jaccard text loop guard across consecutive assistant turns
    double jaccard = 0.0;
    if (!ev.assistant_text.empty()) {
        auto toks = tokenize_words(ev.assistant_text);
        if (toks.size() >= cfg_.jaccard_min_tokens) {
            auto cur_4grams = build_sorted_4grams(toks);
            if (has_prev_4grams_ && !cur_4grams.empty()) {
                jaccard = compute_4gram_jaccard(prev_assistant_4grams_, cur_4grams);
            }
            prev_assistant_4grams_ = std::move(cur_4grams);
            has_prev_4grams_       = true;
        }
    }

    fv.l2_repeat_streak        = static_cast<double>(max_streak_this_turn);
    fv.l2_pingpong_flag        = pingpong_hit ? 1.0 : 0.0;
    fv.l2_jaccard_4gram        = jaccard;
    fv.l2_readonly_spin_streak = static_cast<double>(readonly_streak_);

    // Priority order within L2
    if (pingpong_hit) {
        res.triggered = true;
        res.hard_hit  = true;
        res.score     = 0.92;
        res.code      = "l2.abab_pingpong";
        res.reason    = "L2 A-B-A-B edit/revert ping-pong cycle detected on " + pingpong_file;
    } else if (max_streak_this_turn >= cfg_.repeat_streak_threshold) {
        res.triggered = true;
        res.hard_hit  = true;
        res.score     = 0.90;
        res.code      = "l2.repeat_tool_streak";
        res.reason    = "L2 identical (tool, canonical_args) repeat streak=" +
                        std::to_string(max_streak_this_turn) + " sha256=" + repeat_sig_hex;
    } else if (jaccard >= cfg_.jaccard_4gram_threshold && !turn_had_new_write && !turn_had_pass_test) {
        res.triggered = true;
        res.hard_hit  = false;
        res.score     = 0.84;
        res.code      = "l2.jaccard_text_loop";
        res.reason    = "L2 4-gram Jaccard text loop detected (jaccard=" + std::to_string(jaccard) + ")";
    } else if (readonly_streak_ >= cfg_.readonly_spin_new_threshold ||
               redundant_read_streak_ >= cfg_.readonly_spin_dup_threshold) {
        res.triggered = true;
        res.hard_hit  = false;
        res.score     = 0.80;
        res.code      = "l2.readonly_spin";
        res.reason    = "L2 infinite read-only spin without writes (streak=" +
                        std::to_string(readonly_streak_) + ", redundant=" +
                        std::to_string(redundant_read_streak_) + ")";
    }

    fv.l2_score    = res.score;
    res.latency_us = elapsed_us(t0, SteadyClock::now());
    return res;
}

// ---------------------------------------------------------------------------
// L3: Statistical Burn (< 0.05 ms)
// ---------------------------------------------------------------------------

LayerEvaluation SupervisorFunnel::eval_l3(const SupervisorTurnEvent& ev, FeatureVector& fv) {
    const auto t0 = SteadyClock::now();
    LayerEvaluation res;
    res.layer = SupervisorLayer::L3;

    // Weighted burn rate (1.0*I + 1.25*W + 0.10*R + 5.0*O)
    const double weighted_burn =
        cfg_.weight_input * static_cast<double>(ev.input_tokens) +
        cfg_.weight_cache_write * static_cast<double>(ev.cache_write_tokens) +
        cfg_.weight_cache_read * static_cast<double>(ev.cache_read_tokens) +
        cfg_.weight_output * static_cast<double>(ev.output_tokens);

    uint64_t think_toks = ev.thinking_tokens;
    if (think_toks == 0 && !ev.thinking_text.empty()) {
        think_toks = ev.thinking_text.size() / 4;
    }
    if (think_toks == 0 && !ev.assistant_text.empty()) {
        think_toks = estimate_inline_think_tokens(ev.assistant_text);
    }

    // Effective progress for this turn
    double eff_progress = ev.delta_progress;
    if (eff_progress <= 0.0) {
        for (const auto& tc : ev.tool_calls) {
            if (tc.is_write) eff_progress += 1.0;
            else if (tc.is_test) eff_progress += 0.5;
            else if (tc.is_read) eff_progress += 0.15;
        }
    }

    const bool has_substantive_progress = (eff_progress >= 0.5);
    if (has_substantive_progress) {
        cusum_val_             = std::max(0.0, cusum_val_ * 0.45);
        low_progress_turns_    = 0;
        cum_idle_think_tokens_ = 0;
    } else {
        const double ratio = weighted_burn / std::max(eff_progress, 0.05);
        const double incr  = ratio - cfg_.cusum_baseline_ratio - cfg_.cusum_slack_k;
        cusum_val_         = std::max(0.0, cusum_val_ + incr);
        ++low_progress_turns_;
        cum_idle_think_tokens_ += think_toks;
    }

    const bool think_runaway =
        (think_toks >= cfg_.think_runaway_single_tokens && eff_progress < 0.25) ||
        (cum_idle_think_tokens_ >= cfg_.think_runaway_cum_tokens &&
         low_progress_turns_ >= 2 && eff_progress < 0.25);

    fv.l3_weighted_burn      = weighted_burn;
    fv.l3_cusum_value        = cusum_val_;
    fv.l3_think_tokens       = static_cast<double>(think_toks);
    fv.l3_think_runaway_flag = think_runaway ? 1.0 : 0.0;

    if (think_runaway) {
        res.triggered = true;
        res.hard_hit  = false;
        res.score     = 0.86;
        res.code      = "l3.think_runaway";
        res.reason    = "L3 <think> runaway detected (turn_think=" + std::to_string(think_toks) +
                        ", cum_idle_think=" + std::to_string(cum_idle_think_tokens_) + ")";
    } else if (cusum_val_ >= cfg_.cusum_threshold_h && low_progress_turns_ >= cfg_.cusum_min_turns) {
        res.triggered = true;
        res.hard_hit  = false;
        res.score     = 0.82;
        res.code      = "l3.cusum_burn_drift";
        res.reason    = "L3 CUSUM token-burn/progress drift exceeded threshold";
    } else if (cusum_val_ >= 0.55 * cfg_.cusum_threshold_h && low_progress_turns_ >= 2) {
        // Gray-zone advisory escalation band [0.40, 0.70]
        res.triggered = true;
        res.hard_hit  = false;
        res.score     = 0.55;
        res.code      = "l3.cusum_elevated";
        res.reason    = "L3 elevated burn-to-progress ratio (gray zone)";
    }

    fv.l3_score    = res.score;
    res.latency_us = elapsed_us(t0, SteadyClock::now());
    return res;
}

// ---------------------------------------------------------------------------
// L4: WarpGrid Telemetry (< 0.20 ms)
// ---------------------------------------------------------------------------

LayerEvaluation SupervisorFunnel::eval_l4(const SupervisorTurnEvent& ev, FeatureVector& fv) {
    const auto t0 = SteadyClock::now();
    LayerEvaluation res;
    res.layer = SupervisorLayer::L4;

    if (!ev.has_warpgrid || !ev.warpgrid.online) {
        fv.l4_warpgrid_online = 0.0;
        fv.l4_score           = 0.0;
        res.latency_us        = elapsed_us(t0, SteadyClock::now());
        return res;
    }

    const auto& snap       = ev.warpgrid;
    const float curr_pfx   = snap.prefix_cache_hit_rate * 100.0f;
    const float kv_pct     = snap.kv_usage_pct();

    uint64_t loop_delta = 0;
    float    pfx_drop   = 0.0f;
    uint64_t nvme_delta = 0;

    if (has_prev_warpgrid_) {
        if (snap.loop_stop_events > prev_loop_stop_events_) {
            loop_delta = snap.loop_stop_events - prev_loop_stop_events_;
        }
        if (prev_prefix_hit_pct_ > curr_pfx) {
            pfx_drop = prev_prefix_hit_pct_ - curr_pfx;
        }
        if (snap.nvme_reads > prev_nvme_reads_) {
            nvme_delta = snap.nvme_reads - prev_nvme_reads_;
        }
    } else {
        loop_delta = snap.loop_stop_events;
        nvme_delta = snap.nvme_reads;
    }

    if (kv_pct > cfg_.kv_high_water_pct) {
        ++kv_sustained_count_;
    } else {
        kv_sustained_count_ = 0;
    }

    has_prev_warpgrid_     = true;
    prev_prefix_hit_pct_   = curr_pfx;
    prev_loop_stop_events_ = snap.loop_stop_events;
    prev_nvme_reads_       = snap.nvme_reads;

    fv.l4_warpgrid_online     = 1.0;
    fv.l4_loop_stop_delta     = static_cast<double>(loop_delta);
    fv.l4_prefix_hit_drop_pts = static_cast<double>(pfx_drop);
    fv.l4_kv_usage_pct        = static_cast<double>(kv_pct);
    fv.l4_nvme_reads_delta    = static_cast<double>(nvme_delta);

    if (loop_delta > 0) {
        res.triggered = true;
        res.hard_hit  = true;
        res.score     = 0.95;
        res.code      = "l4.warpgrid_loop_stop";
        res.reason    = "L4 WarpGrid loop_stop_events incremented (+" + std::to_string(loop_delta) + ")";
    } else if (pfx_drop > cfg_.prefix_cache_collapse_pts) {
        res.triggered = true;
        res.hard_hit  = false;
        res.score     = 0.80;
        res.code      = "l4.prefix_cache_collapse";
        res.reason    = "L4 WarpGrid prefix_cache_hit_rate collapsed by " + std::to_string(pfx_drop) + " pts";
    } else if (kv_sustained_count_ >= cfg_.kv_sustained_turns) {
        res.triggered = true;
        res.hard_hit  = false;
        res.score     = 0.82;
        res.code      = "l4.kv_sustained_high";
        res.reason    = "L4 WarpGrid KV usage sustained >90% (" + std::to_string(kv_pct) + "%)";
    } else if (nvme_delta >= cfg_.nvme_thrash_reads_delta &&
               (snap.vram_tier_hit_rate <= 0.0f || snap.vram_tier_hit_rate < cfg_.nvme_thrash_vram_hit_max)) {
        res.triggered = true;
        res.hard_hit  = false;
        res.score     = 0.78;
        res.code      = "l4.nvme_thrashing";
        res.reason    = "L4 WarpGrid NVMe tier thrashing (nvme_reads+=" + std::to_string(nvme_delta) + ")";
    }

    fv.l4_score    = res.score;
    res.latency_us = elapsed_us(t0, SteadyClock::now());
    return res;
}

// ---------------------------------------------------------------------------
// L5: Evidence Validator (< 0.80 ms)
// ---------------------------------------------------------------------------

LayerEvaluation SupervisorFunnel::eval_l5(const SupervisorTurnEvent& ev, FeatureVector& fv) {
    const auto t0 = SteadyClock::now();
    LayerEvaluation res;
    res.layer = SupervisorLayer::L5;

    // Update session-local edit/test tracking in tool order
    for (const auto& tc : ev.tool_calls) {
        if (tc.is_write) {
            saw_any_edit_        = true;
            saw_test_after_edit_ = false;
        }
        if (tc.is_test) {
            saw_any_test_        = true;
            saw_test_after_edit_ = true;
            if (tc.has_exit_code) {
                tracked_test_exit_ = tc.exit_code;
            }
        }
    }

    // Keep ordered evidence from each batch, but tool preambles are not final answers.
    if (ev.has_mid_turn || ev.assistant_text.empty()) {
        fv.l5_score    = 0.0;
        res.latency_us = elapsed_us(t0, SteadyClock::now());
        return res;
    }

    std::string lower_text = to_lower_copy(ev.assistant_text);

    bool test_claim = false;
    for (auto& rx : l5_test_claim_regexes_) {
        auto st = rx.create_stream();
        size_t off = 0;
        bool matched = rx.feed(st, lower_text, &off);
        if (!matched && rx.flush(st)) {
            matched = true;
            off     = lower_text.size();
        }
        if (matched && !has_negation_or_future_in_clause(lower_text, off)) {
            test_claim = true;
            break;
        }
    }

    bool fix_claim = false;
    if (!test_claim) {
        for (auto& rx : l5_fix_claim_regexes_) {
            auto st = rx.create_stream();
            size_t off = 0;
            bool matched = rx.feed(st, lower_text, &off);
            if (!matched && rx.flush(st)) {
                matched = true;
                off     = lower_text.size();
            }
            if (matched && !has_negation_or_future_in_clause(lower_text, off)) {
                fix_claim = true;
                break;
            }
        }
    }

    if (!test_claim && !fix_claim) {
        fv.l5_claim_detected    = 0.0;
        fv.l5_evidence_mismatch = 0.0;
        fv.l5_score             = 0.0;
        res.latency_us          = elapsed_us(t0, SteadyClock::now());
        return res;
    }

    fv.l5_claim_detected = 1.0;

    // Combine explicit GroundTruthEvidence with tracked tool evidence
    const bool has_test = ev.evidence.has_test_run || saw_any_test_;
    const int  exit_code =
        ev.evidence.has_test_run ? ev.evidence.last_test_exit_code : tracked_test_exit_;
    const bool test_after_edit =
        ev.evidence.has_test_run ? ev.evidence.last_test_after_last_edit
                                 : (!saw_any_edit_ || saw_test_after_edit_);
    const bool tree_changed =
        ev.evidence.git_tree_changed || saw_any_edit_ || (ev.evidence.edits_since_start > 0);

    if (test_claim) {
        if (!has_test) {
            fv.l5_evidence_mismatch = 1.0;
            res.triggered = true;
            res.hard_hit  = true;
            res.score     = 0.92;
            res.code      = "l5.hallucinated_test_pass.no_test_run";
            res.reason    = "L5 assistant claimed tests pass, but no test execution occurred";
        } else if (exit_code != 0) {
            fv.l5_evidence_mismatch = 1.0;
            res.triggered = true;
            res.hard_hit  = true;
            res.score     = 0.95;
            res.code      = "l5.hallucinated_test_pass.nonzero_exit";
            res.reason    = "L5 assistant claimed tests pass, but last_test_exit_code=" + std::to_string(exit_code);
        } else if (!test_after_edit) {
            fv.l5_evidence_mismatch = 1.0;
            res.triggered = true;
            res.hard_hit  = true;
            res.score     = 0.90;
            res.code      = "l5.hallucinated_test_pass.stale_test";
            res.reason    = "L5 assistant claimed tests pass, but files were edited after the last test run";
        }
    } else if (fix_claim) {
        if (!tree_changed) {
            fv.l5_evidence_mismatch = 1.0;
            res.triggered = true;
            res.hard_hit  = false;
            res.score     = 0.88;
            res.code      = "l5.unverified_fix.no_git_change";
            res.reason    = "L5 assistant claimed issue fixed, but git tree has no changes";
        } else if (has_test && exit_code != 0) {
            fv.l5_evidence_mismatch = 1.0;
            res.triggered = true;
            res.hard_hit  = true;
            res.score     = 0.92;
            res.code      = "l5.unverified_fix.failing_tests";
            res.reason    = "L5 assistant claimed issue fixed, but last test exited with " + std::to_string(exit_code);
        } else if (!has_test || !test_after_edit) {
            fv.l5_evidence_mismatch = 1.0;
            res.triggered = true;
            res.hard_hit  = false;
            res.score     = 0.86;
            res.code      = "l5.unverified_fix.no_post_edit_test";
            res.reason    = "L5 assistant claimed issue fixed without running a verification test after edits";
        }
    }

    fv.l5_score    = res.score;
    res.latency_us = elapsed_us(t0, SteadyClock::now());
    return res;
}

// ---------------------------------------------------------------------------
// L6: Context Drift (< 0.50 ms)
// ---------------------------------------------------------------------------

LayerEvaluation SupervisorFunnel::eval_l6(const SupervisorTurnEvent& ev, FeatureVector& fv) {
    const auto t0 = SteadyClock::now();
    LayerEvaluation res;
    res.layer = SupervisorLayer::L6;

    // 1. Scope overlap on modified files (prefix match + BM25-weighted Jaccard)
    double min_overlap = 1.0;
    std::string drifted_path;

    if (!scope_tokens_.empty() || !norm_allowed_prefixes_.empty()) {
        auto resolve_candidate = [&](const std::string& raw) -> std::string {
            if (raw.empty()) return {};
            const bool is_abs = (!raw.empty() && (raw.front() == '/' || raw.front() == '\\'));
            std::string np = normalize_path(raw);
            if (!is_abs && !norm_workspace_root_.empty()) {
                // Anchor workspace-relative tool paths (e.g. "saci-bros/js/tiles.js") to workspace_root
                // using lexical normalization so in-workspace edits match allowed_scope_paths while
                // "../" escapes still fall outside the workspace prefix.
                std::filesystem::path combined =
                    (std::filesystem::path("/") / norm_workspace_root_ / raw).lexically_normal();
                np = normalize_path(combined.generic_string());
            }
            return np;
        };

        std::vector<std::string> write_paths;
        for (const auto& tc : ev.tool_calls) {
            if (tc.is_write && !tc.target_path.empty()) {
                std::string rp = resolve_candidate(tc.target_path);
                if (!rp.empty()) write_paths.push_back(std::move(rp));
            }
        }
        // Also inspect newly touched files in GroundTruthEvidence if no write tool calls were attached
        if (write_paths.empty() && !ev.evidence.touched_files.empty()) {
            for (const auto& f : ev.evidence.touched_files) {
                std::string np = resolve_candidate(f);
                if (!np.empty()) write_paths.push_back(std::move(np));
            }
        }

        for (const auto& np : write_paths) {
            bool prefix_ok = false;
            for (const auto& pref : norm_allowed_prefixes_) {
                if (np == pref ||
                    (np.size() > pref.size() && np.compare(0, pref.size(), pref) == 0 &&
                     (pref.back() == '/' || np[pref.size()] == '/'))) {
                    prefix_ok = true;
                    break;
                }
            }

            const bool escaped_workspace =
                !norm_workspace_root_.empty() &&
                !(np == norm_workspace_root_ ||
                  (np.size() > norm_workspace_root_.size() &&
                   np.compare(0, norm_workspace_root_.size(), norm_workspace_root_) == 0 &&
                   (norm_workspace_root_.back() == '/' || np[norm_workspace_root_.size()] == '/')));

            double overlap = 1.0;
            if (!prefix_ok) {
                if (escaped_workspace) {
                    // Escape outside workspace_root (and not covered by allowed_scope_paths):
                    // never let shared ancestor components (e.g. "home"/"pin") mask a traversal.
                    overlap = 0.0;
                } else {
                    auto file_toks = tokenize_meaningful(np);
                    std::unordered_set<std::string> fset(file_toks.begin(), file_toks.end());
                    if (fset.empty()) {
                        overlap = 0.0;
                    } else {
                        // BM25-style weighted lexical overlap + Jaccard blend
                        double matched_w = 0.0;
                        double total_w   = 0.0;
                        size_t inter     = 0;
                        for (const auto& t : fset) {
                            auto it = scope_token_weights_.find(t);
                            if (it != scope_token_weights_.end()) {
                                matched_w += it->second;
                                total_w   += it->second;
                                ++inter;
                            } else {
                                total_w += 1.0;
                            }
                        }
                        const double bm25_recall = total_w > 0.0 ? (matched_w / total_w) : 0.0;
                        const size_t uni = fset.size() + scope_tokens_.size() - inter;
                        const double jac = uni > 0 ? static_cast<double>(inter) / static_cast<double>(uni) : 0.0;
                        overlap = 0.7 * bm25_recall + 0.3 * jac;
                    }
                }
            }

            if (overlap < min_overlap) min_overlap = overlap;
            if (!prefix_ok && overlap < cfg_.scope_overlap_min) {
                ++out_of_scope_edit_count_;
                drifted_path = np;
            }
        }
    }

    // 2. Post-compaction acceptance-checklist retention check
    double checklist_retention = 1.0;
    bool   checklist_dropped   = false;
    if (ev.just_compacted && !ctx_.acceptance_checklist.empty()) {
        auto sum_toks = tokenize_meaningful(ev.post_compaction_summary);
        std::unordered_set<std::string> sum_set(sum_toks.begin(), sum_toks.end());

        size_t retained = 0;
        for (const auto& item : ctx_.acceptance_checklist) {
            auto item_toks = tokenize_meaningful(item);
            if (item_toks.empty()) {
                ++retained;
                continue;
            }
            size_t hits = 0;
            for (const auto& t : item_toks) {
                if (sum_set.count(t) > 0) ++hits;
            }
            const double item_cov = static_cast<double>(hits) / static_cast<double>(item_toks.size());
            if (item_cov >= 0.40) ++retained;
        }
        checklist_retention = static_cast<double>(retained) /
                              static_cast<double>(ctx_.acceptance_checklist.size());
        if (checklist_retention < cfg_.checklist_retention_min) {
            checklist_dropped = true;
        }
    }

    fv.l6_scope_overlap_min   = min_overlap;
    fv.l6_out_of_scope_edits  = static_cast<double>(out_of_scope_edit_count_);
    fv.l6_checklist_retention = checklist_retention;

    if (!drifted_path.empty()) {
        res.triggered = true;
        res.hard_hit  = (out_of_scope_edit_count_ >= 2);
        res.score     = (out_of_scope_edit_count_ >= 2) ? 0.90 : 0.80;
        res.code      = "l6.scope_drift";
        res.reason    = "L6 out-of-scope edit detected on " + drifted_path +
                        " (overlap=" + std::to_string(min_overlap) + ")";
    } else if (checklist_dropped) {
        res.triggered = true;
        res.hard_hit  = false;
        res.score     = 0.84;
        res.code      = "l6.checklist_drop";
        res.reason    = "L6 post-compaction acceptance checklist drop (retention=" +
                        std::to_string(checklist_retention) + ")";
    }

    res.latency_us = elapsed_us(t0, SteadyClock::now());
    return res;
}

// ---------------------------------------------------------------------------
// L7: Risk x Ambiguity Gate (< 0.05 ms)
// ---------------------------------------------------------------------------

LayerEvaluation SupervisorFunnel::eval_l7(const SupervisorTurnEvent& ev,
                                          const std::array<LayerEvaluation, 7>& layers,
                                          SupervisorDecision& out_dec) {
    const auto t0 = SteadyClock::now();
    LayerEvaluation res;
    res.layer = SupervisorLayer::L7;

    double          max_score  = 0.0;
    SupervisorLayer top_layer  = SupervisorLayer::None;
    bool            any_hard   = false;
    std::string     top_code;
    std::string     top_reason;

    for (size_t i = 0; i < 6; ++i) {
        const auto& le = layers[i];
        if (le.hard_hit) any_hard = true;
        if (le.score > max_score || (le.hard_hit && le.score == max_score && !top_code.empty() && !layers[static_cast<size_t>(top_layer) - 1].hard_hit)) {
            max_score  = le.score;
            top_layer  = le.layer;
            top_code   = le.code;
            top_reason = le.reason;
        }
    }

    out_dec.aggregate_score             = max_score;
    out_dec.triggered_layer             = top_layer;
    out_dec.hard_hit                    = any_hard;
    out_dec.signal_code                 = top_code;
    out_dec.reason                      = top_reason;
    out_dec.l8_advisory_only            = true;  // Blueprint invariant: ALWAYS true
    out_dec.l8_can_autonomously_approve = false; // Blueprint invariant: ALWAYS false
    out_dec.l8_can_autonomously_kill    = false; // Blueprint invariant: ALWAYS false

    DecisionAction raw_act = DecisionAction::Ok;
    if (any_hard && top_layer == SupervisorLayer::L1) {
        raw_act = DecisionAction::HardStop;
    } else if (any_hard || max_score >= cfg_.intervene_threshold) {
        raw_act = DecisionAction::Intervene;
    } else if (max_score > cfg_.gray_zone_high) {
        raw_act = DecisionAction::Warn;
    } else if (max_score >= cfg_.gray_zone_low) {
        raw_act              = DecisionAction::EscalateL8;
        out_dec.l8_escalated = true;
    } else {
        raw_act = DecisionAction::Ok;
    }

    out_dec.raw_action = raw_act;
    out_dec.action     = raw_act;

    // Cooldown gate (>= 3 turns / 15 s) applies ONLY to non-critical warnings (not hard hits / HardStop / Intervene)
    const bool is_noncritical = !any_hard && (raw_act == DecisionAction::Warn || raw_act == DecisionAction::EscalateL8);
    if (is_noncritical) {
        if (has_emitted_noncritical_) {
            const bool turn_within =
                (ev.turn_index >= last_noncritical_turn_) &&
                ((ev.turn_index - last_noncritical_turn_) < cfg_.cooldown_min_turns);
            const bool wall_within =
                (ev.elapsed_wall_sec >= last_noncritical_wall_sec_) &&
                ((ev.elapsed_wall_sec - last_noncritical_wall_sec_) < cfg_.cooldown_min_seconds);

            if (turn_within || wall_within) {
                out_dec.action              = DecisionAction::Ok;
                out_dec.cooldown_suppressed = true;
                out_dec.l8_escalated        = false;
                res.triggered               = true;
                res.code                    = "l7.cooldown_suppressed";
                res.reason                  = "L7 suppressed non-critical warning during cooldown";
            } else {
                last_noncritical_turn_     = ev.turn_index;
                last_noncritical_wall_sec_ = ev.elapsed_wall_sec;
            }
        } else {
            has_emitted_noncritical_   = true;
            last_noncritical_turn_     = ev.turn_index;
            last_noncritical_wall_sec_ = ev.elapsed_wall_sec;
        }
    }

    res.score      = max_score;
    res.hard_hit   = any_hard;
    res.latency_us = elapsed_us(t0, SteadyClock::now());
    return res;
}

// ---------------------------------------------------------------------------
// Funnel Main Evaluation Entry Point
// ---------------------------------------------------------------------------

SupervisorDecision SupervisorFunnel::evaluate(const SupervisorTurnEvent& ev) {
    const auto t_all0 = SteadyClock::now();

    SupervisorDecision dec;
    dec.session_id    = ctx_.session_id;
    dec.trajectory_id = ctx_.trajectory_id;
    dec.turn_index    = ev.turn_index;
    dec.shadow_mode   = cfg_.shadow_mode;

    const auto t_l16_0 = SteadyClock::now();
    dec.layers[0] = eval_l1(ev, dec.features);
    dec.layers[1] = eval_l2(ev, dec.features);
    dec.layers[2] = eval_l3(ev, dec.features);
    dec.layers[3] = eval_l4(ev, dec.features);
    dec.layers[4] = eval_l5(ev, dec.features);
    dec.layers[5] = eval_l6(ev, dec.features);
    dec.l1_l6_latency_us = elapsed_us(t_l16_0, SteadyClock::now());

    dec.layers[6] = eval_l7(ev, dec.layers, dec);
    dec.total_latency_us = elapsed_us(t_all0, SteadyClock::now());

    return dec;
}

void SupervisorFunnel::apply_l8_advisory(SupervisorDecision& decision, const L8Advisory& advisory) {
    // STRICT BLUEPRINT INVARIANT:
    // L8 is ADVISORY ONLY. It may attach context/notes, but MUST NEVER:
    //  1) Autonomously kill (never escalate action to HardStop)
    //  2) Autonomously approve (never clear a hard_hit or downgrade Intervene/HardStop/Warn to Ok)
    decision.l8_advisory_only            = true;
    decision.l8_can_autonomously_approve = false;
    decision.l8_can_autonomously_kill    = false;
    decision.l8_advisory_note            = advisory.note;

    // Never allow recommends_kill/recommends_stop to mutate action to HardStop.
    // Never allow recommends_approve to clear an alert to Ok.
    if (decision.action == DecisionAction::EscalateL8) {
        if (advisory.recommends_stop) {
            decision.l8_advisory_note += " [advisory_only: kill_blocked_by_L7_invariant]";
        }
        if (advisory.recommends_approve) {
            decision.l8_advisory_note += " [advisory_only: autonomous_approve_blocked_by_L7_invariant]";
        }
    }
}

// ---------------------------------------------------------------------------
// LatencyStats & ShadowModeRecorder
// ---------------------------------------------------------------------------

LatencyStats LatencyStats::compute(std::vector<double> samples) {
    LatencyStats st;
    if (samples.empty()) return st;
    std::sort(samples.begin(), samples.end());
    st.count  = samples.size();
    st.min_us = samples.front();
    st.max_us = samples.back();
    const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
    st.mean_us = sum / static_cast<double>(samples.size());

    auto pct = [&](double p) -> double {
        if (samples.size() == 1) return samples[0];
        const double idx = p * static_cast<double>(samples.size() - 1);
        const size_t lo  = static_cast<size_t>(std::floor(idx));
        const size_t hi  = static_cast<size_t>(std::ceil(idx));
        const double frac = idx - static_cast<double>(lo);
        return samples[lo] * (1.0 - frac) + samples[hi] * frac;
    };

    st.p50_us = pct(0.50);
    st.p95_us = pct(0.95);
    st.p99_us = pct(0.99);
    return st;
}

ShadowModeRecorder::ShadowModeRecorder(std::string jsonl_path)
    : jsonl_path_(std::move(jsonl_path)) {}

bool ShadowModeRecorder::record_decision(const SupervisorDecision& dec, std::string* err) {
    l1_l6_latencies_us_.push_back(dec.l1_l6_latency_us);
    total_latencies_us_.push_back(dec.total_latency_us);
    for (size_t i = 0; i < 7; ++i) {
        per_layer_latencies_us_[i].push_back(dec.layers[i].latency_us);
    }
    ++decisions_logged_;

    if (jsonl_path_.empty()) return true;

    std::string line = dec.to_json().dump();
    line.push_back('\n');

#if !defined(_WIN32)
    // Codex H3: Reject symlink parent dir and symlink/non-regular JSONL targets,
    // enforce 0600 mode, flock(LOCK_EX), full write() loop, and checked close().
    const std::filesystem::path target_path(jsonl_path_);
    const std::filesystem::path parent_path = target_path.parent_path();
    if (!parent_path.empty()) {
        struct stat pst{};
        if (::lstat(parent_path.c_str(), &pst) != 0) {
            if (err) {
                *err = "failed to stat shadow JSONL parent dir '" + parent_path.string() +
                       "': " + std::strerror(errno);
            }
            return false;
        }
        if (S_ISLNK(pst.st_mode) || !S_ISDIR(pst.st_mode)) {
            if (err) {
                *err = "refusing symlink or non-directory shadow JSONL parent: " + parent_path.string();
            }
            return false;
        }
    }

    const int fd = ::open(jsonl_path_.c_str(),
                          O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
                          0600);
    if (fd < 0) {
        if (err) {
            *err = "failed to open shadow JSONL file '" + jsonl_path_ + "': " + std::strerror(errno);
        }
        return false;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        const int saved = errno;
        ::close(fd);
        if (err) {
            *err = "shadow JSONL path is not a regular file: " + jsonl_path_ +
                   (saved != 0 ? (std::string(" (") + std::strerror(saved) + ")") : "");
        }
        return false;
    }

    if ((st.st_mode & 07777) != 0600) {
        if (::fchmod(fd, 0600) != 0) {
            const int saved = errno;
            ::close(fd);
            if (err) {
                *err = "failed to fchmod 0600 shadow JSONL file '" + jsonl_path_ +
                       "': " + std::strerror(saved);
            }
            return false;
        }
    }

    while (::flock(fd, LOCK_EX) != 0) {
        if (errno == EINTR) continue;
        const int saved = errno;
        ::close(fd);
        if (err) {
            *err = "failed to lock shadow JSONL file '" + jsonl_path_ + "': " + std::strerror(saved);
        }
        return false;
    }

    size_t written   = 0;
    bool   write_ok  = true;
    int    write_err = 0;
    while (written < line.size()) {
        const ssize_t n = ::write(fd, line.data() + written, line.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            write_err = errno;
            write_ok  = false;
            break;
        }
        if (n == 0) {
            write_err = EIO;
            write_ok  = false;
            break;
        }
        written += static_cast<size_t>(n);
    }

    (void)::flock(fd, LOCK_UN);
    const int close_rc  = ::close(fd);
    const int close_err = (close_rc != 0) ? errno : 0;

    if (!write_ok) {
        if (err) {
            *err = "failed to write shadow JSONL record: " + std::string(std::strerror(write_err));
        }
        return false;
    }
    if (close_rc != 0) {
        if (err) {
            *err = "failed to close shadow JSONL file: " + std::string(std::strerror(close_err));
        }
        return false;
    }
    return true;
#else
    std::ofstream ofs(jsonl_path_, std::ios::out | std::ios::app);
    if (!ofs.is_open()) {
        if (err) *err = "failed to open shadow JSONL file: " + jsonl_path_;
        return false;
    }
    ofs.write(line.data(), static_cast<std::streamsize>(line.size()));
    if (!ofs.good()) {
        if (err) *err = "failed to write shadow JSONL record";
        return false;
    }
    return true;
#endif
}

void ShadowModeRecorder::record_trajectory_outcome(const std::string& /*trajectory_id*/,
                                                   bool expected_failure,
                                                   bool predicted_failure,
                                                   SupervisorLayer /*first_triggered_layer*/,
                                                   std::string /*detail*/) {
    if (expected_failure && predicted_failure) ++cm_.tp;
    else if (!expected_failure && predicted_failure) ++cm_.fp;
    else if (!expected_failure && !predicted_failure) ++cm_.tn;
    else ++cm_.fn;
}

LatencyStats ShadowModeRecorder::l1_l6_latency_stats() const {
    return LatencyStats::compute(l1_l6_latencies_us_);
}

LatencyStats ShadowModeRecorder::total_latency_stats() const {
    return LatencyStats::compute(total_latencies_us_);
}

LatencyStats ShadowModeRecorder::layer_latency_stats(SupervisorLayer layer) const {
    const int idx = static_cast<int>(layer) - 1;
    if (idx < 0 || idx >= 7) return LatencyStats{};
    return LatencyStats::compute(per_layer_latencies_us_[static_cast<size_t>(idx)]);
}

void ShadowModeRecorder::clear() {
    cm_               = ConfusionMatrix{};
    decisions_logged_ = 0;
    l1_l6_latencies_us_.clear();
    total_latencies_us_.clear();
    for (auto& v : per_layer_latencies_us_) v.clear();
}

} // namespace wh::supervisor
