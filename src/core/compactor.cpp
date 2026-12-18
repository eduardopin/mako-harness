#include "harness/compactor.hpp"

#include "harness/json.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

namespace wh {

namespace {

uint32_t safe_count(const std::string& text,
                    const ThreeTierCompactor::TokenCountFn& count_tokens,
                    uint32_t cached_hint) {
    if (count_tokens) return count_tokens(text);
    if (cached_hint > 0) return cached_hint;
    return static_cast<uint32_t>((text.size() + 3) / 4);
}

bool is_canonical_within(const std::filesystem::path& root,
                         const std::filesystem::path& target) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path r = fs::weakly_canonical(fs::absolute(root, ec), ec);
    if (ec || r.empty()) return false;
    fs::path t = fs::weakly_canonical(fs::absolute(target, ec), ec);
    if (ec || t.empty()) return false;
    auto rit = r.begin();
    auto tit = t.begin();
    for (; rit != r.end(); ++rit, ++tit) {
        if (tit == t.end() || *rit != *tit) return false;
    }
    return true;
}

bool verify_chain_no_symlinks(const std::filesystem::path& base,
                              const std::filesystem::path& rel) {
    namespace fs = std::filesystem;
    if (rel.is_absolute()) return false;
    fs::path cur = base;
    for (const auto& part : rel) {
        if (part.empty() || part == ".") continue;
        if (part == "..") return false;
        cur /= part;
#ifdef _WIN32
        std::error_code ec;
        auto st = fs::symlink_status(cur, ec);
        if (!ec && fs::is_symlink(st)) return false;
#else
        struct stat st{};
        if (::lstat(cur.c_str(), &st) == 0) {
            if (S_ISLNK(st.st_mode)) return false;
        }
#endif
    }
    return true;
}

bool ensure_private_dir_chain(const std::filesystem::path& base,
                              const std::filesystem::path& rel_dir) {
    namespace fs = std::filesystem;
    if (rel_dir.is_absolute()) return false;
    fs::path cur = base;
    for (const auto& part : rel_dir) {
        if (part.empty() || part == ".") continue;
        if (part == "..") return false;
        cur /= part;
#ifdef _WIN32
        std::error_code ec;
        auto st = fs::symlink_status(cur, ec);
        if (!ec && fs::exists(st)) {
            if (fs::is_symlink(st) || !fs::is_directory(st)) return false;
        } else {
            fs::create_directories(cur, ec);
            if (ec) return false;
        }
#else
        struct stat st{};
        if (::lstat(cur.c_str(), &st) == 0) {
            if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return false;
        } else {
            if (::mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST) return false;
            if (::lstat(cur.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
                return false;
            }
        }
#endif
    }
    return is_canonical_within(base, cur);
}

bool atomic_write_private_file_at(const std::filesystem::path& dir,
                                  const std::string& filename,
                                  const std::string& data) {
    static std::atomic<uint64_t> tmp_seq{0};
    if (filename.empty() || filename.find('/') != std::string::npos ||
        filename == "." || filename == "..") {
        return false;
    }
    const std::filesystem::path target = dir / filename;
#ifdef _WIN32
    std::error_code ec;
    auto st = std::filesystem::symlink_status(target, ec);
    if (!ec && std::filesystem::exists(st)) {
        if (std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) return false;
    }
    const std::string tmp_name = "." + filename + ".mako.tmp." +
                                 std::to_string(static_cast<uint64_t>(::getpid())) + "." +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    const std::filesystem::path tmp_path = dir / tmp_name;
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!ofs) {
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
    }
    std::filesystem::rename(tmp_path, target, ec);
    if (ec) {
        std::filesystem::remove(target, ec);
        ec.clear();
        std::filesystem::rename(tmp_path, target, ec);
        if (ec) {
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
    }
    return true;
#else
    struct stat st{};
    if (::lstat(target.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) return false;
    }

    const std::string tmp_name = "." + filename + ".mako.tmp." +
                                 std::to_string(static_cast<uint64_t>(::getpid())) + "." +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    const std::filesystem::path tmp_path = dir / tmp_name;

    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;

    size_t written = 0;
    bool ok = true;
    while (written < data.size()) {
        const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        written += static_cast<size_t>(n);
    }
    if (ok && ::fsync(fd) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
    if (!ok) {
        ::unlink(tmp_path.c_str());
        return false;
    }
    if (::rename(tmp_path.c_str(), target.c_str()) != 0) {
        ::unlink(tmp_path.c_str());
        return false;
    }
    return true;
#endif
}

bool write_private_under_base(const std::filesystem::path& base,
                              const std::filesystem::path& rel_dir,
                              const std::string& filename,
                              const std::string& data) {
    if (!ensure_private_dir_chain(base, rel_dir)) return false;
    return atomic_write_private_file_at(base / rel_dir, filename, data);
}

bool read_regular_file_nofollow(const std::filesystem::path& base,
                                const std::filesystem::path& rel_path,
                                std::string& out_data) {
    namespace fs = std::filesystem;
    out_data.clear();
    if (!verify_chain_no_symlinks(base, rel_path)) return false;
    const fs::path full = base / rel_path;
    if (!is_canonical_within(base, full.parent_path())) return false;
#ifdef _WIN32
    std::error_code ec;
    auto st = fs::symlink_status(full, ec);
    if (ec || fs::is_symlink(st) || !fs::is_regular_file(st)) return false;
    std::ifstream ifs(full, std::ios::binary);
    if (!ifs) return false;
    out_data.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    return true;
#else
    const int fd = ::open(full.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }

    char buf[8192];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            out_data.clear();
            return false;
        }
        if (n == 0) break;
        out_data.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return true;
#endif
}

bool read_regular_file_nofollow_abs(const std::filesystem::path& dir_base,
                                    const std::filesystem::path& rel_path,
                                    std::string& out_data) {
#ifdef _WIN32
    std::error_code ec;
    auto st = std::filesystem::symlink_status(dir_base, ec);
    if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_directory(st)) {
        return false;
    }
#else
    struct stat st{};
    if (::lstat(dir_base.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
        return false;
    }
#endif
    return read_regular_file_nofollow(dir_base, rel_path, out_data);
}

bool is_ingest_offload_exempt_tool(const std::string& tool_name) {
    return tool_name == "read_file" ||
           tool_name == "read_file_hashline" ||
           tool_name == "read_artifact" ||
           tool_name == "tool_search";
}

std::string sanitize_single_line(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prev_space = false;
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prev_space && !out.empty()) {
                out.push_back(' ');
                prev_space = true;
            }
        } else if (c == '"') {
            out.push_back('\'');
            prev_space = false;
        } else if (c >= 0x20 && c != 0x7F) {
            out.push_back(static_cast<char>(c));
            prev_space = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string extract_tail_single_line(const std::string& content, size_t max_chars) {
    size_t raw_window = max_chars * 3;
    std::string raw_tail = (content.size() > raw_window)
        ? content.substr(content.size() - raw_window)
        : content;
    std::string clean = sanitize_single_line(raw_tail);
    if (clean.size() > max_chars) {
        clean = clean.substr(clean.size() - max_chars);
        size_t first_non_ws = 0;
        while (first_non_ws < clean.size() && clean[first_non_ws] == ' ') ++first_non_ws;
        if (first_non_ws > 0) clean.erase(0, first_non_ws);
    }
    return clean;
}

std::string build_smol_prompt(const std::vector<Message>& history,
                              size_t prefix_end,
                              const std::string& gt_markdown,
                              const std::vector<std::string>& artifact_refs) {
    std::ostringstream os;
    os << "Summarize the active engineering session in <= 600 tokens for a silent context handoff.\n"
       << "The Ground Truth Ledger below is sovereign; focus ONLY on key reasoning, root causes, "
       << "blockers, and exact next steps.\n\n"
       << gt_markdown << "\n";

    if (!artifact_refs.empty()) {
        os << "Pruned artifact IDs: ";
        for (size_t i = 0; i < artifact_refs.size(); ++i) {
            if (i) os << ", ";
            os << artifact_refs[i];
        }
        os << "\n\n";
    }

    os << "### Recent Session Excerpt\n";
    size_t non_prefix = (history.size() > prefix_end) ? (history.size() - prefix_end) : 0;
    size_t start = prefix_end + (non_prefix > 16 ? (non_prefix - 16) : 0);
    for (size_t i = start; i < history.size(); ++i) {
        const auto& m = history[i];
        os << "[" << role_name(m.role) << " turn=" << m.turn_index << "]: ";
        if (m.content.size() > 400) {
            os << m.content.substr(0, 400) << "...\n";
        } else {
            os << m.content << "\n";
        }
    }
    return os.str();
}

std::string build_deterministic_fallback_summary(const std::vector<Message>& history,
                                                 size_t prefix_end,
                                                 const HandoffPacket& pkt) {
    std::ostringstream os;
    os << "Deterministic handoff fallback (no smol model response).\n";

    bool has_pending = false;
    for (const auto& s : pkt.plan_steps) {
        if (s.status == StepStatus::InProgress || s.status == StepStatus::Pending ||
            s.status == StepStatus::Failed) {
            if (!has_pending) {
                os << "Next steps:\n";
                has_pending = true;
            }
            os << "- [" << step_status_str(s.status) << "] " << s.title << "\n";
        }
    }

    for (size_t i = history.size(); i > prefix_end; --i) {
        const auto& m = history[i - 1];
        if (m.role == Role::User || m.role == Role::Assistant) {
            std::string snippet = sanitize_single_line(m.content);
            if (snippet.size() > 240) snippet.resize(240);
            os << "Last " << role_name(m.role) << " message (turn " << m.turn_index
               << "): " << snippet << "\n";
            break;
        }
    }
    return os.str();
}

std::string build_handoff_continuation_message(const HandoffPacket& pkt,
                                               const std::string& gt_markdown) {
    std::ostringstream os;
    os << "[AUTO-HANDOFF #" << pkt.seq
       << " | prev_ctx=" << pkt.prev_ctx_tokens << " tok]\n"
       << "Context was silently compacted. Ground Truth below is authoritative.\n\n"
       << gt_markdown << "\n"
       << "## Smol Summary & Next Steps\n"
       << pkt.smol_summary << "\n";

    if (!pkt.artifact_refs.empty()) {
        os << "\n## Externalized Artifacts (use read_artifact(id, start_line, end_line))\n";
        for (const auto& id : pkt.artifact_refs) {
            os << "- artifact:" << id << "\n";
        }
    }
    return os.str();
}

std::string build_seamless_continuation_message(const HandoffPacket& pkt,
                                                const std::string& gt_markdown,
                                                uint32_t kept_recent_messages) {
    std::ostringstream os;
    os << "[SEAMLESS-COMPACTION #" << pkt.seq
       << " | prev_ctx=" << pkt.prev_ctx_tokens << " tok"
       << " | kept_recent=" << kept_recent_messages << " msgs]\n"
       << "Older turns were seamlessly compacted; the last " << kept_recent_messages
       << " recent messages follow intact below. Ground Truth below is authoritative.\n\n"
       << gt_markdown << "\n"
       << "## Smol Summary & Next Steps\n"
       << pkt.smol_summary << "\n";

    if (!pkt.artifact_refs.empty()) {
        os << "\n## Externalized Artifacts (use read_artifact(id, start_line, end_line))\n";
        for (const auto& id : pkt.artifact_refs) {
            os << "- artifact:" << id << "\n";
        }
    }
    return os.str();
}

std::string format_compact_tokens(uint32_t tokens) {
    if (tokens >= 1000u) {
        uint32_t tenths = (tokens + 50u) / 100u;
        return std::to_string(tenths / 10u) + "." + std::to_string(tenths % 10u) + "K";
    }
    return std::to_string(tokens);
}

std::string build_seamless_banner(const SeamlessCompactionNote& note) {
    int pct_round = static_cast<int>(note.savings_pct + 0.5f);
    if (pct_round < 0) pct_round = 0;
    if (pct_round > 100) pct_round = 100;

    std::string files_lbl = std::to_string(note.edited_files_preserved) +
        (note.edited_files_preserved == 1u ? " arquivo" : " arquivos");
    std::string decs_lbl = std::to_string(note.decisions_preserved) +
        (note.decisions_preserved == 1u ? " decisao" : " decisoes");

    std::ostringstream os;
    os << "✦ Contexto compactado automaticamente: "
       << format_compact_tokens(note.tokens_before) << " -> "
       << format_compact_tokens(note.tokens_after) << " tok (-" << pct_round << "%) · "
       << files_lbl << " e " << decs_lbl << " preservados";
    return os.str();
}

bool is_internal_harness_path(const std::string& p) {
    return p == ".mako" || p.rfind(".mako/", 0) == 0 ||
           p == ".harness" || p.rfind(".harness/", 0) == 0;
}

std::vector<std::string> filter_user_git_files(const std::vector<std::string>& files) {
    std::vector<std::string> out;
    out.reserve(files.size());
    for (const auto& f : files) {
        if (!is_internal_harness_path(f)) out.push_back(f);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string format_dirty_signature(const GitState& git) {
    if (!git.is_git_repo) return "non-git";
    auto mod  = filter_user_git_files(git.modified_files);
    auto add  = filter_user_git_files(git.added_files);
    auto untr = filter_user_git_files(git.untracked_files);
    std::ostringstream os;
    os << mod.size() << " modified, " << add.size() << " added, " << untr.size() << " untracked";
    std::vector<std::string> listed;
    for (const auto& f : mod)  if (listed.size() < 8) listed.push_back("M:" + f);
    for (const auto& f : add)  if (listed.size() < 8) listed.push_back("A:" + f);
    for (const auto& f : untr) if (listed.size() < 8) listed.push_back("?:" + f);
    if (!listed.empty()) {
        os << " [";
        for (size_t i = 0; i < listed.size(); ++i) {
            if (i) os << ", ";
            os << listed[i];
        }
        os << "]";
    }
    return os.str();
}

std::string sanitize_slug(const std::string& raw) {
    std::string out;
    out.reserve(32);
    bool prev_dash = false;
    for (unsigned char c : raw) {
        if (std::isalnum(c)) {
            out.push_back(static_cast<char>(std::tolower(c)));
            prev_dash = false;
        } else if (!out.empty() && !prev_dash) {
            out.push_back('-');
            prev_dash = true;
        }
        if (out.size() >= 32) break;
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out.empty() ? "handoff" : out;
}

std::string format_utc_stamp_file(int64_t ts_ms) {
    std::time_t secs = static_cast<std::time_t>((ts_ms > 0 ? ts_ms : ledger_detail::now_ms()) / 1000);
    std::tm tm_utc{};
#ifdef _WIN32
    gmtime_s(&tm_utc, &secs);
#else
    ::gmtime_r(&secs, &tm_utc);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d%02d%02d",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    return buf;
}

std::string format_utc_stamp_human(int64_t ts_ms) {
    std::time_t secs = static_cast<std::time_t>((ts_ms > 0 ? ts_ms : ledger_detail::now_ms()) / 1000);
    std::tm tm_utc{};
#ifdef _WIN32
    gmtime_s(&tm_utc, &secs);
#else
    ::gmtime_r(&secs, &tm_utc);
#endif
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d UTC",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    return buf;
}

bool is_valid_git_sha_token(const std::string& s) {
    if (s.size() < 7 || s.size() > 40) return false;
    for (unsigned char c : s) {
        if (!std::isxdigit(c)) return false;
    }
    return true;
}

bool shas_match(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return a == b;
    if (a == b) return true;
    const size_t min_len = std::min(a.size(), b.size());
    if (min_len < 7) return false;
    return a.compare(0, min_len, b, 0, min_len) == 0;
}

std::string extract_backtick_token(const std::string& line, size_t start_pos, size_t* end_pos_out = nullptr) {
    size_t a = line.find('`', start_pos);
    if (a == std::string::npos) return {};
    size_t b = line.find('`', a + 1);
    if (b == std::string::npos) return {};
    if (end_pos_out) *end_pos_out = b + 1;
    return line.substr(a + 1, b - a - 1);
}

} // namespace

bool ThreeTierCompactor::is_valid_artifact_id(const std::string& artifact_id) {
    if (artifact_id.size() != 12) return false;
    for (unsigned char c : artifact_id) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) return false;
    }
    return true;
}

bool ThreeTierCompactor::should_auto_handoff(uint32_t ctx_used_tokens, const HarnessConfig& cfg) {
    if (cfg.ctx_effective_limit == 0) return false;
    float pct = (100.0f * static_cast<float>(ctx_used_tokens)) /
                static_cast<float>(cfg.ctx_effective_limit);
    return pct >= cfg.auto_handoff_effective_pct;
}

uint32_t ThreeTierCompactor::count_history_tokens(const std::vector<Message>& history,
                                                  const TokenCountFn& count_tokens) {
    uint32_t total = 0;
    for (const auto& m : history) {
        total += safe_count(m.content, count_tokens, m.token_count);
    }
    return total;
}

size_t ThreeTierCompactor::find_safe_pi_split_index(const std::vector<Message>& history,
                                                    size_t prefix_end,
                                                    size_t desired_split_idx) {
    if (desired_split_idx <= prefix_end) return prefix_end;
    if (desired_split_idx >= history.size()) return history.size();

    size_t split = desired_split_idx;
    // Strict Pi Invariant:
    // 1) Never leave a Role::Tool orphaned at the start of the kept tail.
    // 2) Walk back past ALL consecutive Role::Tool messages so their paired
    //    Role::Assistant(tool_calls) message stays together with them in the kept tail.
    while (split > prefix_end && history[split].role == Role::Tool) {
        --split;
    }
    // Also if split landed right after an Assistant that still has unresolved tool_calls
    // matching any leading Tool (handled above), or if the message BEFORE split is an
    // Assistant with tool_calls whose Tool results start at split (handled above).
    // Check one extra safety condition: if split > prefix_end and history[split - 1]
    // is Assistant with non-empty tool_calls and history[split] is Tool, walk back 1 more.
    if (split > prefix_end && split < history.size() &&
        history[split].role == Role::Tool &&
        history[split - 1].role == Role::Assistant) {
        --split;
    }
    return split;
}

bool ThreeTierCompactor::has_valid_pi_tool_pairs(const std::vector<Message>& history) {
    bool in_tool_phase = false;
    std::unordered_set<std::string> expected_call_ids;
    bool allow_untagged_tool = false;

    for (const auto& m : history) {
        if (m.role == Role::Assistant) {
            expected_call_ids.clear();
            allow_untagged_tool = false;
            if (!m.tool_calls.empty()) {
                in_tool_phase = true;
                for (const auto& tc : m.tool_calls) {
                    if (!tc.id.empty()) expected_call_ids.insert(tc.id);
                    else allow_untagged_tool = true;
                }
            } else {
                // Assistant message without explicit tool_calls array (e.g. text-only or legacy test)
                in_tool_phase = false;
                allow_untagged_tool = true;
            }
        } else if (m.role == Role::Tool) {
            if (!in_tool_phase && !allow_untagged_tool) {
                return false; // Orphan Tool message with no preceding Assistant!
            }
            if (!expected_call_ids.empty() && !m.tool_call_id.empty()) {
                if (expected_call_ids.find(m.tool_call_id) == expected_call_ids.end()) {
                    return false; // Tool result does not match any preceding Assistant tool_call!
                }
            }
        } else if (m.role == Role::User) {
            in_tool_phase = false;
            expected_call_ids.clear();
            allow_untagged_tool = false;
        }
    }
    return true;
}

ThreeTierCompactor::OffloadResult ThreeTierCompactor::offload_tool_output_on_ingest(
    const std::string& tool_name,
    const std::string& raw_output,
    const HarnessConfig& cfg,
    const TokenCountFn& count_tokens,
    size_t log_line_threshold) {
    if (!configured_) {
        workspace_dir_ = cfg.workspace_dir.empty() ? "." : cfg.workspace_dir;
        harness_dir_   = cfg.harness_dir.empty() ? ".harness" : cfg.harness_dir;
    }

    OffloadResult res;
    res.raw_tokens = safe_count(raw_output, count_tokens, 0);

    // H2: NEVER offload content the model explicitly requested to read/search!
    if (is_ingest_offload_exempt_tool(tool_name)) {
        res.offloaded  = false;
        res.content    = raw_output;
        res.out_tokens = res.raw_tokens;
        return res;
    }

    size_t line_count = 0;
    for (char c : raw_output) {
        if (c == '\n') ++line_count;
    }
    if (!raw_output.empty() && raw_output.back() != '\n') ++line_count;

    const bool exceeds_tokens = (res.raw_tokens > cfg.prune_threshold_tokens);
    const bool exceeds_log_lines =
        (tool_name == "run_command" || tool_name == "bash" || tool_name == "ctest") &&
        (line_count > log_line_threshold);

    if (!exceeds_tokens && !exceeds_log_lines) {
        res.offloaded  = false;
        res.content    = raw_output;
        res.out_tokens = res.raw_tokens;
        return res;
    }

    const std::string sha12 = Sha256::hash_hex(raw_output, 12);
    const std::filesystem::path ws(workspace_dir_.empty() ? "." : workspace_dir_);
    const std::filesystem::path art_rel_dir = std::filesystem::path(".mako") / "artifacts";
    const std::filesystem::path art_path = ws / art_rel_dir / (sha12 + ".txt");
    const std::string rel_path = ".mako/artifacts/" + sha12 + ".txt";

    if (!write_private_under_base(ws, art_rel_dir, sha12 + ".txt", raw_output)) {
        res.offloaded  = false;
        res.content    = raw_output;
        res.out_tokens = res.raw_tokens;
        return res;
    }

    std::string compact;
    if (line_count > log_line_threshold) {
        auto lc = compress_log_for_ingestion(raw_output, sha12, rel_path, log_line_threshold);
        compact = std::move(lc.text);
    } else {
        // Large single-line or few-line output: preserve error snippets + tail + artifact ref.
        std::string tail_str = extract_tail_single_line(raw_output, 240);
        std::ostringstream stub;
        stub << "[offload-on-ingest | tool=\"" << sanitize_single_line(tool_name.empty() ? "tool" : tool_name)
             << "\" | " << res.raw_tokens << " tok -> " << rel_path
             << " | [artifact:" << sha12 << "]]\n"
             << "tail: \"" << tail_str << "\"\n"
             << "[use read_artifact(\"" << sha12 << "\", start_line, end_line) to inspect full output]\n";
        compact = stub.str();
    }

    uint32_t out_toks = safe_count(compact, count_tokens, 0);
    // If the compressed view somehow isn't smaller than raw, fallback to ultra-compact stub.
    if (out_toks >= res.raw_tokens) {
        std::string tail_str = extract_tail_single_line(raw_output, 160);
        std::ostringstream stub;
        stub << "[artifact:" << sha12
             << " | tool=\"" << sanitize_single_line(tool_name.empty() ? "tool" : tool_name)
             << "\" | " << res.raw_tokens << " tok -> " << rel_path
             << " | tail: \"" << tail_str << "\"]";
        compact  = stub.str();
        out_toks = safe_count(compact, count_tokens, 0);
    }

    res.offloaded     = true;
    res.content       = std::move(compact);
    res.artifact_id   = sha12;
    res.artifact_path = art_path.string();
    res.out_tokens    = out_toks;
    return res;
}

ThreeTierCompactor::MicrocompactDecision ThreeTierCompactor::should_run_microcompact_batch(
    const std::vector<Message>& history,
    uint32_t current_turn,
    const HarnessConfig& cfg,
    const TokenCountFn& count_tokens,
    double expected_remaining_turns,
    bool cache_cold_or_pressure) {
    MicrocompactDecision dec;

    size_t first_candidate_idx = history.size();
    uint64_t total_saved = 0;

    for (size_t i = 0; i < history.size(); ++i) {
        const auto& m = history[i];
        if (m.role != Role::Tool) continue;
        if (m.pruned) continue;

        const uint64_t eligible_turn = static_cast<uint64_t>(m.turn_index) +
                                       static_cast<uint64_t>(cfg.prune_keep_recent_turns);
        if (static_cast<uint64_t>(current_turn) < eligible_turn) continue;

        const uint32_t orig_toks = safe_count(m.content, count_tokens, m.token_count);
        if (orig_toks <= cfg.prune_threshold_tokens) continue;

        if (first_candidate_idx == history.size()) {
            first_candidate_idx = i;
        }
        const uint32_t est_stub_toks = std::min<uint32_t>(orig_toks, 48u);
        total_saved += static_cast<uint64_t>(orig_toks - est_stub_toks);
        ++dec.candidate_count;
    }

    if (dec.candidate_count == 0) {
        dec.should_run = false;
        dec.reason     = "no eligible oversized tool outputs";
        return dec;
    }

    // All messages strictly AFTER first_candidate_idx will have their KV/prompt cache invalidated!
    uint64_t suffix_tokens = 0;
    for (size_t j = first_candidate_idx + 1; j < history.size(); ++j) {
        suffix_tokens += static_cast<uint64_t>(safe_count(history[j].content, count_tokens, history[j].token_count));
    }

    dec.estimated_saved_toks = total_saved;
    dec.suffix_tokens_busted = suffix_tokens;
    dec.net_weighted_savings = CockpitEngine::microcompact_net_savings_weighted(
        total_saved, suffix_tokens, expected_remaining_turns);

    if (cache_cold_or_pressure) {
        dec.should_run = true;
        dec.reason     = "cache cold or context pressure override";
    } else if (CockpitEngine::microcompact_payback_positive(
                   total_saved, suffix_tokens, expected_remaining_turns)) {
        dec.should_run = true;
        dec.reason     = "positive payback: S*w_read*E[T] > R*(w_write-w_read)";
    } else {
        dec.should_run = false;
        dec.reason     = "blocked by payback gate (cache-bust cost exceeds future savings)";
    }
    return dec;
}

ThreeTierCompactor::PruneResult ThreeTierCompactor::run_payback_gated_microcompact(
    std::vector<Message>& history,
    uint32_t current_turn,
    const HarnessConfig& cfg,
    const TokenCountFn& count_tokens,
    double expected_remaining_turns,
    bool cache_cold_or_pressure,
    MicrocompactDecision* decision_out) {
    auto dec = should_run_microcompact_batch(
        history, current_turn, cfg, count_tokens, expected_remaining_turns, cache_cold_or_pressure);
    if (decision_out) *decision_out = dec;
    if (!dec.should_run) {
        return PruneResult{};
    }
    return prune_old_tool_outputs(history, current_turn, cfg, count_tokens);
}

ThreeTierCompactor::PruneResult ThreeTierCompactor::prune_old_tool_outputs(
    std::vector<Message>& history,
    uint32_t current_turn,
    const HarnessConfig& cfg,
    const TokenCountFn& count_tokens) {
    if (!configured_) {
        workspace_dir_ = cfg.workspace_dir.empty() ? "." : cfg.workspace_dir;
        harness_dir_   = cfg.harness_dir.empty() ? ".harness" : cfg.harness_dir;
    }

    PruneResult res;
    const std::filesystem::path ws(workspace_dir_.empty() ? "." : workspace_dir_);
    const std::filesystem::path hd(harness_dir_.empty() ? ".harness" : harness_dir_);
    std::string harness_label = harness_dir_.empty() ? ".harness" : harness_dir_;
    while (harness_label.size() > 1 && harness_label.back() == '/') {
        harness_label.pop_back();
    }

    for (auto& m : history) {
        if (m.role != Role::Tool) continue;
        if (m.pruned) continue;

        uint64_t eligible_turn = static_cast<uint64_t>(m.turn_index) +
                                 static_cast<uint64_t>(cfg.prune_keep_recent_turns);
        if (static_cast<uint64_t>(current_turn) < eligible_turn) continue;

        uint32_t orig_toks = safe_count(m.content, count_tokens, m.token_count);
        if (orig_toks <= cfg.prune_threshold_tokens) continue;

        std::string sha12 = Sha256::hash_hex(m.content, 12);
        bool wrote = false;
        if (hd.is_absolute()) {
#ifdef _WIN32
            std::error_code hec;
            auto hst = std::filesystem::symlink_status(hd, hec);
            bool hd_ok = (!hec && std::filesystem::exists(hst))
                             ? (!std::filesystem::is_symlink(hst) && std::filesystem::is_directory(hst))
                             : std::filesystem::create_directories(hd, hec);
            if (hd_ok) {
                wrote = write_private_under_base(hd, "artifacts", sha12 + ".txt", m.content);
            }
#else
            struct stat st{};
            if (::lstat(hd.c_str(), &st) == 0 ? (!S_ISLNK(st.st_mode) && S_ISDIR(st.st_mode))
                                              : (::mkdir(hd.c_str(), 0700) == 0)) {
                wrote = write_private_under_base(hd, "artifacts", sha12 + ".txt", m.content);
            }
#endif
        } else {
            wrote = write_private_under_base(ws, hd / "artifacts", sha12 + ".txt", m.content);
        }
        if (!wrote) {
            continue;
        }

        std::string tool_label = sanitize_single_line(m.tool_name.empty() ? "tool" : m.tool_name);
        std::string tail_str   = extract_tail_single_line(m.content, 120);

        std::ostringstream stub;
        stub << "[artifact:" << sha12
             << " | tool=\"" << tool_label << "\""
             << " | " << orig_toks << " tok -> " << harness_label << "/artifacts/" << sha12 << ".txt"
             << " | tail: \"" << tail_str << "\"]";

        m.content     = stub.str();
        m.pruned      = true;
        m.artifact_id = sha12;
        uint32_t new_toks = safe_count(m.content, count_tokens, 0);
        m.token_count = new_toks;

        res.pruned_count++;
        if (orig_toks > new_toks) {
            res.tokens_saved += (orig_toks - new_toks);
        }
        res.artifact_ids.push_back(sha12);
    }
    return res;
}

ThreeTierCompactor::PruneResult ThreeTierCompactor::prune_intra_turn_tool_outputs(
    std::vector<Message>& history,
    size_t keep_recent_messages,
    const HarnessConfig& cfg,
    const TokenCountFn& count_tokens) {
    PruneResult res;
    if (history.size() <= keep_recent_messages) return res;
    if (!configured_) {
        workspace_dir_ = cfg.workspace_dir.empty() ? "." : cfg.workspace_dir;
        harness_dir_   = cfg.harness_dir.empty() ? ".harness" : cfg.harness_dir;
    }

    const size_t limit = history.size() - keep_recent_messages;
    const std::filesystem::path ws(workspace_dir_.empty() ? "." : workspace_dir_);
    const std::filesystem::path hd(harness_dir_.empty() ? ".harness" : harness_dir_);
    std::string harness_label = harness_dir_.empty() ? ".harness" : harness_dir_;
    while (harness_label.size() > 1 && harness_label.back() == '/') {
        harness_label.pop_back();
    }

    const uint32_t threshold = (cfg.prune_threshold_tokens > 0) ? cfg.prune_threshold_tokens : 600u;

    for (size_t i = 0; i < limit; ++i) {
        auto& m = history[i];
        if (m.role != Role::Tool) continue;
        if (m.pruned) continue;

        const uint32_t orig_toks = safe_count(m.content, count_tokens, m.token_count);
        if (orig_toks <= threshold) continue;

        const std::string sha12 = Sha256::hash_hex(m.content, 12);
        bool wrote = false;
        if (hd.is_absolute()) {
            wrote = write_private_under_base(hd, "artifacts", sha12 + ".txt", m.content);
        } else {
            wrote = write_private_under_base(ws, hd / "artifacts", sha12 + ".txt", m.content);
        }
        if (!wrote) {
            // Fallback: even if disk is read-only, bound huge in-memory tool output so context cannot overflow.
            if (m.content.size() > 2400u) {
                std::string head = m.content.substr(0, 800);
                std::string tail = m.content.substr(m.content.size() - 800);
                m.content = head + "\n... [intra-turn compacted " + std::to_string(orig_toks) +
                            " tok] ...\n" + tail;
                m.pruned = true;
                const uint32_t new_toks = safe_count(m.content, count_tokens, 0);
                m.token_count = new_toks;
                res.pruned_count++;
                if (orig_toks > new_toks) res.tokens_saved += (orig_toks - new_toks);
            }
            continue;
        }

        std::string tool_label = sanitize_single_line(m.tool_name.empty() ? "tool" : m.tool_name);
        std::string tail_str   = extract_tail_single_line(m.content, 120);

        std::ostringstream stub;
        stub << "[artifact:" << sha12
             << " | tool=\"" << tool_label << "\""
             << " | " << orig_toks << " tok -> " << harness_label << "/artifacts/" << sha12 << ".txt"
             << " | tail: \"" << tail_str << "\"]";

        m.content     = stub.str();
        m.pruned      = true;
        m.artifact_id = sha12;
        const uint32_t new_toks = safe_count(m.content, count_tokens, 0);
        m.token_count = new_toks;

        res.pruned_count++;
        if (orig_toks > new_toks) {
            res.tokens_saved += (orig_toks - new_toks);
        }
        res.artifact_ids.push_back(sha12);
    }
    return res;
}

std::string ThreeTierCompactor::read_artifact(const std::string& artifact_id,
                                              int start_line,
                                              int end_line) const {
    if (!is_valid_artifact_id(artifact_id)) return {};
    if (start_line < 1) start_line = 1;
    if (end_line < start_line) return {};

    namespace fs = std::filesystem;
    const fs::path ws(workspace_dir_.empty() ? "." : workspace_dir_);
    const fs::path hd(harness_dir_.empty() ? ".harness" : harness_dir_);
    const std::string fname = artifact_id + ".txt";

    // H5: Strictly reject symlinks on every path component + open with O_NOFOLLOW + verify S_ISREG + workspace containment.
    std::string raw;
    bool loaded = false;
    if (hd.is_absolute()) {
        loaded = read_regular_file_nofollow_abs(hd, fs::path("artifacts") / fname, raw);
    } else {
        loaded = read_regular_file_nofollow(ws, hd / "artifacts" / fname, raw);
    }
    if (!loaded) {
        loaded = read_regular_file_nofollow(ws, fs::path(".mako") / "artifacts" / fname, raw);
    }
    if (!loaded) return {};

    std::istringstream in(raw);
    std::ostringstream out;
    std::string line;
    int lineno = 0;
    bool first = true;
    while (std::getline(in, line)) {
        ++lineno;
        if (lineno < start_line) continue;
        if (lineno > end_line) break;
        if (!first) out << '\n';
        first = false;
        out << line;
    }
    return out.str();
}

HandoffPacket ThreeTierCompactor::perform_auto_handoff(
    std::vector<Message>& history,
    GroundTruthLedger& ledger,
    uint32_t frozen_prefix_tokens,
    const TokenCountFn& count_tokens,
    SmolSummarizerFn smol_fn,
    const HarnessConfig& cfg) {
    if (!configured_ && ledger.is_open()) {
        workspace_dir_ = ledger.workspace_dir();
        harness_dir_   = ledger.harness_dir();
    } else if (!configured_) {
        workspace_dir_ = cfg.workspace_dir.empty() ? "." : cfg.workspace_dir;
        harness_dir_   = cfg.harness_dir.empty() ? ".harness" : cfg.harness_dir;
    }

    size_t prefix_end = 0;
    uint32_t leading_sys_tokens = 0;
    while (prefix_end < history.size() && history[prefix_end].role == Role::System) {
        leading_sys_tokens += safe_count(history[prefix_end].content, count_tokens,
                                         history[prefix_end].token_count);
        ++prefix_end;
    }

    uint32_t extra_frozen = 0;
    if (prefix_end == 0) {
        extra_frozen = frozen_prefix_tokens;
    } else if (frozen_prefix_tokens > leading_sys_tokens) {
        extra_frozen = frozen_prefix_tokens - leading_sys_tokens;
    }

    uint32_t prev_ctx_tokens = count_history_tokens(history, count_tokens) + extra_frozen;

    uint32_t max_turn = 0;
    for (const auto& m : history) {
        if (m.turn_index > max_turn) max_turn = m.turn_index;
    }

    HarnessConfig prune_cfg = cfg;
    prune_cfg.workspace_dir           = workspace_dir_;
    prune_cfg.harness_dir             = harness_dir_;
    prune_cfg.prune_keep_recent_turns = 0;
    prune_old_tool_outputs(history, max_turn, prune_cfg, count_tokens);

    std::vector<std::string> artifact_refs;
    std::set<std::string> seen_artifacts;
    for (const auto& m : history) {
        if (!m.artifact_id.empty() && seen_artifacts.insert(m.artifact_id).second) {
            artifact_refs.push_back(m.artifact_id);
        }
    }
    if (artifact_refs.size() > 24) {
        artifact_refs.erase(artifact_refs.begin(),
                            artifact_refs.begin() + static_cast<std::ptrdiff_t>(artifact_refs.size() - 24));
    }

    HandoffPacket pkt;
    pkt.seq             = ledger.next_handoff_seq();
    pkt.timestamp_ms    = ledger_detail::now_ms();
    pkt.prev_ctx_tokens = prev_ctx_tokens;
    pkt.git             = ledger.capture_git_state();
    pkt.plan_steps      = ledger.plan_steps();
    pkt.recent_tests    = ledger.recent_tests();
    pkt.edited_files    = ledger.edited_files();
    pkt.decisions       = ledger.decisions();
    pkt.artifact_refs   = artifact_refs;

    std::string gt_markdown = ledger.render_ground_truth_markdown(pkt.git);

    std::string smol_prompt = build_smol_prompt(history, prefix_end, gt_markdown, artifact_refs);
    std::string summary;
    if (smol_fn) {
        try {
            summary = ledger_detail::trim_copy(smol_fn(smol_prompt));
        } catch (...) {
            summary.clear();
        }
    }
    if (summary.empty()) {
        summary = build_deterministic_fallback_summary(history, prefix_end, pkt);
    }
    if (summary.size() > 2800) {
        summary.resize(2800);
        summary += "\n...[truncated]";
    }
    pkt.smol_summary = summary;

    std::vector<Message> fresh;
    fresh.reserve(prefix_end + 1);
    for (size_t i = 0; i < prefix_end; ++i) {
        fresh.push_back(history[i]);
    }

    Message handoff_msg;
    handoff_msg.role         = Role::User;
    handoff_msg.turn_index   = max_turn;
    handoff_msg.timestamp_ms = pkt.timestamp_ms;
    handoff_msg.content      = build_handoff_continuation_message(pkt, gt_markdown);
    handoff_msg.token_count  = safe_count(handoff_msg.content, count_tokens, 0);
    fresh.push_back(std::move(handoff_msg));

    history = std::move(fresh);
    pkt.new_ctx_tokens = count_history_tokens(history, count_tokens) + extra_frozen;

    std::filesystem::path handoff_file =
        resolve_harness_path() / "handoffs" / ("h-" + std::to_string(pkt.seq) + ".json");
    pkt.file_path = handoff_file.string();

    Json pkt_json = ledger_detail::handoff_to_json(pkt);
    {
        const std::filesystem::path ws(workspace_dir_.empty() ? "." : workspace_dir_);
        const std::filesystem::path hd(harness_dir_.empty() ? ".harness" : harness_dir_);
        const std::string fname = "h-" + std::to_string(pkt.seq) + ".json";
        if (hd.is_absolute()) {
#ifdef _WIN32
            std::error_code hec;
            auto hst = std::filesystem::symlink_status(hd, hec);
            bool hd_ok = (!hec && std::filesystem::exists(hst))
                             ? (!std::filesystem::is_symlink(hst) && std::filesystem::is_directory(hst))
                             : std::filesystem::create_directories(hd, hec);
            if (hd_ok) {
                (void)write_private_under_base(hd, "handoffs", fname, pkt_json.dump() + "\n");
            }
#else
            struct stat st{};
            if (::lstat(hd.c_str(), &st) == 0 ? (!S_ISLNK(st.st_mode) && S_ISDIR(st.st_mode))
                                              : (::mkdir(hd.c_str(), 0700) == 0)) {
                (void)write_private_under_base(hd, "handoffs", fname, pkt_json.dump() + "\n");
            }
#endif
        } else {
            (void)write_private_under_base(ws, hd / "handoffs", fname, pkt_json.dump() + "\n");
        }
    }
    (void)write_clear_pickup_markdown(pkt, workspace_dir_);

    ledger.record_handoff(pkt);

    return pkt;
}

SeamlessCompactionNote ThreeTierCompactor::perform_seamless_compaction(
    std::vector<Message>& history,
    GroundTruthLedger& ledger,
    uint32_t frozen_prefix_tokens,
    TokenCountFn count_fn,
    SmolCompleteFn smol_fn,
    uint32_t keep_recent_messages,
    HandoffPacket* pkt_out,
    const HarnessConfig& cfg) {
    if (!configured_ && ledger.is_open()) {
        workspace_dir_ = ledger.workspace_dir();
        harness_dir_   = ledger.harness_dir();
    } else if (!configured_) {
        workspace_dir_ = cfg.workspace_dir.empty() ? "." : cfg.workspace_dir;
        harness_dir_   = cfg.harness_dir.empty() ? ".harness" : cfg.harness_dir;
    }

    size_t prefix_end = 0;
    uint32_t leading_sys_tokens = 0;
    while (prefix_end < history.size() && history[prefix_end].role == Role::System) {
        leading_sys_tokens += safe_count(history[prefix_end].content, count_fn,
                                         history[prefix_end].token_count);
        ++prefix_end;
    }

    uint32_t extra_frozen = 0;
    if (prefix_end == 0) {
        extra_frozen = frozen_prefix_tokens;
    } else if (frozen_prefix_tokens > leading_sys_tokens) {
        extra_frozen = frozen_prefix_tokens - leading_sys_tokens;
    }

    uint32_t tokens_before = count_history_tokens(history, count_fn) + extra_frozen;

    uint32_t max_turn = 0;
    for (const auto& m : history) {
        if (m.turn_index > max_turn) max_turn = m.turn_index;
    }

    const size_t non_prefix = (history.size() > prefix_end) ? (history.size() - prefix_end) : 0;
    const size_t base_keep  = std::min<size_t>(keep_recent_messages, non_prefix);
    size_t split_idx        = history.size() - base_keep;

    if (base_keep > 0) {
        split_idx = find_safe_pi_split_index(history, prefix_end, split_idx);
    }

    std::vector<Message> older_slice;
    if (split_idx > prefix_end) {
        older_slice.assign(history.begin() + static_cast<std::ptrdiff_t>(prefix_end),
                           history.begin() + static_cast<std::ptrdiff_t>(split_idx));
    }

    std::vector<Message> kept_tail;
    if (split_idx < history.size()) {
        kept_tail.assign(history.begin() + static_cast<std::ptrdiff_t>(split_idx),
                         history.end());
    }

    HarnessConfig prune_cfg = cfg;
    prune_cfg.workspace_dir           = workspace_dir_;
    prune_cfg.harness_dir             = harness_dir_;
    prune_cfg.prune_keep_recent_turns = 0;
    if (!older_slice.empty()) {
        prune_old_tool_outputs(older_slice, max_turn, prune_cfg, count_fn);
    }

    std::vector<std::string> artifact_refs;
    std::set<std::string> seen_artifacts;
    for (const auto& m : older_slice) {
        if (!m.artifact_id.empty() && seen_artifacts.insert(m.artifact_id).second) {
            artifact_refs.push_back(m.artifact_id);
        }
    }
    for (const auto& m : kept_tail) {
        if (!m.artifact_id.empty() && seen_artifacts.insert(m.artifact_id).second) {
            artifact_refs.push_back(m.artifact_id);
        }
    }
    if (artifact_refs.size() > 24) {
        artifact_refs.erase(artifact_refs.begin(),
                            artifact_refs.begin() + static_cast<std::ptrdiff_t>(artifact_refs.size() - 24));
    }

    HandoffPacket pkt;
    pkt.seq             = ledger.next_handoff_seq();
    pkt.timestamp_ms    = ledger_detail::now_ms();
    pkt.prev_ctx_tokens = tokens_before;
    pkt.git             = ledger.capture_git_state();
    pkt.plan_steps      = ledger.plan_steps();
    pkt.recent_tests    = ledger.recent_tests();
    pkt.edited_files    = ledger.edited_files();
    pkt.decisions       = ledger.decisions();
    pkt.artifact_refs   = artifact_refs;

    std::string gt_markdown = ledger.render_ground_truth_markdown(pkt.git);

    std::string smol_prompt = build_smol_prompt(older_slice, 0, gt_markdown, artifact_refs);
    std::string summary;
    if (smol_fn) {
        try {
            summary = ledger_detail::trim_copy(smol_fn(smol_prompt));
        } catch (...) {
            summary.clear();
        }
    }
    if (summary.empty()) {
        summary = build_deterministic_fallback_summary(older_slice, 0, pkt);
    }
    if (summary.size() > 2800) {
        summary.resize(2800);
        summary += "\n...[truncated]";
    }
    pkt.smol_summary = summary;

    std::vector<Message> fresh;
    fresh.reserve(prefix_end + 1 + kept_tail.size());
    for (size_t i = 0; i < prefix_end; ++i) {
        fresh.push_back(history[i]);
    }

    uint32_t summary_turn = max_turn;
    if (!older_slice.empty()) {
        summary_turn = older_slice.back().turn_index;
    }

    Message handoff_msg;
    handoff_msg.role         = Role::User;
    handoff_msg.turn_index   = summary_turn;
    handoff_msg.timestamp_ms = pkt.timestamp_ms;
    handoff_msg.content      = build_seamless_continuation_message(
        pkt, gt_markdown, static_cast<uint32_t>(kept_tail.size()));
    handoff_msg.token_count  = safe_count(handoff_msg.content, count_fn, 0);
    fresh.push_back(std::move(handoff_msg));

    for (auto& m : kept_tail) {
        fresh.push_back(std::move(m));
    }

    uint32_t tokens_after = count_history_tokens(fresh, count_fn) + extra_frozen;
    const uint32_t hard_lim = (cfg.ctx_hard_limit > 4096u) ? cfg.ctx_hard_limit : 65536u;
    // If oversized tool outputs inside kept_tail still leave us near the hard ceiling,
    // externalize them to artifacts so seamless compaction ALWAYS reclaims safe headroom.
    if (tokens_after + 6144u >= hard_lim || tokens_after > (hard_lim * 65u) / 100u) {
        HarnessConfig tight_cfg = cfg;
        tight_cfg.workspace_dir          = workspace_dir_;
        tight_cfg.harness_dir            = harness_dir_;
        tight_cfg.prune_threshold_tokens = std::min<uint32_t>(
            (cfg.prune_threshold_tokens > 0 ? cfg.prune_threshold_tokens : 1500u), 600u);
        (void)prune_intra_turn_tool_outputs(fresh, /*keep_recent_messages=*/0, tight_cfg, count_fn);
        tokens_after = count_history_tokens(fresh, count_fn) + extra_frozen;
    }

    const uint32_t kept_count_u32 = static_cast<uint32_t>(fresh.size() - prefix_end - 1);
    history = std::move(fresh);
    pkt.new_ctx_tokens = tokens_after;

    std::filesystem::path handoff_file =
        resolve_harness_path() / "handoffs" / ("h-" + std::to_string(pkt.seq) + ".json");
    pkt.file_path = handoff_file.string();

    Json pkt_json = ledger_detail::handoff_to_json(pkt);
    {
        const std::filesystem::path ws(workspace_dir_.empty() ? "." : workspace_dir_);
        const std::filesystem::path hd(harness_dir_.empty() ? ".harness" : harness_dir_);
        const std::string fname = "h-" + std::to_string(pkt.seq) + ".json";
        if (hd.is_absolute()) {
#ifdef _WIN32
            std::error_code hec;
            auto hst = std::filesystem::symlink_status(hd, hec);
            bool hd_ok = (!hec && std::filesystem::exists(hst))
                             ? (!std::filesystem::is_symlink(hst) && std::filesystem::is_directory(hst))
                             : std::filesystem::create_directories(hd, hec);
            if (hd_ok) {
                (void)write_private_under_base(hd, "handoffs", fname, pkt_json.dump() + "\n");
            }
#else
            struct stat st{};
            if (::lstat(hd.c_str(), &st) == 0 ? (!S_ISLNK(st.st_mode) && S_ISDIR(st.st_mode))
                                              : (::mkdir(hd.c_str(), 0700) == 0)) {
                (void)write_private_under_base(hd, "handoffs", fname, pkt_json.dump() + "\n");
            }
#endif
        } else {
            (void)write_private_under_base(ws, hd / "handoffs", fname, pkt_json.dump() + "\n");
        }
    }
    (void)write_clear_pickup_markdown(pkt, workspace_dir_);
    ledger.record_handoff(pkt);

    if (pkt_out) {
        *pkt_out = pkt;
    }

    SeamlessCompactionNote note;
    note.tokens_before          = tokens_before;
    note.tokens_after           = tokens_after;
    note.savings_pct            = (tokens_before > 0 && tokens_before > tokens_after)
        ? (100.0f * static_cast<float>(tokens_before - tokens_after) /
           static_cast<float>(tokens_before))
        : 0.0f;
    note.recent_turns_kept      = kept_count_u32;
    note.decisions_preserved    = static_cast<uint32_t>(pkt.decisions.size());
    note.edited_files_preserved = static_cast<uint32_t>(pkt.edited_files.size());
    note.banner_text            = build_seamless_banner(note);
    return note;
}

std::string ThreeTierCompactor::write_clear_pickup_markdown(
    const HandoffPacket& pkt,
    const std::string& workspace_dir,
    const ClearPickupMetadata& meta) {
    namespace fs = std::filesystem;
    const fs::path ws(workspace_dir.empty() ? "." : workspace_dir);
    const fs::path handoffs_rel = fs::path(".mako") / "handoffs";
    const fs::path handoffs_dir = ws / handoffs_rel;

    if (!ensure_private_dir_chain(ws, handoffs_rel)) {
        return {};
    }
    std::error_code ec;

    std::string slug_src = meta.slug;
    if (slug_src.empty()) {
        for (const auto& s : pkt.plan_steps) {
            if (s.status == StepStatus::InProgress || s.status == StepStatus::Pending) {
                slug_src = s.title;
                break;
            }
        }
    }
    if (slug_src.empty() && !pkt.git.branch.empty()) {
        slug_src = pkt.git.branch;
    }
    if (slug_src.empty()) {
        slug_src = "handoff-" + std::to_string(pkt.seq);
    }
    const std::string slug = sanitize_slug(slug_src);
    const std::string ts_file  = format_utc_stamp_file(pkt.timestamp_ms);
    const std::string ts_human = format_utc_stamp_human(pkt.timestamp_ms);

    // Append-only guarantee: NEVER overwrite any previous handoff file.
    fs::path target = handoffs_dir / (ts_file + "-" + slug + ".md");
    if (fs::exists(target, ec)) {
        for (uint32_t suffix = 2; suffix < 10000; ++suffix) {
            fs::path cand = handoffs_dir / (ts_file + "-" + slug + "-" + std::to_string(suffix) + ".md");
            if (!fs::exists(cand, ec)) {
                target = std::move(cand);
                break;
            }
        }
    }

    fs::path abs_ws = fs::weakly_canonical(fs::absolute(ws, ec), ec);
    std::string project_name = abs_ws.filename().string();
    if (project_name.empty()) project_name = ws.string();

    const std::string branch = pkt.git.is_git_repo && !pkt.git.branch.empty() ? pkt.git.branch : "non-git";
    const std::string head   = pkt.git.is_git_repo && !pkt.git.head_sha.empty() ? pkt.git.head_sha : "none";
    const std::string dirty  = format_dirty_signature(pkt.git);

    std::ostringstream md;
    md << "# Handoff — " << project_name << "\n\n"
       << "- **Quando:** " << ts_human << "\n"
       << "- **Projeto:** " << project_name << " (`" << ws.string() << "`)\n"
       << "- **Branch @ SHA:** `" << branch << "` @ `" << head << "`\n"
       << "- **Dirty:** `" << dirty << "`\n"
       << "- **Contexto:** `" << pkt.prev_ctx_tokens << " -> " << pkt.new_ctx_tokens
       << " tok` (handoff `#" << pkt.seq << "`)\n\n";

    // Objetivo
    md << "## Objetivo\n";
    if (!meta.objective.empty()) {
        md << meta.objective << "\n\n";
    } else if (!pkt.plan_steps.empty()) {
        md << pkt.plan_steps.front().title << "\n\n";
    } else if (!pkt.smol_summary.empty()) {
        md << sanitize_single_line(pkt.smol_summary).substr(0, 220) << "\n\n";
    } else {
        md << "Continuar sessao ativa com Ground Truth verificado.\n\n";
    }

    // Estado atual (verificado)
    md << "## Estado atual (verificado)\n";
    md << "- Git: `" << branch << "` @ `" << head << "` (" << dirty << ")\n";
    if (!pkt.plan_steps.empty()) {
        for (const auto& s : pkt.plan_steps) {
            md << "- [" << step_status_str(s.status) << "] " << s.title << "\n";
        }
    }
    if (!pkt.recent_tests.empty()) {
        md << "- Testes recentes:\n";
        const size_t start = pkt.recent_tests.size() > 5 ? (pkt.recent_tests.size() - 5) : 0;
        for (size_t i = start; i < pkt.recent_tests.size(); ++i) {
            const auto& t = pkt.recent_tests[i];
            md << "  - `" << sanitize_single_line(t.command) << "` -> exit=" << t.exit_code;
            if (!t.summary.empty()) {
                md << " (" << sanitize_single_line(t.summary).substr(0, 100) << ")";
            }
            md << "\n";
        }
    }
    md << "\n";

    // Decisões
    md << "## Decisões\n";
    if (pkt.decisions.empty()) {
        md << "- Nenhuma decisão adicional registrada.\n";
    } else {
        for (const auto& d : pkt.decisions) {
            md << "- " << d << "\n";
        }
    }
    md << "\n";

    // Arquivos-chave
    md << "## Arquivos-chave\n";
    if (pkt.edited_files.empty()) {
        auto mod = filter_user_git_files(pkt.git.modified_files);
        if (mod.empty()) {
            md << "- Nenhum arquivo editado registrado.\n";
        } else {
            for (const auto& f : mod) md << "- `" << f << "` (modified in git)\n";
        }
    } else {
        for (const auto& ef : pkt.edited_files) {
            md << "- `" << ef.path << "`";
            if (ef.start_line > 0) {
                md << " (L" << ef.start_line;
                if (ef.end_line >= ef.start_line) md << "-" << ef.end_line;
                md << ")";
            }
            if (!ef.reason.empty()) md << ": " << sanitize_single_line(ef.reason);
            md << "\n";
        }
    }
    if (!pkt.artifact_refs.empty()) {
        md << "- Artifacts: ";
        for (size_t i = 0; i < pkt.artifact_refs.size(); ++i) {
            if (i) md << ", ";
            md << "`" << pkt.artifact_refs[i] << "`";
        }
        md << "\n";
    }
    md << "\n";

    // Próximo passo
    md << "## Próximo passo\n";
    bool wrote_next = false;
    for (const auto& s : pkt.plan_steps) {
        if (s.status == StepStatus::InProgress || s.status == StepStatus::Pending ||
            s.status == StepStatus::Failed) {
            md << "- [" << step_status_str(s.status) << "] " << s.title << "\n";
            wrote_next = true;
        }
    }
    if (!pkt.smol_summary.empty()) {
        md << pkt.smol_summary << "\n";
        wrote_next = true;
    }
    if (!wrote_next) {
        md << "- Verificar status do repositório e continuar a tarefa ativa.\n";
    }
    md << "\n";

    // Comandos úteis
    md << "## Comandos úteis\n";
    bool wrote_cmd = false;
    for (const auto& c : meta.useful_commands) {
        md << "- `" << c << "`\n";
        wrote_cmd = true;
    }
    if (!wrote_cmd && !pkt.recent_tests.empty()) {
        std::set<std::string> seen;
        for (const auto& t : pkt.recent_tests) {
            if (!t.command.empty() && seen.insert(t.command).second) {
                md << "- `" << sanitize_single_line(t.command) << "`\n";
                wrote_cmd = true;
            }
        }
    }
    if (!wrote_cmd) {
        md << "- `git status --short`\n";
    }
    md << "\n";

    // Não fazer
    md << "## Não fazer\n";
    bool wrote_dont = false;
    for (const auto& d : meta.do_not_do) {
        md << "- " << d << "\n";
        wrote_dont = true;
    }
    for (const auto& t : pkt.recent_tests) {
        if (t.exit_code != 0) {
            md << "- Não ignorar falha recente em `" << sanitize_single_line(t.command)
               << "` (exit=" << t.exit_code << ").\n";
            wrote_dont = true;
        }
    }
    if (!wrote_dont) {
        md << "- Não mutar prefixo congelado (Zona 1) nem sobrescrever handoffs anteriores.\n";
    }

    if (!write_private_under_base(ws, handoffs_rel, target.filename().string(), md.str())) {
        return {};
    }
    return target.string();
}

PickupResult ThreeTierCompactor::auto_pickup_latest(
    const std::string& workspace_dir,
    const GroundTruthLedger& ledger,
    const TokenCountFn& count_tokens) {
    namespace fs = std::filesystem;
    PickupResult res;

    const fs::path ws(workspace_dir.empty() ? "." : workspace_dir);
    const fs::path handoffs_rel = fs::path(".mako") / "handoffs";
    const fs::path handoffs_dir = ws / handoffs_rel;
    std::error_code ec;
    // H5 + Codex H2: Reject symlinked .mako or .mako/handoffs directories!
    if (!verify_chain_no_symlinks(ws, handoffs_rel)) {
        return res;
    }
    if (!fs::exists(handoffs_dir, ec) || !fs::is_directory(handoffs_dir, ec)) {
        return res;
    }
    if (!is_canonical_within(ws, handoffs_dir)) {
        return res;
    }

    std::vector<fs::path> candidates;
    for (const auto& entry : fs::directory_iterator(handoffs_dir, ec)) {
        if (ec) break;
        if (entry.is_symlink(ec) || ec) {
            ec.clear();
            continue;
        }
        if (!entry.is_regular_file(ec) || ec) {
            ec.clear();
            continue;
        }
        if (entry.path().extension() == ".md") {
            candidates.push_back(entry.path());
        }
    }
    if (candidates.empty()) return res;

    // Sort lexicographically by filename (YYYYMMDD-HHMMSS-<slug>[-N].md) so newest is last.
    // Handle numeric collision suffix (-2 vs -10) cleanly for identical timestamp+slug stems.
    auto parse_stem_and_suffix = [](const fs::path& p) -> std::pair<std::string, uint32_t> {
        std::string stem = p.stem().string();
        size_t dash = stem.rfind('-');
        if (dash != std::string::npos && dash + 1 < stem.size()) {
            bool all_digits = true;
            for (size_t i = dash + 1; i < stem.size(); ++i) {
                if (!std::isdigit(static_cast<unsigned char>(stem[i]))) {
                    all_digits = false;
                    break;
                }
            }
            if (all_digits && stem.size() - dash - 1 <= 5) {
                // Only treat as collision suffix if stem prefix already has YYYYMMDD-HHMMSS-
                if (dash >= 16) {
                    return {stem.substr(0, dash), static_cast<uint32_t>(std::stoul(stem.substr(dash + 1)))};
                }
            }
        }
        return {stem, 1u};
    };

    std::sort(candidates.begin(), candidates.end(), [&](const fs::path& a, const fs::path& b) {
        auto ka = parse_stem_and_suffix(a);
        auto kb = parse_stem_and_suffix(b);
        if (ka.first != kb.first) return ka.first < kb.first;
        return ka.second < kb.second;
    });

    const fs::path latest = candidates.back();
    std::string raw_md;
    if (!read_regular_file_nofollow(ws, handoffs_rel / latest.filename(), raw_md)) {
        return res;
    }

    res.found        = true;
    res.handoff_file = latest.string();

    // Parse recorded Branch @ SHA and Dirty signature from markdown header.
    std::string recorded_dirty;
    {
        std::istringstream iss(raw_md);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.find("**Branch @ SHA:**") != std::string::npos) {
                size_t next_pos = 0;
                res.recorded_branch = extract_backtick_token(line, 0, &next_pos);
                if (next_pos > 0) {
                    res.recorded_head_sha = extract_backtick_token(line, next_pos);
                }
            } else if (line.find("**Dirty:**") != std::string::npos) {
                recorded_dirty = extract_backtick_token(line, 0);
            }
        }
    }

    // Probe live git state for workspace_dir.
    GitState live_git = (ledger.is_open() && ledger.workspace_dir() == workspace_dir)
                            ? ledger.capture_git_state()
                            : GroundTruthLedger::probe_git_state(workspace_dir);
    res.current_branch   = live_git.is_git_repo && !live_git.branch.empty() ? live_git.branch : "non-git";
    res.current_head_sha = live_git.is_git_repo && !live_git.head_sha.empty() ? live_git.head_sha : "none";
    const std::string live_dirty = format_dirty_signature(live_git);

    res.branch_matches = (res.recorded_branch.empty() || res.recorded_branch == res.current_branch);
    res.head_matches   = (res.recorded_head_sha.empty() || shas_match(res.recorded_head_sha, res.current_head_sha));
    res.dirty_matches  = (recorded_dirty.empty() || recorded_dirty == live_dirty);

    std::vector<std::string> drifts;
    if (!res.branch_matches) {
        drifts.push_back("branch changed (" + res.recorded_branch + " -> " + res.current_branch + ")");
    }
    if (!res.head_matches) {
        if (live_git.is_git_repo && is_valid_git_sha_token(res.recorded_head_sha)) {
            const std::string qws = ledger_detail::shell_quote(ws.string());
            auto rev = ledger_detail::run_cmd(
                "git -C " + qws + " rev-list --left-right --count " +
                res.recorded_head_sha + "...HEAD 2>/dev/null");
            int behind = 0, ahead = 0;
            if (rev.exit_code == 0 && std::sscanf(rev.output.c_str(), "%d %d", &behind, &ahead) == 2) {
                res.commits_behind = behind;
                res.commits_ahead  = ahead;
                if (ahead > 0 && behind == 0) {
                    drifts.push_back("HEAD moved " + std::to_string(ahead) +
                                     (ahead == 1 ? " commit ahead" : " commits ahead"));
                } else if (behind > 0 && ahead == 0) {
                    drifts.push_back("HEAD moved " + std::to_string(behind) +
                                     (behind == 1 ? " commit behind" : " commits behind"));
                } else if (ahead > 0 && behind > 0) {
                    drifts.push_back("HEAD diverged (" + std::to_string(ahead) + " ahead, " +
                                     std::to_string(behind) + " behind)");
                } else {
                    drifts.push_back("HEAD changed (" + res.recorded_head_sha + " -> " + res.current_head_sha + ")");
                }
            } else {
                drifts.push_back("HEAD changed (" + res.recorded_head_sha + " -> " + res.current_head_sha + ")");
            }
        } else {
            drifts.push_back("HEAD changed (" + res.recorded_head_sha + " -> " + res.current_head_sha + ")");
        }
    }
    if (!res.dirty_matches) {
        drifts.push_back("working tree dirty state changed (" + live_dirty + ")");
    }

    if (drifts.empty()) {
        res.drift_summary = "clean match";
    } else {
        for (size_t i = 0; i < drifts.size(); ++i) {
            if (i) res.drift_summary += "; ";
            res.drift_summary += drifts[i];
        }
    }

    // Build compact pickup message strictly < 2500 tokens (Zone 1 frozen prefix untouched!).
    std::ostringstream header;
    header << "[AUTO-PICKUP | file=" << latest.filename().string()
           << " | drift=" << res.drift_summary << "]\n"
           << "Live Git verified: `" << res.current_branch << "` @ `" << res.current_head_sha
           << "` (" << live_dirty << ").\n\n";

    std::string body = raw_md;
    constexpr uint32_t kMaxPickupTokens = 2400;
    std::string full = header.str() + body;
    uint32_t toks = safe_count(full, count_tokens, 0);
    if (toks > kMaxPickupTokens) {
        // Trim body proportionally until comfortably under 2500 tokens.
        const size_t header_bytes = header.str().size();
        const size_t max_body_bytes = std::max<size_t>(512, (kMaxPickupTokens * 3) - std::min<size_t>(header_bytes, kMaxPickupTokens * 2));
        if (body.size() > max_body_bytes) {
            body.resize(max_body_bytes);
            body += "\n...[handoff truncated to preserve <2.5K pickup budget]\n";
        }
        full = header.str() + body;
        toks = safe_count(full, count_tokens, 0);
        while (toks > kMaxPickupTokens && body.size() > 256) {
            body.resize((body.size() * 3) / 4);
            full = header.str() + body + "\n...[truncated]\n";
            toks = safe_count(full, count_tokens, 0);
        }
    }

    res.pickup_message = std::move(full);
    res.est_tokens     = toks;
    return res;
}

std::filesystem::path ThreeTierCompactor::resolve_harness_path() const {
    std::filesystem::path ws(workspace_dir_.empty() ? "." : workspace_dir_);
    std::filesystem::path hd(harness_dir_.empty() ? ".harness" : harness_dir_);
    return hd.is_absolute() ? hd : (ws / hd);
}

} // namespace wh
