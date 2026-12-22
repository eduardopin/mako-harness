#include "tui/widgets.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

namespace wh::tui {

void WorkbenchState::sync_from_layout() {
    show_left_sidebar  = layout.show_left_sidebar;
    show_right_cockpit = (layout.cockpit_dock == CockpitDock::Right);
    show_bottom_drawer = layout.show_terminal;
    left_width         = layout.left_width;
    right_width        = layout.right_width;
    bottom_height      = layout.bottom_height;
}

// ---------------------------------------------------------------------------
// P1 Multiline Composer State, Cursor Geometry & Persistent History (0600)
// ---------------------------------------------------------------------------

void ComposerState::push_history(const std::string& entry) {
    if (entry.empty()) return;
    if (!history.empty() && history.back() == entry) {
        return; // deduplicate consecutive duplicates
    }
    history.push_back(entry);
    if (history.size() > kMaxHistory) {
        history.erase(history.begin(),
                      history.begin() + static_cast<std::ptrdiff_t>(history.size() - kMaxHistory));
    }
}

std::string ComposerState::escape_history_entry(const std::string& raw) {
    std::string out;
    out.reserve(raw.size() + 8);
    for (char c : raw) {
        if (c == '\\')      { out += "\\\\"; }
        else if (c == '\n') { out += "\\n";  }
        else if (c == '\r') { out += "\\r";  }
        else                { out.push_back(c); }
    }
    return out;
}

std::string ComposerState::unescape_history_entry(const std::string& escaped) {
    std::string out;
    out.reserve(escaped.size());
    for (size_t i = 0; i < escaped.size(); ++i) {
        if (escaped[i] == '\\' && i + 1 < escaped.size()) {
            char next = escaped[i + 1];
            if (next == 'n')       { out.push_back('\n'); ++i; continue; }
            else if (next == 'r')  { out.push_back('\r'); ++i; continue; }
            else if (next == '\\') { out.push_back('\\'); ++i; continue; }
        }
        out.push_back(escaped[i]);
    }
    return out;
}

bool ComposerState::load_history_file(const std::string& path) {
    if (path.empty()) return false;
    constexpr size_t kMaxHistoryFileBytes = 2u * 1024u * 1024u;
    std::string raw;
#ifdef _WIN32
    namespace fs = std::filesystem;
    std::error_code ec;
    auto st = fs::symlink_status(fs::path(path), ec);
    if (ec || fs::is_symlink(st) || !fs::is_regular_file(st)) return false;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    char buf[4096];
    while (ifs && raw.size() < kMaxHistoryFileBytes) {
        size_t chunk = std::min(sizeof(buf), kMaxHistoryFileBytes - raw.size());
        ifs.read(buf, static_cast<std::streamsize>(chunk));
        std::streamsize n = ifs.gcount();
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
    }
#else
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
        return false;
    }
    int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;

    struct stat fst{};
    if (::fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode)) {
        ::close(fd);
        return false;
    }

    char buf[4096];
    for (;;) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (n == 0) break;
        size_t take = std::min(static_cast<size_t>(n), kMaxHistoryFileBytes - raw.size());
        raw.append(buf, take);
        if (raw.size() >= kMaxHistoryFileBytes) break;
    }
    ::close(fd);
#endif

    history.clear();
    history_idx = -1;
    draft_stash.clear();

    size_t pos = 0;
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        size_t end = (nl == std::string::npos) ? raw.size() : nl;
        if (end > pos && raw[end - 1] == '\r') --end;
        if (end > pos) {
            std::string line = raw.substr(pos, end - pos);
            push_history(unescape_history_entry(line));
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return true;
}

bool ComposerState::save_history_file(const std::string& path) const {
    if (path.empty()) return false;
    static std::atomic<uint64_t> tmp_seq{0};

    namespace fs = std::filesystem;
    const fs::path full(path);
    const fs::path parent = full.has_parent_path() ? full.parent_path() : fs::path(".");

    std::string payload;
    const size_t start = (history.size() > kMaxHistory) ? (history.size() - kMaxHistory) : 0u;
    for (size_t i = start; i < history.size(); ++i) {
        if (history[i].empty()) continue;
        payload += escape_history_entry(history[i]);
        payload.push_back('\n');
    }

#ifdef _WIN32
    std::error_code ec;
    auto st = fs::symlink_status(full, ec);
    if (!ec && fs::exists(st) && (fs::is_symlink(st) || !fs::is_regular_file(st))) return false;
    ec.clear();
    fs::create_directories(parent, ec);
    if (ec) return false;
    const std::string tmp_name = "." + full.filename().string() + ".mako.tmp." +
                                 std::to_string(static_cast<uint64_t>(::_getpid())) + "." +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    const fs::path tmp_path = parent / tmp_name;
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            fs::remove(tmp_path, ec);
            return false;
        }
    }
    ec.clear();
    fs::rename(tmp_path, full, ec);
    if (ec) {
        std::error_code rm_ec;
        fs::remove(full, rm_ec);
        ec.clear();
        fs::rename(tmp_path, full, ec);
        if (ec) {
            fs::remove(tmp_path, rm_ec);
            return false;
        }
    }
    return true;
#else
    // Refuse symlink on target path or its immediate parent directory
    struct stat st{};
    if (::lstat(full.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) return false;
    }
    struct stat pst{};
    if (::lstat(parent.c_str(), &pst) == 0) {
        if (S_ISLNK(pst.st_mode) || !S_ISDIR(pst.st_mode)) return false;
    } else {
        std::error_code ec;
        fs::create_directories(parent, ec);
        if (ec) return false;
        (void)::chmod(parent.c_str(), 0700);
        if (::lstat(parent.c_str(), &pst) != 0 || S_ISLNK(pst.st_mode) || !S_ISDIR(pst.st_mode)) {
            return false;
        }
    }

    const std::string tmp_name = "." + full.filename().string() + ".mako.tmp." +
                                 std::to_string(static_cast<uint64_t>(::getpid())) + "." +
                                 std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    const fs::path tmp_path = parent / tmp_name;

    int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    (void)::fchmod(fd, 0600);

    size_t written = 0;
    while (written < payload.size()) {
        ssize_t n = ::write(fd, payload.data() + written, payload.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            ::unlink(tmp_path.c_str());
            return false;
        }
        written += static_cast<size_t>(n);
    }
    if (::fsync(fd) != 0) {
        ::close(fd);
        ::unlink(tmp_path.c_str());
        return false;
    }
    if (::close(fd) != 0) {
        ::unlink(tmp_path.c_str());
        return false;
    }
    // Re-check target was not swapped to a symlink right before rename
    if (::lstat(full.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
        ::unlink(tmp_path.c_str());
        return false;
    }
    if (::rename(tmp_path.c_str(), full.c_str()) != 0) {
        ::unlink(tmp_path.c_str());
        return false;
    }
    return true;
#endif
}

int count_composer_lines(const std::string& text) {
    int lines = 1;
    for (char c : text) {
        if (c == '\n') ++lines;
    }
    return lines;
}

int compute_composer_visible_lines(const std::string& text, int max_lines) {
    int cap = std::max(1, max_lines);
    return std::clamp(count_composer_lines(text), 1, cap);
}

ComposerCursorPos compute_composer_cursor_pos(const std::string& text, size_t cursor) {
    ComposerCursorPos out;
    const size_t n = text.size();
    const size_t cur = std::min(cursor, n);

    int total = 1;
    int cur_line = 0;
    size_t ls = 0;
    size_t le = n;
    bool found_end = false;

    for (size_t i = 0; i < n; ++i) {
        if (text[i] == '\n') {
            if (i < cur) {
                ++cur_line;
                ls = i + 1;
            } else if (!found_end) {
                le = i;
                found_end = true;
            }
            ++total;
        }
    }

    int cols = 0;
    size_t p = ls;
    while (p < cur) {
        uint32_t cp = 0;
        size_t adv = utf8_next_codepoint(text, p, cp);
        if (adv == 0) break;
        cols += std::max(0, utf8_codepoint_width(cp));
        p += adv;
    }

    out.line        = cur_line;
    out.col_bytes   = static_cast<int>(cur - ls);
    out.col_cols    = cols;
    out.line_start  = ls;
    out.line_end    = le;
    out.total_lines = total;
    return out;
}

size_t utf8_prev_char_pos(const std::string& text, size_t pos) {
    pos = std::min(pos, text.size());
    if (pos == 0) return 0;
    --pos;
    while (pos > 0 && (static_cast<unsigned char>(text[pos]) & 0xC0u) == 0x80u) {
        --pos;
    }
    return pos;
}

size_t utf8_next_char_pos(const std::string& text, size_t pos) {
    const size_t n = text.size();
    if (pos >= n) return n;
    uint32_t cp = 0;
    size_t adv = utf8_next_codepoint(text, pos, cp);
    return std::min(n, pos + std::max<size_t>(1u, adv));
}

std::string format_tokens_compact(uint64_t tok) {
    char buf[32];
    if (tok >= 1000000ULL) {
        std::snprintf(buf, sizeof(buf), "%.2fM", static_cast<double>(tok) / 1000000.0);
    } else if (tok >= 1000ULL) {
        std::snprintf(buf, sizeof(buf), "%.1fK", static_cast<double>(tok) / 1000.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(tok));
    }
    return buf;
}

std::string format_tokens_tight(uint64_t tok) {
    char buf[32];
    if (tok >= 1000000ULL) {
        std::snprintf(buf, sizeof(buf), "%.1fM", static_cast<double>(tok) / 1000000.0);
    } else if (tok >= 10000ULL) {
        std::snprintf(buf, sizeof(buf), "%lluK", static_cast<unsigned long long>((tok + 500ULL) / 1000ULL));
    } else if (tok >= 1000ULL) {
        std::snprintf(buf, sizeof(buf), "%.1fK", static_cast<double>(tok) / 1000.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(tok));
    }
    return buf;
}

std::string format_mode_pill(int mode, int max_w) {
    const char* ml = execution_mode_label(mode);
    std::string rich = (mode == 2)
                           ? "[MODE: FULL AUTO · Shift+Tab]"
                           : (std::string("[MODE: ") + ml + " · Shift+Tab->AUTO]");
    if (max_w >= utf8_display_width(rich)) return rich;
    std::string full = std::string("[MODE: ") + ml + " · Shift+Tab]";
    if (max_w >= utf8_display_width(full)) return full;
    std::string med = std::string("[MODE: ") + ml + "]";
    if (max_w >= utf8_display_width(med)) return med;
    std::string compact = std::string("[") + ml + "]";
    if (max_w >= utf8_display_width(compact)) return compact;
    return {};
}

std::string shorten_workspace_dir(const std::string& dir) {
    if (dir.empty() || dir == ".") return dir;
    const char* home_env = std::getenv("HOME");
    if (home_env && home_env[0] != '\0') {
        std::string home(home_env);
        while (home.size() > 1 && home.back() == '/') home.pop_back();
        if (dir == home) return "~";
        if (dir.size() > home.size() && dir.compare(0, home.size(), home) == 0 && dir[home.size()] == '/') {
            return "~" + dir.substr(home.size());
        }
    }
    return dir;
}

std::string render_progress_bar(float pct, int bar_width) {
    if (bar_width <= 0) return {};
    float clamped = std::clamp(pct, 0.0f, 100.0f);
    int filled = static_cast<int>(std::lround((clamped / 100.0f) * static_cast<float>(bar_width)));
    filled = std::clamp(filled, 0, bar_width);
    std::string out;
    out.reserve(static_cast<size_t>(bar_width) * 3);
    for (int i = 0; i < filled; ++i) out += "█";
    for (int i = filled; i < bar_width; ++i) out += "░";
    return out;
}

Rgb zone_color(Zone z, const Theme& t) {
    switch (z) {
        case Zone::Green:  return t.green;
        case Zone::Yellow: return t.yellow;
        case Zone::Orange: return t.orange;
        case Zone::Red:    return t.red;
    }
    return t.green;
}

Rgb verdict_color(CockpitVerdict v, const Theme& t) {
    switch (v) {
        case CockpitVerdict::Ok:        return t.green;
        case CockpitVerdict::Compactar: return t.yellow;
        case CockpitVerdict::Handoff:   return t.orange;
        case CockpitVerdict::Loop:      return t.red;
    }
    return t.green;
}

std::string format_verdict_badge(const CockpitSnapshot& c) {
    if (c.verdict == CockpitVerdict::Loop) {
        uint32_t reps = std::max(c.loop_repeated_max, c.loop_max_streak);
        if (reps < 2) reps = 3;
        return "LOOP! (" + std::to_string(reps) + "x)";
    }
    if (c.verdict == CockpitVerdict::Compactar) return "COMPACT";
    return verdict_name(c.verdict);
}

std::string format_machine_health(const MachineHealth& m, Rgb& psi_fg, const Theme& t) {
    if (!m.available || m.mem_total_bytes == 0) {
        psi_fg = t.fg_dim;
        return "RAM --/--G | PSI -- OK";
    }
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    uint64_t used_bytes = (m.mem_total_bytes > m.mem_avail_bytes)
                              ? (m.mem_total_bytes - m.mem_avail_bytes)
                              : 0;
    int used_g  = static_cast<int>(std::lround(static_cast<double>(used_bytes) / kGiB));
    int total_g = std::max(1, static_cast<int>(std::lround(static_cast<double>(m.mem_total_bytes) / kGiB)));
    const char* p_lbl = "OK";
    psi_fg = t.green;
    if (m.pressure_level >= 2) {
        p_lbl = "STALL";
        psi_fg = t.red;
    } else if (m.pressure_level == 1) {
        p_lbl = "WARN";
        psi_fg = t.yellow;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "RAM %d/%dG | PSI %.1f%% %s",
                  used_g, total_g, m.psi_mem_some10, p_lbl);
    return buf;
}

std::vector<std::string> wrap_text(const std::string& text, int max_w) {
    std::vector<std::string> lines;
    if (max_w <= 0) return lines;
    std::istringstream iss(text);
    std::string raw_line;
    while (std::getline(iss, raw_line)) {
        if (!raw_line.empty() && raw_line.back() == '\r') raw_line.pop_back();
        if (raw_line.empty()) {
            lines.emplace_back("");
            continue;
        }
        size_t pos = 0;
        while (pos < raw_line.size()) {
            int cols = 0;
            size_t end = pos;
            size_t last_space = std::string::npos;
            while (end < raw_line.size()) {
                uint32_t cp = 0;
                size_t adv = utf8_next_codepoint(raw_line, end, cp);
                if (adv == 0) break;
                int cw = utf8_codepoint_width(cp);
                if (cols + cw > max_w) break;
                if (cp == ' ') last_space = end;
                cols += cw;
                end += adv;
            }
            if (end == pos) {
                uint32_t cp = 0;
                size_t adv = utf8_next_codepoint(raw_line, pos, cp);
                end = pos + std::max<size_t>(1, adv);
            } else if (end < raw_line.size() && last_space != std::string::npos && last_space > pos) {
                end = last_space;
            }
            lines.push_back(raw_line.substr(pos, end - pos));
            pos = end;
            while (pos < raw_line.size() && raw_line[pos] == ' ') ++pos;
        }
    }
    if (lines.empty()) lines.emplace_back("");
    return lines;
}

void quick_pane_button_labels(int bar_w, std::string out[5], int& gap) {
    out[2].clear();
    out[3].clear();
    if (bar_w >= 24) {
        out[0] = "+Term"; out[1] = "+Agent"; out[4] = "+Model";
        gap = 1;
    } else if (bar_w >= 18) {
        out[0] = "+Term"; out[1] = "+Pane"; out[4] = "+Mod";
        gap = 1;
    } else {
        out[0] = "+T"; out[1] = "+P"; out[4] = "+M";
        gap = (bar_w >= 10) ? 1 : 0;
    }
}

void welcome_button_labels(int inner_w, std::string row1[4], int& gap1,
                                  std::string row2[3], int& gap2) {
    row1[3].clear();
    if (inner_w >= 40) {
        row1[0] = "[+ Terminal]"; row1[1] = "[+ New Pane]"; row1[2] = "[+ Model]";
        gap1 = 2;
    } else if (inner_w >= 28) {
        row1[0] = "[+Term]"; row1[1] = "[+New]"; row1[2] = "[+Model]";
        gap1 = 1;
    } else {
        row1[0] = "+T"; row1[1] = "+N"; row1[2] = "+M";
        gap1 = 1;
    }

    if (inner_w >= 43) {
        row2[0] = "[+ Open Project]"; row2[1] = "[⚙ Accounts]"; row2[2] = "[📋 AgenFK]";
        gap2 = 2;
    } else if (inner_w >= 41) {
        row2[0] = "[+ Open Project]"; row2[1] = "[⚙ Accounts]"; row2[2] = "[📋 AgenFK]";
        gap2 = 1;
    } else if (inner_w >= 32) {
        row2[0] = "[+ Project]"; row2[1] = "[⚙ Accounts]"; row2[2] = "[📋 FK]";
        gap2 = 1;
    } else {
        row2[0] = "+Proj"; row2[1] = "⚙Acc"; row2[2] = "📋FK";
        gap2 = 1;
    }
}

std::string format_ctx_short(uint32_t ctx) {
    if (ctx == 0) return {};
    char buf[24];
    if (ctx >= 1000000u) {
        if (ctx % 1000000u == 0) std::snprintf(buf, sizeof(buf), "%uM", ctx / 1000000u);
        else std::snprintf(buf, sizeof(buf), "%.1fM", static_cast<double>(ctx) / 1000000.0);
    } else if (ctx >= 1000u) {
        std::snprintf(buf, sizeof(buf), "%uK", ctx / 1000u);
    } else {
        std::snprintf(buf, sizeof(buf), "%u", ctx);
    }
    return buf;
}

WorkbenchLayout compute_layout(int w, int h, const WorkbenchState& st) {
    WorkbenchLayout L;
    w = std::max(1, w);
    h = std::max(1, h);
    L.effective_compact = is_effective_compact(w, st.layout);
    L.mobile_mode       = !st.layout.compact_mode && is_mobile_viewport(w, h);
    L.linear_compact    = st.layout.compact_mode || (L.effective_compact && !L.mobile_mode);

    L.header    = {0, 0, w, 1};
    L.statusbar = {0, std::max(0, h - 1), w, h >= 2 ? 1 : 0};

    if (L.linear_compact) {
        // Pilar 3 Compact Narrow-Terminal / Herdr Mode:
        // Header is a dedicated 1-line truncated status strip with zero colliding desktop badges.
    } else if (L.mobile_mode) {
        // Compact 1-line Mobile Header right-aligned clickable badges: [⚙] [?] + optional [Profile]
        if (w >= 14) {
            int rx = (w >= 20) ? (w - 1) : w;
            int help_w = 3; // "[?]"
            rx -= help_w;
            L.header_help_rect = {rx, 0, help_w, 1};

            int setup_w = 3; // "[⚙]"
            if (rx - 1 - setup_w >= 8) {
                rx -= (1 + setup_w);
                L.header_setup_rect = {rx, 0, setup_w, 1};
            }

            if (!st.cockpit.active_profile_label.empty()) {
                char ctx_buf[24];
                std::snprintf(ctx_buf, sizeof(ctx_buf), " CTX%.0f%%", st.cockpit.ctx_pct);
                int ctx_w = utf8_display_width(ctx_buf);
                int left_start = 6; // after " mako "
                int right_lim = !L.header_setup_rect.empty() ? L.header_setup_rect.x : L.header_help_rect.x;
                int max_prof_w = right_lim - 1 - ctx_w - left_start;
                if (max_prof_w >= 6) {
                    int max_lbl = std::min(12, max_prof_w - 2);
                    std::string plbl = st.cockpit.active_profile_label;
                    if (utf8_display_width(plbl) > max_lbl) {
                        plbl = utf8_truncate(plbl, std::max(1, max_lbl - 1)) + "…";
                    }
                    std::string pbadge = "[" + plbl + "]";
                    int pw = utf8_display_width(pbadge);
                    if (left_start + pw + ctx_w < right_lim) {
                        L.header_profile_rect = {left_start, 0, pw, 1};
                    }
                }
            }
        }
    } else if (w >= 16) {
        // Desktop header clickable badges (right-aligned): [Profile: ...] [⚙ Setup] [?]
        int rx = w - 1;
        // [?] (3 cols)
        int help_w = 3;
        rx -= help_w;
        L.header_help_rect = {rx, 0, help_w, 1};

        // [⚙ Setup] (9 cols)
        int setup_w = 9;
        if (rx - 1 - setup_w >= 12) {
            rx -= (1 + setup_w);
            L.header_setup_rect = {rx, 0, setup_w, 1};
        }

        // [Profile: ...] badge (up to 23 cols)
        if (!st.cockpit.active_profile_label.empty()) {
            std::string plbl = st.cockpit.active_profile_label;
            if (utf8_display_width(plbl) > 12) plbl = utf8_truncate(plbl, 11) + "…";
            std::string pbadge = "[Profile: " + plbl + "]";
            int pw = utf8_display_width(pbadge);
            if (rx - 1 - pw >= 20) {
                rx -= (1 + pw);
                L.header_profile_rect = {rx, 0, pw, 1};
            }
        }

        // [📋 FK] clickable AgenFK badge neatly left of [Profile: ...]
        {
            int fkw = utf8_display_width("[📋 FK]");
            if (rx - 1 - fkw >= 20) {
                rx -= (1 + fkw);
                L.header_agenfk_rect = {rx, 0, fkw, 1};
            }
        }

        // [Mem] clickable Sovereign Memory badge left of [📋 FK] when header width permits
        {
            int memw = utf8_display_width("[Mem]");
            if (rx - 1 - memw >= 24) {
                rx -= (1 + memw);
                L.top_memory_badge = {rx, 0, memw, 1};
            }
        }

        // [PLAN]/[MANUAL]/[AUTO] clickable mode pill left of [Mem] when header has comfortable space
        {
            std::string mbadge = std::string("[") + execution_mode_label(st.execution_mode) + "]";
            int modew = utf8_display_width(mbadge);
            if (rx - 1 - modew >= 48) {
                rx -= (1 + modew);
                L.hdr_btn_mode = {rx, 0, modew, 1};
            }
        }

        // [MCP:N] clickable MCPs & Frontier Connectors badge left of [AUTO] when header has room (>= ~132 cols)
        {
            int mcp_total = 0;
            for (const auto& it : st.integrations) {
                if (it.kind == "mcp") ++mcp_total;
            }
            std::string mcpbadge = mcp_total > 0
                ? ("[MCP:" + std::to_string(mcp_total) + "]")
                : "[MCP]";
            int mcpw = utf8_display_width(mcpbadge);
            if (rx - 1 - mcpw >= 54) {
                rx -= (1 + mcpw);
                L.header_mcp_rect = {rx, 0, mcpw, 1};
            }
        }

        // Compute clickable header_model_rect around the model name on the left side of the header
        // (never crowds branch or right-side badges!)
        if (!st.model_label.empty()) {
            int left_end = std::max(1, rx - 1);
            int mx = 1 + utf8_display_width("mako");
            bool show_repo_ctx = !st.git_remote_label.empty() || (!st.workspace_dir.empty() && st.workspace_dir != ".");
            if (show_repo_ctx && !st.repo_name.empty()) {
                mx += utf8_display_width("  " + st.repo_name) + utf8_display_width(" [" + st.branch + "]");
            } else {
                mx += utf8_display_width("  [" + st.branch + "]");
            }
            if (!st.git_remote_label.empty() && left_end - mx > 8) {
                std::string rem = " · " + st.git_remote_label;
                int avail_r = std::max(0, left_end - mx);
                mx += std::min(utf8_display_width(rem), avail_r);
            }
            int avail_m = std::max(0, left_end - mx);
            if (avail_m >= 6) {
                int mw = std::min(avail_m, utf8_display_width(st.model_label) + 4); // "  [model]"
                L.header_model_rect = {mx + 2, 0, std::max(1, mw - 2), 1};
            }
        }
    }

    int body_y = 1;
    int body_h = std::max(0, h - 2);
    if (body_h == 0) return L;

    // Resolve effective CockpitDock (respects both layout.cockpit_dock and legacy show_right_cockpit)
    CockpitDock dock = st.layout.cockpit_dock;
    if (dock == CockpitDock::LeftBottom && st.show_right_cockpit) {
        dock = CockpitDock::Right;
    }
    L.effective_cockpit_dock = dock;

    bool want_left   = st.layout.show_left_sidebar && st.show_left_sidebar;
    bool want_bottom = st.layout.show_terminal && st.show_bottom_drawer;
    bool want_ac     = st.layout.agentcenter_open;

    int eff_left_w   = (st.layout.left_width != 34)    ? st.layout.left_width    : st.left_width;
    int eff_right_w  = (st.layout.right_width != 30)   ? st.layout.right_width   : st.right_width;
    int eff_bottom_h = (st.layout.bottom_height != 5)  ? st.layout.bottom_height : st.bottom_height;

    const int comp_vis_lines = compute_composer_visible_lines(st.input_buffer, ComposerState::kMaxVisibleLines);
    const int comp_extra_h   = comp_vis_lines - 1;

    if (L.linear_compact) {
        // Pilar 3 Compact Narrow-Terminal / Herdr Linear Layout:
        // Hide left sidebar, right/bottom cockpit, and edge rails so chat gets 100% of terminal width.
        // Keep composer compact (borderless, auto-growing up to 4 rows) so chat remains legible even at 40x16 / 40x24.
        if (body_h >= 4) {
            int att_h      = (!st.pending_attachments.empty() && body_h >= 6) ? 1 : 0;
            int max_comp_h = std::min(4, std::max(1, body_h - 3 - att_h));
            int comp_h     = std::clamp(comp_vis_lines, 1, max_comp_h);
            int need_h     = comp_h + att_h;
            L.center_top            = {0, body_y, w, body_h - need_h};
            L.center_bottom         = {0, body_y + body_h - need_h, w, need_h};
            L.bottom_is_full_drawer = false;
        } else {
            L.center_top            = {0, body_y, w, body_h};
            L.center_bottom         = {0, body_y + body_h, w, 0};
            L.bottom_is_full_drawer = false;
        }
        L.center_primary   = L.center_top;
        L.center_secondary = {};
        L.split_divider_x  = -1;
    } else if (L.mobile_mode) {
        // Mobile / Termux / Narrow SSH layout:
        // Auto-collapse left sidebar to 2-col ▸ rail, keep far-right 2-col ◂ rail,
        // and render open sidebar / AgentCenter Mini as floating overlay drawers on top of chat!
        int left_rail_w  = (w >= 12) ? 2 : 0;
        int right_rail_w = (w >= 16) ? 2 : 0;
        if (left_rail_w > 0 && !st.mobile_sidebar_open) {
            L.left_toggle_rect = {0, body_y, left_rail_w, body_h};
        }
        if (right_rail_w > 0) {
            L.right_toggle_rect = {w - right_rail_w, body_y, right_rail_w, body_h};
        }

        int cx_start = left_rail_w;
        int cw       = std::max(1, w - left_rail_w - right_rail_w);

        // Compact bottom drawer in mobile (4-6 rows baseline; auto-grows cleanly for multiline drafts)
        if (want_bottom && h >= 24 && body_h >= 12) {
            int max_mb = (comp_extra_h > 0) ? std::min(11, std::max(6, body_h - 6)) : 6;
            int bh = std::clamp(eff_bottom_h + comp_extra_h, 4, max_mb);
            if (!st.pending_attachments.empty() && bh < comp_vis_lines + 4) {
                bh = std::min(max_mb, std::max(5, comp_vis_lines + 4));
            }
            int top_h = std::max(6, body_h - bh);
            bh        = body_h - top_h;
            L.center_top            = {cx_start, body_y, cw, top_h};
            L.center_bottom         = {cx_start, body_y + top_h, cw, bh};
            L.bottom_is_full_drawer = true;
            L.bottom_divider_y      = body_y + top_h;
        } else if (body_h >= 4) {
            int att_h  = (!st.pending_attachments.empty() && body_h >= 5) ? 1 : 0;
            int comp_h = std::min(comp_vis_lines, std::max(1, body_h - 3 - att_h));
            int need_h = comp_h + att_h;
            L.center_top            = {cx_start, body_y, cw, body_h - need_h};
            L.center_bottom         = {cx_start, body_y + body_h - need_h, cw, need_h};
            L.bottom_is_full_drawer = false;
        } else {
            L.center_top            = {cx_start, body_y, cw, body_h};
            L.center_bottom         = {cx_start, body_y + body_h, cw, 0};
            L.bottom_is_full_drawer = false;
        }

        // Single primary center pane on mobile (never crush into dual split strips)
        L.center_primary   = L.center_top;
        L.center_secondary = {};
        L.split_divider_x  = -1;

        // Floating left sidebar overlay drawer when toggled open
        if (st.mobile_sidebar_open && w >= 16 && body_h >= 5) {
            int max_ov = std::min(34, std::max(1, w - 2));
            int min_ov = std::min(24, max_ov);
            int ov_w   = std::clamp(w - 4, min_ov, max_ov);
            L.left = {0, body_y, ov_w, body_h};
            L.mobile_sidebar_overlay = true;
            L.left_toggle_rect = {};
            if (ov_w >= 10) {
                L.left_collapse_btn = {L.left.x + L.left.w - 4, L.left.y, 3, 1};
                if (ov_w >= 25) {
                    L.left_new_project_btn = {L.left_collapse_btn.x - 8, L.left.y, 7, 1};
                } else if (ov_w >= 18) {
                    L.left_new_project_btn = {L.left_collapse_btn.x - 4, L.left.y, 3, 1};
                }
            }
        } else if (want_ac && w >= 16 && body_h >= 6) {
            // Floating right AgentCenter Mini overlay drawer (never crushes center chat!)
            int max_ac = std::min(36, std::max(1, w - right_rail_w - 2));
            int min_ac = std::min(24, max_ac);
            int ac_w   = std::clamp(w - 4, min_ac, max_ac);
            if (ac_w > w - right_rail_w) ac_w = std::max(12, w - right_rail_w);
            int rx = std::max(0, w - right_rail_w - ac_w);
            L.right_agentcenter          = {rx, body_y, ac_w, body_h};
            L.mobile_agentcenter_overlay = true;
            if (ac_w >= 10) {
                L.agentcenter_close_btn = {rx + ac_w - 4, body_y, 3, 1};
            }
            if (body_h >= 6 && ac_w >= 14) {
                int inner_x = rx + 1;
                int inner_w = ac_w - 2;
                int y_bot   = body_y + body_h - 2;
                L.ac_close_footer_rect = {inner_x, y_bot, inner_w, 1};
                if (body_h >= 8) {
                    int y_act = y_bot - 1;
                    int half  = std::max(1, inner_w / 2);
                    L.ac_handoff_rect = {inner_x, y_act, half, 1};
                    L.ac_refresh_rect = {inner_x + half, y_act, inner_w - half, 1};
                }
            }
        }
    } else {
        // Desktop layout (w >= 72 && h >= 20) — 100% preserved
        // Far-right 2-col clickable AgentCenter toggle rail (ALWAYS visible when w >= 24)
        int right_rail_w = (w >= 24) ? 2 : 0;
        if (right_rail_w > 0) {
            L.right_toggle_rect = {w - right_rail_w, body_y, right_rail_w, body_h};
        }

        int lw = 0;
        int left_consumed = 0;
        if (want_left && w >= 50) {
            int max_l = std::min(60, std::max(18, (w * 2) / 5));
            lw = std::clamp(eff_left_w, 18, max_l);
            left_consumed = lw;
        } else if (!want_left && w >= 20) {
            // Collapsed left sidebar: sleek 2-col vertical rail with centered ▸ button
            L.left_toggle_rect = {0, body_y, 2, body_h};
            left_consumed = 2;
        }

        int rw = 0;
        int avail_after_left_and_rail = std::max(0, w - left_consumed - right_rail_w);
        if (want_ac && avail_after_left_and_rail >= 34) {
            int max_r = std::min(56, std::max(22, avail_after_left_and_rail / 2));
            rw = std::clamp(eff_right_w, 22, max_r);
        } else if (!want_ac && dock == CockpitDock::Right && avail_after_left_and_rail >= 34) {
            int max_r = std::min(56, std::max(22, avail_after_left_and_rail / 2));
            rw = std::clamp(eff_right_w, 22, max_r);
        }

        int cw = std::max(1, w - left_consumed - rw - right_rail_w);

        if (lw > 0) {
            L.left = {0, body_y, lw, body_h};
            L.left_divider_x = lw - 1;
            if (lw >= 10) {
                L.left_collapse_btn = {L.left.x + L.left.w - 4, L.left.y, 3, 1};
                if (lw >= 25) {
                    L.left_new_project_btn = {L.left_collapse_btn.x - 8, L.left.y, 7, 1};
                } else if (lw >= 18) {
                    L.left_new_project_btn = {L.left_collapse_btn.x - 4, L.left.y, 3, 1};
                }
            }
        }
        if (rw > 0) {
            int rx = left_consumed + cw;
            if (want_ac) {
                L.right_agentcenter = {rx, body_y, rw, body_h};
                L.right_divider_x   = rx;
                if (rw >= 10) {
                    L.agentcenter_close_btn = {rx + rw - 4, body_y, 3, 1};
                }
                if (body_h >= 6 && rw >= 14) {
                    int inner_x = rx + 1;
                    int inner_w = rw - 2;
                    int y_bot   = body_y + body_h - 2;
                    L.ac_close_footer_rect = {inner_x, y_bot, inner_w, 1};
                    if (body_h >= 8) {
                        int y_act = y_bot - 1;
                        int half  = std::max(1, inner_w / 2);
                        L.ac_handoff_rect = {inner_x, y_act, half, 1};
                        L.ac_refresh_rect = {inner_x + half, y_act, inner_w - half, 1};
                    }
                }
            } else {
                L.right = {rx, body_y, rw, body_h};
                L.right_divider_x = rx;
            }
        }

        // Center vertical split: top (Chat/Diff) + bottom (Terminal / Multiline Composer / optional Bottom Cockpit strip)
        if (dock == CockpitDock::Bottom && body_h >= 7) {
            int want_bh = (want_bottom ? std::max(eff_bottom_h, 8) : 6) + comp_extra_h;
            int max_b   = std::min(24, std::max(5, (body_h * 2) / 3));
            int bh      = std::clamp(want_bh, 5, max_b);
            int top_h   = std::max(3, body_h - bh);
            bh          = body_h - top_h;
            L.center_top            = {left_consumed, body_y, cw, top_h};
            L.center_bottom         = {left_consumed, body_y + top_h, cw, bh};
            L.bottom_is_full_drawer = true;
            L.bottom_divider_y      = body_y + top_h;
            int inner_h = std::max(0, bh - 2);
            int avail_for_strip = std::max(0, inner_h - comp_vis_lines);
            int strip_h = (avail_for_strip >= 3) ? 3 : avail_for_strip;
            if (strip_h > 0 && cw > 2) {
                L.bottom_cockpit = {left_consumed + 1, body_y + top_h + 1, cw - 2, strip_h};
            }
        } else if (want_bottom && body_h >= 10) {
            int max_b = std::min(24, std::max(4, (body_h * 2) / 3));
            int bh    = std::clamp(eff_bottom_h + comp_extra_h, 4, max_b);
            int top_h = std::max(3, body_h - bh);
            bh        = body_h - top_h;
            L.center_top            = {left_consumed, body_y, cw, top_h};
            L.center_bottom         = {left_consumed, body_y + top_h, cw, bh};
            L.bottom_is_full_drawer = true;
            L.bottom_divider_y      = body_y + top_h;
        } else if (body_h >= 4) {
            int att_h  = (!st.pending_attachments.empty() && body_h >= 5) ? 1 : 0;
            int comp_h = std::min(comp_vis_lines, std::max(1, body_h - 3 - att_h));
            int need_h = comp_h + att_h;
            L.center_top            = {left_consumed, body_y, cw, body_h - need_h};
            L.center_bottom         = {left_consumed, body_y + body_h - need_h, cw, need_h};
            L.bottom_is_full_drawer = false;
        } else {
            L.center_top            = {left_consumed, body_y, cw, body_h};
            L.center_bottom         = {left_consumed, body_y + body_h, cw, 0};
            L.bottom_is_full_drawer = false;
        }

        // Center horizontal split: Single vs SplitVertical (with resizable split_ratio)
        if (st.layout.pane_split == PaneSplitMode::SplitVertical && L.center_top.w >= 32) {
            float ratio = std::clamp(st.split_ratio, 0.2f, 0.8f);
            int min_p   = 12;
            int w1      = std::clamp(static_cast<int>(L.center_top.w * ratio), min_p, L.center_top.w - min_p);
            int w2      = L.center_top.w - w1;
            L.center_primary   = {L.center_top.x, L.center_top.y, w1, L.center_top.h};
            L.center_secondary = {L.center_top.x + w1, L.center_top.y, w2, L.center_top.h};
            L.split_divider_x  = L.center_top.x + w1;
        } else {
            L.center_primary   = L.center_top;
            L.center_secondary = {};
            L.split_divider_x  = -1;
        }
    }

    // P1 Multiline Composer interior rect + R1 Removable attachment chip bar right above composer
    if (!L.center_bottom.empty()) {
        if (L.bottom_is_full_drawer && L.center_bottom.w >= 4 && L.center_bottom.h >= 3) {
            int ix = L.center_bottom.x + 1;
            int iw = L.center_bottom.w - 2;
            int iy = L.center_bottom.y + 1;
            int ih = L.center_bottom.h - 2;
            int att_reserve = (!st.pending_attachments.empty() && L.center_bottom.w >= 6 && ih >= 2) ? 1 : 0;
            int comp_h = std::clamp(comp_vis_lines, 1, std::max(1, ih - att_reserve));
            int comp_y = iy + ih - comp_h;
            L.composer_rect = {ix, comp_y, iw, comp_h};
            if (att_reserve > 0 && comp_y > iy) {
                int y_att = comp_y - 1;
                L.attachment_bar_rect = {ix, y_att, iw, 1};
            }
            int limit_y = !L.attachment_bar_rect.empty() ? L.attachment_bar_rect.y : L.composer_rect.y;
            if (!L.bottom_cockpit.empty() && L.bottom_cockpit.y + L.bottom_cockpit.h > limit_y) {
                L.bottom_cockpit.h = std::max(0, limit_y - L.bottom_cockpit.y);
            }
        } else if (!L.bottom_is_full_drawer) {
            int att_h = (!st.pending_attachments.empty() && L.center_bottom.w >= 6 && L.center_bottom.h >= 2) ? 1 : 0;
            if (att_h > 0) {
                L.attachment_bar_rect = {L.center_bottom.x, L.center_bottom.y, L.center_bottom.w, 1};
            }
            L.composer_rect = {L.center_bottom.x, L.center_bottom.y + att_h,
                               L.center_bottom.w, std::max(0, L.center_bottom.h - att_h)};
        }

        if (!st.pending_attachments.empty() && !L.attachment_bar_rect.empty()) {
            const Rect& ar = L.attachment_bar_rect;
            int cx = ar.x + (ar.w >= 20 ? 8 : 0); // "Attach: " = 8 cols
            L.attachment_chip_rects.resize(st.pending_attachments.size());
            for (size_t i = 0; i < st.pending_attachments.size(); ++i) {
                std::string chip = format_attachment_chip(st.pending_attachments[i], true);
                int cw_chip = utf8_display_width(chip);
                int avail = (ar.x + ar.w) - cx;
                if (avail <= 0) break;
                if (cw_chip <= avail) {
                    L.attachment_chip_rects[i] = {cx, ar.y, cw_chip, 1};
                    cx += cw_chip + 1;
                } else if (avail >= 6) {
                    L.attachment_chip_rects[i] = {cx, ar.y, avail, 1};
                    cx = ar.x + ar.w;
                    break;
                } else {
                    break;
                }
            }
        }
    }

    // Left sidebar internal vertical partitioning: Spaces tree + Tabbed Files/Steps/Ckpt/MCP + Bottom-Left Cockpit
    if (!L.left.empty() && L.left.w >= 6 && L.left.h >= 5) {
        int ix = L.left.x + 1;
        int iw = L.left.w - 2;
        int iy = L.left.y + 1;
        int ih = L.left.h - 2;

        int cockpit_h = 0;
        if (dock == CockpitDock::LeftBottom && ih >= 10) {
            if (L.mobile_sidebar_overlay) {
                if (ih >= 15) {
                    int max_ch = std::min(8, ih - 9);
                    cockpit_h = std::clamp(st.layout.cockpit_height, 6, std::max(6, max_ch));
                }
            } else {
                int max_ch = std::min(22, std::max(7, ih - 5));
                cockpit_h = std::clamp(st.layout.cockpit_height, 7, max_ch);
                if (cockpit_h > ih - 3) cockpit_h = std::max(0, ih - 3);
            }
        }

        int top_avail = ih - cockpit_h;
        if (cockpit_h > 0) {
            L.left_cockpit = {ix, iy + top_avail, iw, cockpit_h};
            L.left_cockpit_divider_y = L.left_cockpit.y;
        }

        if (!st.spaces.empty()) {
            if (st.layout.show_explorer_tab && top_avail >= 7) {
                int min_sub = (top_avail >= 12) ? 4 : 3;
                int max_sp  = std::min(24, std::max(3, top_avail - min_sub));
                int min_sp  = std::min(4, max_sp);
                int sp_h    = std::clamp(st.layout.spaces_height, min_sp, max_sp);
                if (sp_h >= 2) {
                    L.left_spaces    = {ix, iy, iw, sp_h - 1};
                    L.quick_pane_bar = {ix, iy + sp_h - 1, iw, 1};
                } else {
                    L.left_spaces    = {ix, iy, iw, sp_h};
                }
                L.left_subtab_hdr       = {ix, iy + sp_h, iw, 1};
                L.left_spaces_divider_y = L.left_subtab_hdr.y;
                L.left_subtab_body      = {ix, iy + sp_h + 1, iw, std::max(0, top_avail - sp_h - 1)};
            } else {
                if (top_avail >= 2) {
                    L.left_spaces    = {ix, iy, iw, top_avail - 1};
                    L.quick_pane_bar = {ix, iy + top_avail - 1, iw, 1};
                } else {
                    L.left_spaces    = {ix, iy, iw, top_avail};
                }
            }
        } else {
            // No Spaces configured: dedicate top_avail to tabbed Files/Steps/Checkpoints/MCP
            if (top_avail >= 3) {
                L.left_subtab_hdr  = {ix, iy, iw, 1};
                L.left_subtab_body = {ix, iy + 1, iw, top_avail - 1};
            } else if (top_avail > 0) {
                L.left_subtab_body = {ix, iy, iw, top_avail};
            }
        }

        // Compute exact pixel hit-rects for native Quick-Pane mini-buttons inside PROJECTS (+Term, +Agent, +Model)
        if (!L.quick_pane_bar.empty()) {
            const Rect& qb = L.quick_pane_bar;
            std::string lbls[5];
            int gap = 1;
            quick_pane_button_labels(qb.w, lbls, gap);
            int total_w = 0;
            int ws[5] = {};
            int active_cnt = 0;
            for (int i = 0; i < 5; ++i) {
                if (lbls[i].empty()) continue;
                ws[i] = utf8_display_width(lbls[i]);
                if (active_cnt > 0) total_w += gap;
                total_w += ws[i];
                ++active_cnt;
            }
            int bx = qb.x + std::max(0, (qb.w - total_w) / 2);
            for (int i = 0; i < 5; ++i) {
                if (lbls[i].empty()) continue;
                int avail = (qb.x + qb.w) - bx;
                if (avail <= 0) break;
                int bw = std::min(ws[i], avail);
                Rect br{bx, qb.y, bw, 1};
                if (i < 4) L.quick_pane_btns[i] = br;
                else       L.left_btn_model     = br;
                bx += bw + gap;
            }
        }

        // Compute exact pixel hit-rects for the 4 sidebar sub-tabs: FILES | STEPS | CKPT | MCP
        if (!L.left_subtab_hdr.empty()) {
            const Rect& hr = L.left_subtab_hdr;
            bool wide = (hr.w >= 28);
            const int widths[4] = { wide ? 7 : 5, wide ? 7 : 5, wide ? 6 : 4, wide ? 5 : 3 };
            int cx = wide ? hr.x : (hr.x + 1);
            for (int ti = 0; ti < 4; ++ti) {
                int tw = std::min(widths[ti], std::max(0, hr.x + hr.w - cx));
                L.left_subtab_rects[ti] = {cx, hr.y, tw, 1};
                cx += tw + 1; // +1 for '│' separator
            }
        }
    }

    // Interactive Welcome / Quick-Start Card layout when active pane has no messages/diffs/live activity
    if (st.messages.empty() && st.pending_diffs.empty() && !st.live.active &&
        !L.center_primary.empty() && L.center_primary.w >= 20 && L.center_primary.h >= 9) {
        int ix = L.center_primary.x + 1;
        int iy = L.center_primary.y + 1;
        int iw = L.center_primary.w - 2;
        int ih = L.center_primary.h - 2;

        int cw = (iw >= 36) ? std::min(iw, 86) : iw;
        int ch = std::min(ih, 13);
        if (cw >= 16 && ch >= 7) {
            int cx = ix + std::max(0, (iw - cw) / 2);
            int cy = iy + std::max(0, (ih - ch) / 2);
            L.welcome_card_rect = {cx, cy, cw, ch};

            int ciw = cw - 4;
            int cix = cx + 2;
            if (ciw < 14) {
                ciw = cw - 2;
                cix = cx + 1;
            }
            bool compact_v = (ch < 11);
            int row1_y = cy + (compact_v ? 3 : 4);
            int row2_y = cy + (compact_v ? 5 : 7);

            std::string r1[4], r2[3];
            int gap1 = 1, gap2 = 1;
            welcome_button_labels(ciw, r1, gap1, r2, gap2);

            if (row1_y < cy + ch - 1) {
                int bx = cix;
                for (int i = 0; i < 4; ++i) {
                    if (r1[i].empty()) {
                        L.welcome_btn_rects[i] = {};
                        continue;
                    }
                    int bw = utf8_display_width(r1[i]);
                    int avail = (cix + ciw) - bx;
                    if (avail <= 0) break;
                    int draw_w = std::min(bw, avail);
                    L.welcome_btn_rects[i] = {bx, row1_y, draw_w, 1};
                    bx += draw_w + gap1;
                }
            }
            if (row2_y < cy + ch - 1) {
                int bx = cix;
                for (int i = 0; i < 3; ++i) {
                    int bw = utf8_display_width(r2[i]);
                    int avail = (cix + ciw) - bx;
                    if (avail <= 0) break;
                    int draw_w = std::min(bw, avail);
                    L.welcome_btn_rects[4 + i] = {bx, row2_y, draw_w, 1};
                    bx += draw_w + gap2;
                }
            }
        }
    }

    // W6 Clickable [PLAN|MANUAL|AUTO] mode badge on prompt box border (or compact input row)
    if (!L.center_bottom.empty() && L.center_bottom.w >= 20) {
        if (L.bottom_is_full_drawer && L.center_bottom.h >= 3) {
            int max_pill_w = std::max(0, L.center_bottom.w - 16);
            if (L.center_bottom.w >= 72) {
                max_pill_w = std::min(max_pill_w, 34);
            } else if (L.center_bottom.w >= 46) {
                max_pill_w = std::min(max_pill_w, 14);
            } else {
                max_pill_w = std::min(max_pill_w, 8);
            }
            std::string pill = format_mode_pill(st.execution_mode, max_pill_w);
            int pw = utf8_display_width(pill);
            if (pw > 0 && pw + 12 < L.center_bottom.w) {
                int px = L.center_bottom.x + L.center_bottom.w - 2 - pw;
                L.prompt_mode_rect = {px, L.center_bottom.y, pw, 1};
            }
        } else if ((!L.linear_compact && L.center_bottom.w >= 24) ||
                   (L.linear_compact && L.center_bottom.w >= 60)) {
            std::string pill = format_mode_pill(st.execution_mode, 8);
            int pw = utf8_display_width(pill);
            if (pw > 0 && pw + 10 < L.center_bottom.w) {
                int py = L.center_bottom.y + L.center_bottom.h - 1;
                L.prompt_mode_rect = {L.center_bottom.x + L.center_bottom.w - pw, py, pw, 1};
            }
        }
    }

    // W6 Interactive Permission / Approval Modal hit rects
    if (st.approval.visible) {
        L.approval_modal_rect = compute_approval_modal_rect(w, h);
        compute_approval_button_rects(L.approval_modal_rect, L.approval_btn_rects);
    }

    return L;
}

Rect compute_setup_modal_rect(int W, int H) {
    W = std::max(1, W);
    H = std::max(1, H);
    int mw = is_mobile_viewport(W, H)
                 ? std::min(W, std::max(std::min(W, 30), std::min(W - 2, 94)))
                 : std::clamp(W - 8, 36, 94);
    int mh = is_mobile_viewport(W, H)
                 ? std::min(H, std::max(std::min(H, 10), std::min(H - 2, 20)))
                 : std::clamp(H - 4, 10, 20);
    int mx = std::max(0, (W - mw) / 2);
    int my = std::max(H > mh ? 1 : 0, (H - mh) / 2);
    return {mx, my, mw, mh};
}

Rect compute_help_modal_rect(int W, int H) {
    W = std::max(1, W);
    H = std::max(1, H);
    int mw = is_mobile_viewport(W, H)
                 ? std::min(W, std::max(std::min(W, 30), std::min(W - 2, 86)))
                 : std::clamp(W - 8, 38, 86);
    int mh = is_mobile_viewport(W, H)
                 ? std::min(H, std::max(std::min(H, 10), std::min(H - 2, 18)))
                 : std::clamp(H - 4, 15, 18);
    int mx = std::max(0, (W - mw) / 2);
    int my = std::max(H > mh ? 1 : 0, (H - mh) / 2);
    return {mx, my, mw, mh};
}

Rect compute_project_modal_rect(int W, int H) {
    W = std::max(1, W);
    H = std::max(1, H);
    int mw = is_mobile_viewport(W, H)
                 ? std::min(W, std::max(std::min(W, 30), std::min(W - 2, 88)))
                 : std::clamp(W - 10, 38, 88);
    int mh = is_mobile_viewport(W, H)
                 ? std::min(H, std::max(std::min(H, 9), std::min(H - 2, 18)))
                 : std::clamp(H - 6, 10, 18);
    int mx = std::max(0, (W - mw) / 2);
    int my = std::max(H > mh ? 1 : 0, (H - mh) / 2);
    return {mx, my, mw, mh};
}

Rect compute_agenfk_modal_rect(int W, int H) {
    W = std::max(1, W);
    H = std::max(1, H);
    int mw = is_mobile_viewport(W, H)
                 ? std::min(W, std::max(std::min(W, 30), std::min(W - 2, 92)))
                 : std::clamp(W - 8, 38, 92);
    int mh = is_mobile_viewport(W, H)
                 ? std::min(H, std::max(std::min(H, 9), std::min(H - 2, 18)))
                 : std::clamp(H - 6, 10, 18);
    int mx = std::max(0, (W - mw) / 2);
    int my = std::max(H > mh ? 1 : 0, (H - mh) / 2);
    return {mx, my, mw, mh};
}

Rect compute_model_picker_modal_rect(int W, int H) {
    W = std::max(1, W);
    H = std::max(1, H);
    int mw = is_mobile_viewport(W, H)
                 ? std::min(W, std::max(std::min(W, 30), std::min(W - 2, 96)))
                 : std::clamp(W - 8, 40, 96);
    int mh = is_mobile_viewport(W, H)
                 ? std::min(H, std::max(std::min(H, 10), std::min(H - 2, 20)))
                 : std::clamp(H - 4, 10, 20);
    int mx = std::max(0, (W - mw) / 2);
    int my = std::max(H > mh ? 1 : 0, (H - mh) / 2);
    return {mx, my, mw, mh};
}

Rect compute_memory_modal_rect(int W, int H) {
    W = std::max(1, W);
    H = std::max(1, H);
    int mw = is_mobile_viewport(W, H)
                 ? std::min(W, std::max(std::min(W, 30), std::min(W - 2, 96)))
                 : std::clamp(W - 8, 40, 96);
    int mh = is_mobile_viewport(W, H)
                 ? std::min(H, std::max(std::min(H, 10), std::min(H - 2, 20)))
                 : std::clamp(H - 4, 10, 20);
    int mx = std::max(0, (W - mw) / 2);
    int my = std::max(H > mh ? 1 : 0, (H - mh) / 2);
    return {mx, my, mw, mh};
}

Rect compute_approval_modal_rect(int W, int H) {
    W = std::max(1, W);
    H = std::max(1, H);
    int mw = is_mobile_viewport(W, H)
                 ? std::min(W, std::max(std::min(W, 32), std::min(W - 2, 76)))
                 : std::clamp(W - 12, 46, 78);
    int mh = is_mobile_viewport(W, H)
                 ? std::min(H, std::max(std::min(H, 9), std::min(H - 2, 12)))
                 : std::clamp(H - 6, 10, 12);
    int mx = std::max(0, (W - mw) / 2);
    int my = std::max(H > mh ? 1 : 0, (H - mh) / 2);
    return {mx, my, mw, mh};
}

void compute_approval_button_rects(const Rect& mr, Rect out_btns[3]) {
    for (int i = 0; i < 3; ++i) out_btns[i] = {};
    if (mr.w < 24 || mr.h < 6) return;
    int ix = mr.x + 2;
    int iw = mr.w - 4;
    if (iw < 20) {
        ix = mr.x + 1;
        iw = mr.w - 2;
    }
    int by = mr.y + mr.h - 2;
    std::string labels[3];
    int gap = 2;
    if (iw >= 64) {
        labels[0] = "[1/a] Permitir uma vez";
        labels[1] = "[2/s] Permitir na sessao";
        labels[2] = "[3/n] Negar";
        gap = 2;
    } else if (iw >= 50) {
        labels[0] = "[1/a] Permitir 1x";
        labels[1] = "[2/s] Permitir sessao";
        labels[2] = "[3/n] Negar";
        gap = 1;
    } else {
        labels[0] = "[1/a] 1x";
        labels[1] = "[2/s] Sessao";
        labels[2] = "[3/n] Negar";
        gap = 1;
    }
    int total_w = 0;
    int ws[3] = {};
    for (int i = 0; i < 3; ++i) {
        ws[i] = utf8_display_width(labels[i]);
        total_w += ws[i];
        if (i > 0) total_w += gap;
    }
    int bx = ix + std::max(0, (iw - total_w) / 2);
    for (int i = 0; i < 3; ++i) {
        int avail = (ix + iw) - bx;
        if (avail <= 0) break;
        int draw_w = std::min(ws[i], avail);
        out_btns[i] = {bx, by, draw_w, 1};
        bx += draw_w + gap;
    }
}

void render_header(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L) {
    const Rect& r = L.header;
    if (r.empty()) return;
    const Theme& t = st.theme;
    scr.fill_rect(r.x, r.y, r.w, r.h, t.bg_header, t.fg_bright);

    if (L.linear_compact) {
        // Crisp 1-line truncated compact header: MAKO · <model> · CTX <N>% · <mode>
        int x = r.x;
        int end_x = r.x + r.w;
        int right_pad = (r.w >= 16) ? 1 : 0;
        int limit_x = std::max(r.x, end_x - right_pad);

        std::string brand = (r.w >= 10) ? " MAKO" : "MAKO";
        x += scr.draw_text(x, r.y, std::max(0, limit_x - x), brand, t.cyan, t.bg_header, true);

        int ctx_int = static_cast<int>(std::lround(std::clamp(st.cockpit.ctx_pct, 0.0f, 100.0f)));
        char ctx_buf[32];
        std::snprintf(ctx_buf, sizeof(ctx_buf), "CTX %d%%", ctx_int);
        std::string ctx_str(ctx_buf);
        std::string mode_str(execution_mode_label(st.execution_mode));

        std::string model = st.model_label;
        if (model.empty()) model = st.cockpit.model_name;
        if (model.empty()) model = st.cockpit.active_profile_label;

        const std::string sep = " · ";
        const int sep_w  = utf8_display_width(sep);
        const int ctx_w  = utf8_display_width(ctx_str);
        const int mode_w = utf8_display_width(mode_str);

        const int rem_total = std::max(0, limit_x - x);
        const bool show_ctx  = (rem_total >= sep_w + ctx_w);
        const bool show_mode = (rem_total >= sep_w + ctx_w + sep_w + mode_w);
        const int reserved_tail = (show_ctx ? (sep_w + ctx_w) : 0) + (show_mode ? (sep_w + mode_w) : 0);

        if (!model.empty()) {
            int avail_model = rem_total - reserved_tail - sep_w;
            if (avail_model >= 4) {
                std::string mdisp = model;
                if (utf8_display_width(mdisp) > avail_model) {
                    mdisp = utf8_truncate(mdisp, std::max(1, avail_model - 1)) + "…";
                }
                x += scr.draw_text(x, r.y, std::max(0, limit_x - x), sep, t.fg_dim, t.bg_header, false);
                x += scr.draw_text(x, r.y, std::max(0, limit_x - x), mdisp, t.fg_bright, t.bg_header, false);
            }
        }

        if (show_ctx && x + sep_w + ctx_w <= limit_x) {
            x += scr.draw_text(x, r.y, std::max(0, limit_x - x), sep, t.fg_dim, t.bg_header, false);
            Rgb zc = zone_color(st.cockpit.zone, t);
            x += scr.draw_text(x, r.y, std::max(0, limit_x - x), ctx_str, zc, t.bg_header, true);
        }

        if (show_mode && x + sep_w + mode_w <= limit_x) {
            x += scr.draw_text(x, r.y, std::max(0, limit_x - x), sep, t.fg_dim, t.bg_header, false);
            Rgb mfg = (st.execution_mode == 0) ? t.cyan : ((st.execution_mode == 2) ? t.green : t.yellow);
            scr.draw_text(x, r.y, std::max(0, limit_x - x), mode_str, mfg, t.bg_header, true);
        }
        return;
    }

    if (L.mobile_mode) {
        int right_limit = r.x + r.w;
        if (!L.header_help_rect.empty())  right_limit = std::min(right_limit, L.header_help_rect.x);
        if (!L.header_setup_rect.empty()) right_limit = std::min(right_limit, L.header_setup_rect.x);

        int left_end = std::max(r.x + 1, right_limit - 1);
        int x = r.x + 1;
        x += scr.draw_text(x, r.y, std::max(0, left_end - x), "mako", t.cyan, t.bg_header, true);

        if (!L.header_profile_rect.empty()) {
            int max_lbl = std::max(1, L.header_profile_rect.w - 2);
            std::string plbl = st.cockpit.active_profile_label;
            if (utf8_display_width(plbl) > max_lbl) {
                plbl = utf8_truncate(plbl, std::max(1, max_lbl - 1)) + "…";
            }
            std::string pbadge = "[" + plbl + "]";
            scr.draw_text(L.header_profile_rect.x, L.header_profile_rect.y, L.header_profile_rect.w,
                          pbadge, t.cyan, t.bg_header, true);
            x = L.header_profile_rect.x + L.header_profile_rect.w;
        }

        char ctx_buf[24];
        std::snprintf(ctx_buf, sizeof(ctx_buf), " CTX%.0f%%", st.cockpit.ctx_pct);
        Rgb zc = zone_color(st.cockpit.zone, t);
        if (x < left_end) {
            scr.draw_text(x, r.y, std::max(0, left_end - x), ctx_buf, zc, t.bg_header, true);
        }

        if (!L.header_setup_rect.empty()) {
            Rgb sbg = st.setup_modal_visible ? t.bg_selection : t.bg_header;
            scr.draw_text(L.header_setup_rect.x, L.header_setup_rect.y, L.header_setup_rect.w,
                          "[⚙]", t.green, sbg, true);
        }
        if (!L.header_help_rect.empty()) {
            Rgb hbg = st.help_modal_visible ? t.bg_selection : t.bg_header;
            scr.draw_text(L.header_help_rect.x, L.header_help_rect.y, L.header_help_rect.w,
                          "[?]", t.yellow, hbg, true);
        }
        return;
    }

    // Determine right-aligned badges start boundary so left text never collides
    int right_limit = r.x + r.w;
    if (!L.header_help_rect.empty())    right_limit = std::min(right_limit, L.header_help_rect.x);
    if (!L.header_setup_rect.empty())   right_limit = std::min(right_limit, L.header_setup_rect.x);
    if (!L.header_profile_rect.empty()) right_limit = std::min(right_limit, L.header_profile_rect.x);
    if (!L.header_agenfk_rect.empty())  right_limit = std::min(right_limit, L.header_agenfk_rect.x);
    if (!L.header_mcp_rect.empty())     right_limit = std::min(right_limit, L.header_mcp_rect.x);
    if (!L.top_memory_badge.empty())    right_limit = std::min(right_limit, L.top_memory_badge.x);
    if (!L.hdr_btn_mode.empty())        right_limit = std::min(right_limit, L.hdr_btn_mode.x);

    int left_end = std::max(r.x + 1, right_limit - 1);
    int x = r.x + 1;
    x += scr.draw_text(x, r.y, std::max(0, left_end - x), "mako", t.cyan, t.bg_header, true);
    bool show_repo_ctx = !st.git_remote_label.empty() || (!st.workspace_dir.empty() && st.workspace_dir != ".");
    if (show_repo_ctx && !st.repo_name.empty()) {
        x += scr.draw_text(x, r.y, std::max(0, left_end - x), "  " + st.repo_name, t.fg_bright, t.bg_header, true);
        x += scr.draw_text(x, r.y, std::max(0, left_end - x), " [" + st.branch + "]", t.yellow, t.bg_header, true);
    } else {
        x += scr.draw_text(x, r.y, std::max(0, left_end - x), "  [" + st.branch + "]", t.yellow, t.bg_header, true);
    }

    if (!st.git_remote_label.empty() && left_end - x > 8) {
        std::string rem = " · " + st.git_remote_label;
        int avail_r = std::max(0, left_end - x);
        if (utf8_display_width(rem) > avail_r && avail_r > 6) {
            rem = " · " + utf8_truncate(st.git_remote_label, avail_r - 4) + "…";
        }
        x += scr.draw_text(x, r.y, std::max(0, left_end - x), rem, t.green, t.bg_header, false);
    }

    if (!st.model_label.empty()) {
        std::string model_part = "  " + st.model_label;
        int avail_m = std::max(0, left_end - x);
        if (utf8_display_width(model_part) > avail_m && avail_m > 4) {
            model_part = "  " + utf8_truncate(st.model_label, avail_m - 3) + "…";
        }
        Rgb mbg = st.model_picker_visible ? t.bg_selection : t.bg_header;
        Rgb mfg = st.model_picker_visible ? t.purple : t.cyan;
        x += scr.draw_text(x, r.y, std::max(0, left_end - x), model_part, mfg, mbg, true);
    }

    // Optional ZOOM or handoff-due indicator if space remains between left text and right badges
    if (st.pane_zoomed && x + 8 < right_limit) {
        x += scr.draw_text(x + 1, r.y, right_limit - x - 2, "[ZOOM]", t.purple, t.bg_selection, true) + 1;
    }
    if (st.cockpit.handoff_due && x + 15 < right_limit) {
        scr.draw_text(x + 1, r.y, right_limit - x - 2, "[HANDOFF DUE]", t.orange, t.bg_header, true);
    }

    // Clickable right-aligned badges: [MODE] [Mem] [📋 FK] [Profile: ...] [⚙ Setup] [?]
    if (!L.hdr_btn_mode.empty()) {
        Rgb mfg = (st.execution_mode == 0) ? t.cyan : ((st.execution_mode == 2) ? t.green : t.yellow);
        std::string mbadge = std::string("[") + execution_mode_label(st.execution_mode) + "]";
        scr.fill_rect(L.hdr_btn_mode.x, L.hdr_btn_mode.y, L.hdr_btn_mode.w, 1, t.bg_selection, mfg);
        scr.draw_text(L.hdr_btn_mode.x, L.hdr_btn_mode.y, L.hdr_btn_mode.w, mbadge, mfg, t.bg_selection, true);
    }
    if (!L.top_memory_badge.empty()) {
        Rgb mbg = st.memory_modal_visible ? t.bg_selection : t.bg_header;
        scr.draw_text(L.top_memory_badge.x, L.top_memory_badge.y, L.top_memory_badge.w,
                      "[Mem]", t.cyan, mbg, true);
    }
    if (!L.header_mcp_rect.empty()) {
        int mcp_total = 0;
        int mcp_conn = 0;
        for (const auto& it : st.integrations) {
            if (it.kind == "mcp") {
                ++mcp_total;
                if (it.connected) ++mcp_conn;
            }
        }
        std::string mcpbadge = mcp_total > 0
            ? ("[MCP:" + std::to_string(mcp_total) + "]")
            : "[MCP]";
        Rgb mbg = st.mcp_modal_visible ? t.bg_selection : t.bg_header;
        Rgb mfg = (mcp_conn > 0) ? t.green : t.cyan;
        scr.draw_text(L.header_mcp_rect.x, L.header_mcp_rect.y, L.header_mcp_rect.w,
                      mcpbadge, mfg, mbg, true);
    }
    if (!L.header_agenfk_rect.empty()) {
        Rgb fbg = st.agenfk_modal_visible ? t.bg_selection : t.bg_header;
        scr.draw_text(L.header_agenfk_rect.x, L.header_agenfk_rect.y, L.header_agenfk_rect.w,
                      "[📋 FK]", t.purple, fbg, true);
    }
    if (!L.header_profile_rect.empty()) {
        std::string plbl = st.cockpit.active_profile_label;
        if (utf8_display_width(plbl) > 12) plbl = utf8_truncate(plbl, 11) + "…";
        std::string pbadge = "[Profile: " + plbl + "]";
        scr.draw_text(L.header_profile_rect.x, L.header_profile_rect.y, L.header_profile_rect.w,
                      pbadge, t.cyan, t.bg_header, true);
    }
    if (!L.header_setup_rect.empty()) {
        Rgb sbg = st.setup_modal_visible ? t.bg_selection : t.bg_header;
        scr.draw_text(L.header_setup_rect.x, L.header_setup_rect.y, L.header_setup_rect.w,
                      "[⚙ Setup]", t.green, sbg, true);
    }
    if (!L.header_help_rect.empty()) {
        Rgb hbg = st.help_modal_visible ? t.bg_selection : t.bg_header;
        scr.draw_text(L.header_help_rect.x, L.header_help_rect.y, L.header_help_rect.w,
                      "[?]", t.yellow, hbg, true);
    }
}

void render_left_rail(Screen& scr, const WorkbenchState& st, const Rect& r) {
    if (r.empty()) return;
    const Theme& t = st.theme;
    scr.fill_rect(r.x, r.y, r.w, r.h, t.bg_sidebar, t.fg_dim);
    if (r.w >= 2) {
        scr.draw_vline(r.x + r.w - 1, r.y, r.h, "│", t.border, t.bg_sidebar);
    }
    int cy = r.y + r.h / 2;
    scr.put(r.x, cy, "▸", t.cyan, t.bg_selection, true);
    if (r.w >= 2) {
        scr.put(r.x + 1, cy, "│", t.cyan, t.bg_selection, true);
    }
}

void render_right_rail(Screen& scr, const WorkbenchState& st, const Rect& r) {
    if (r.empty()) return;
    const Theme& t = st.theme;
    bool open = st.layout.agentcenter_open;
    scr.fill_rect(r.x, r.y, r.w, r.h, t.bg_sidebar, t.fg_dim);
    scr.draw_vline(r.x, r.y, r.h, "│", open ? t.border_focus : t.border, t.bg_sidebar);
    int cy = r.y + r.h / 2;
    const char* arrow = open ? "▸" : "◂";
    Rgb afg = open ? t.cyan : t.yellow;
    scr.put(r.x, cy, "│", afg, t.bg_selection, true);
    if (r.w >= 2) {
        scr.put(r.x + 1, cy, arrow, afg, t.bg_selection, true);
    }
}

void render_statusbar(Screen& scr, const WorkbenchState& st, const Rect& r,
                      bool mobile_mode, bool linear_compact) {
    if (r.empty()) return;
    const Theme& t = st.theme;
    const CockpitSnapshot& c = st.cockpit;
    scr.fill_rect(r.x, r.y, r.w, r.h, t.bg_statusbar, t.fg_bright);

    float eff_tok_s = (st.live.active && st.live.live_tok_s > 0.05f)
                          ? st.live.live_tok_s
                          : ((c.decode_tok_s > 0.05f) ? c.decode_tok_s : st.last_tok_s);

    if (linear_compact) {
        std::string vstr = format_verdict_badge(c);
        char buf[128];
        if (eff_tok_s > 0.05f) {
            std::snprintf(buf, sizeof(buf), " CTX %.0f%% │ %s │ %.0ft/s",
                          c.ctx_pct, vstr.c_str(), eff_tok_s);
        } else {
            std::snprintf(buf, sizeof(buf), " CTX %.0f%% │ %s",
                          c.ctx_pct, vstr.c_str());
        }
        std::string core(buf);
        int core_w = utf8_display_width(core);
        int drawn = scr.draw_text(r.x, r.y, r.w, core, t.fg_bright, t.bg_statusbar, true);
        if (!st.status_flash.empty() && r.w > drawn + 6) {
            std::string fl = " " + st.status_flash + " ";
            int avail = r.w - drawn - 1;
            int fl_w = utf8_display_width(fl);
            if (fl_w <= avail) {
                scr.draw_text(r.x + r.w - fl_w, r.y, fl_w, fl, t.fg_bright, t.bg_statusbar, false);
            } else if (avail >= 6) {
                std::string trunc = utf8_truncate(fl, avail - 1) + "…";
                int tw = utf8_display_width(trunc);
                scr.draw_text(r.x + r.w - tw, r.y, tw, trunc, t.fg_bright, t.bg_statusbar, false);
            }
        } else if (r.w >= core_w + 11) {
            const std::string tag = " COMPACT ";
            int tw = utf8_display_width(tag);
            scr.draw_text(r.x + r.w - tw, r.y, tw, tag, t.fg_bright, t.bg_statusbar, false);
        }
        return;
    }

    if (mobile_mode) {
        std::string vstr = format_verdict_badge(c);
        char buf[128];
        std::snprintf(buf, sizeof(buf), " CTX %.0f%% │ %s │ %.0ft/s │ ▸AC",
                      c.ctx_pct, vstr.c_str(), eff_tok_s);
        std::string core(buf);
        int core_w = utf8_display_width(core);
        scr.draw_text(r.x, r.y, r.w, core, t.fg_bright, t.bg_statusbar, true);
        if (!st.status_flash.empty() && r.w > core_w + 4) {
            std::string fl = " " + st.status_flash + " ";
            int avail = r.w - core_w - 1;
            int fw = std::min(avail, utf8_display_width(fl));
            if (fw >= 4) {
                scr.draw_text(r.x + r.w - fw, r.y, fw, utf8_truncate(fl, fw), t.fg_bright, t.bg_statusbar, false);
            }
        }
        return;
    }

    int mod_cnt = 0;
    int add_cnt = 0;
    for (const auto& f : st.files) {
        if (f.git_badge == 'M') ++mod_cnt;
        else if (f.git_badge == 'A') ++add_cnt;
    }

    auto build_left = [&](const std::string& br, const std::string& mdl, bool include_cache, bool long_ctx) {
        std::string s = " " + br;
        if (mod_cnt > 0 || add_cnt > 0) {
            s += "* | M:" + std::to_string(mod_cnt) + " A:" + std::to_string(add_cnt);
        }
        if (!mdl.empty()) {
            s += " | " + mdl;
        }
        if (eff_tok_s > 0.05f) {
            char tbuf[32];
            std::snprintf(tbuf, sizeof(tbuf), " · %.1f tok/s", eff_tok_s);
            s += (mdl.empty() ? " |" : "");
            s += tbuf;
        }
        char cbuf[128];
        std::string ctx_part;
        if (long_ctx && c.ctx_used_tokens > 0 && c.ctx_hard_limit > 0) {
            ctx_part = " | CTX " + format_tokens_tight(c.ctx_used_tokens) + "/" +
                       format_tokens_tight(c.ctx_hard_limit) + " (" +
                       std::to_string(static_cast<int>(std::lround(c.ctx_pct))) + "%)";
        } else {
            std::snprintf(cbuf, sizeof(cbuf), " | CTX %.0f%%", c.ctx_pct);
            ctx_part = cbuf;
        }
        if (include_cache) {
            std::snprintf(cbuf, sizeof(cbuf), " | Cache %.0f%%", c.cache_hit_pct);
            s += ctx_part + cbuf;
        } else {
            s += ctx_part;
        }
        if (c.mcp_servers_ok > 0) {
            s += " | MCP: " + std::to_string(c.mcp_servers_ok) + " ok";
        }
        return s;
    };

    std::string right_hint = st.status_flash.empty()
                                 ? (r.w >= 134 ? " F6:Model · F1:Commands " : " F1:Commands ")
                                 : (" " + st.status_flash + " | F1:Commands ");
    int rw = utf8_display_width(right_hint);
    int left_max = std::max(0, r.w - rw);

    const bool badge_in_flash = st.status_flash.find(st.gamification_badge) != std::string::npos;
    std::string gbadge = (st.gamification_badge.empty() || badge_in_flash) ? "" : (" | " + st.gamification_badge);
    int gw = utf8_display_width(gbadge);

    std::string br = st.branch;
    std::string mdl = st.model_label;
    std::string left_str = build_left(br, mdl, true, r.w >= 135);
    if (utf8_display_width(left_str) + gw > left_max) {
        left_str = build_left(br, mdl, true, false);
    }
    if (utf8_display_width(left_str) + gw > left_max) {
        if (utf8_display_width(br) > 14) br = utf8_truncate(br, 13) + "…";
        if (utf8_display_width(mdl) > 16) mdl = utf8_truncate(mdl, 15) + "…";
        left_str = build_left(br, mdl, true, false);
    }
    if (!gbadge.empty() && utf8_display_width(left_str) + gw > left_max) {
        left_str = build_left(br, mdl, false, false);
    }

    int drawn_l = scr.draw_text(r.x, r.y, left_max, left_str, t.fg_bright, t.bg_statusbar, false);
    if (!gbadge.empty() && drawn_l < left_max) {
        drawn_l += scr.draw_text(r.x + drawn_l, r.y, left_max - drawn_l, gbadge, t.yellow, t.bg_statusbar, true);
    }
    if (!c.dashboard_url.empty() && drawn_l + 14 < left_max) {
        std::string dshort = c.dashboard_url;
        if (dshort.rfind("http://", 0) == 0) dshort = dshort.substr(7);
        else if (dshort.rfind("https://", 0) == 0) dshort = dshort.substr(8);
        std::string dtag = " | Dash: " + dshort;
        if (drawn_l + utf8_display_width(dtag) <= left_max) {
            drawn_l += scr.draw_text(r.x + drawn_l, r.y, left_max - drawn_l, dtag, t.fg_bright, t.bg_statusbar, false);
        }
    }
    if (c.collie_listening && drawn_l + 11 <= left_max) {
        std::string ctag = c.collie_phone_active ? " | Collie ●" : " | Collie ○";
        if (drawn_l + utf8_display_width(ctag) <= left_max) {
            scr.draw_text(r.x + drawn_l, r.y, left_max - drawn_l, ctag, t.fg_bright, t.bg_statusbar, c.collie_phone_active);
        }
    }
    if (rw < r.w) {
        scr.draw_text(r.x + r.w - rw, r.y, rw, right_hint, t.fg_bright, t.bg_statusbar, true);
    }
}

WorkbenchLayout render_workbench(Screen& scr, const WorkbenchState& st) {
    scr.clear(st.theme.bg, st.theme.fg);
    WorkbenchLayout L = compute_layout(scr.width(), scr.height(), st);

    render_header(scr, st, L);
    if (!L.left.empty() && !L.mobile_sidebar_overlay) render_left_sidebar(scr, st, L);
    if (!L.left_toggle_rect.empty())                  render_left_rail(scr, st, L.left_toggle_rect);
    if (!L.center_primary.empty())                    L.primary_scrollbar = render_center_chat_diff(scr, st, L);
    if (!L.center_secondary.empty())                  L.secondary_scrollbar = render_secondary_pane(scr, st, L.center_secondary);
    if (!L.center_bottom.empty())                     render_bottom_drawer(scr, st, L);
    if (!L.right.empty())                             render_right_cockpit(scr, st, L.right);
    if (!L.right_agentcenter.empty() && !L.mobile_agentcenter_overlay) {
        render_agentcenter_mini(scr, st, L);
    }
    if (!L.right_toggle_rect.empty())                 render_right_rail(scr, st, L.right_toggle_rect);
    render_statusbar(scr, st, L.statusbar, L.mobile_mode, L.linear_compact);

    // Floating mobile overlay drawers (rendered on top of center chat/bottom)
    if (!L.left.empty() && L.mobile_sidebar_overlay) {
        render_left_sidebar(scr, st, L);
    }
    if (!L.right_agentcenter.empty() && L.mobile_agentcenter_overlay) {
        render_agentcenter_mini(scr, st, L);
    }

    // Highlight active divider while dragging
    const Theme& t = st.theme;
    if (st.dragging_left_divider && L.left_divider_x >= 0 && !L.left.empty()) {
        scr.draw_vline(L.left_divider_x, L.left.y, L.left.h, "┃", t.accent, t.bg_sidebar);
    }
    if (st.dragging_right_divider && L.right_divider_x >= 0) {
        const Rect& rr = !L.right_agentcenter.empty() ? L.right_agentcenter : L.right;
        if (!rr.empty()) scr.draw_vline(L.right_divider_x, rr.y, rr.h, "┃", t.accent, t.bg_sidebar);
    }
    if (st.dragging_bottom_divider && L.bottom_divider_y >= 0 && !L.center_bottom.empty()) {
        scr.draw_hline(L.center_bottom.x, L.bottom_divider_y, L.center_bottom.w, "━", t.accent, t.bg_panel);
    }
    if (st.dragging_spaces_divider && L.left_spaces_divider_y >= 0 && !L.left.empty()) {
        scr.draw_hline(L.left.x + 1, L.left_spaces_divider_y, std::max(0, L.left.w - 2), "━", t.accent, t.bg_sidebar);
    }
    if (st.dragging_cockpit_divider && L.left_cockpit_divider_y >= 0 && !L.left.empty()) {
        scr.draw_hline(L.left.x + 1, L.left_cockpit_divider_y, std::max(0, L.left.w - 2), "━", t.accent, t.bg_sidebar);
    }
    if (st.dragging_split_divider && L.split_divider_x >= 0 && !L.center_top.empty()) {
        scr.draw_vline(L.split_divider_x, L.center_top.y, L.center_top.h, "┃", t.accent, t.bg);
    }

    if (st.quick_open_visible)    render_quick_open_modal(scr, st);
    if (st.palette_visible)       render_palette_modal(scr, st);
    if (st.setup_modal_visible)   render_setup_modal(scr, st);
    if (st.help_modal_visible)    render_help_modal(scr, st);
    if (st.project_modal_visible) render_project_modal(scr, st);
    if (st.agenfk_modal_visible)  render_agenfk_modal(scr, st);
    if (st.model_picker_visible)  render_model_picker_modal(scr, st);
    if (st.memory_modal_visible)  render_memory_modal(scr, st);
    if (st.mcp_modal_visible)     render_mcp_modal(scr, st);
    if (st.approval.visible)      render_approval_modal(scr, st, L);

    // Interactive Welcome / Quick-Start Card layout when active pane has no messages/diffs/live activity
    if (st.messages.empty() && st.pending_diffs.empty() && !st.live.active &&
        !L.center_primary.empty() && L.center_primary.w >= 20 && L.center_primary.h >= 9) {
        int ix = L.center_primary.x + 1;
        int iy = L.center_primary.y + 1;
        int iw = L.center_primary.w - 2;
        int ih = L.center_primary.h - 2;

        int cw = (iw >= 36) ? std::min(iw, 86) : iw;
        int ch = std::min(ih, 13);
        if (cw >= 16 && ch >= 7) {
            int cx = ix + std::max(0, (iw - cw) / 2);
            int cy = iy + std::max(0, (ih - ch) / 2);
            L.welcome_card_rect = {cx, cy, cw, ch};

            int ciw = cw - 4;
            int cix = cx + 2;
            if (ciw < 14) {
                ciw = cw - 2;
                cix = cx + 1;
            }
            bool compact_v = (ch < 11);
            int row1_y = cy + (compact_v ? 3 : 4);
            int row2_y = cy + (compact_v ? 5 : 7);

            std::string r1[4], r2[3];
            int gap1 = 1, gap2 = 1;
            welcome_button_labels(ciw, r1, gap1, r2, gap2);

            if (row1_y < cy + ch - 1) {
                int bx = cix;
                for (int i = 0; i < 4; ++i) {
                    if (r1[i].empty()) {
                        L.welcome_btn_rects[i] = {};
                        continue;
                    }
                    int bw = utf8_display_width(r1[i]);
                    int avail = (cix + ciw) - bx;
                    if (avail <= 0) break;
                    int draw_w = std::min(bw, avail);
                    L.welcome_btn_rects[i] = {bx, row1_y, draw_w, 1};
                    bx += draw_w + gap1;
                }
            }
            if (row2_y < cy + ch - 1) {
                int bx = cix;
                for (int i = 0; i < 3; ++i) {
                    int bw = utf8_display_width(r2[i]);
                    int avail = (cix + ciw) - bx;
                    if (avail <= 0) break;
                    int draw_w = std::min(bw, avail);
                    L.welcome_btn_rects[4 + i] = {bx, row2_y, draw_w, 1};
                    bx += draw_w + gap2;
                }
            }
        }
    }

    // Herdr-style live text selection highlight overlay (strictly clipped to source pane bounds)
    const int sw = scr.width();
    const int sh = scr.height();
    if (st.selection.active && !st.selection.bounds.empty() && sw > 0 && sh > 0) {
        const Rect& sb = st.selection.bounds;
        const int min_x = std::clamp(sb.x, 0, std::max(0, sw - 1));
        const int max_x = std::clamp(sb.x + sb.w - 1, 0, std::max(0, sw - 1));
        const int min_y = std::clamp(sb.y, 0, std::max(0, sh - 1));
        const int max_y = std::clamp(sb.y + sb.h - 1, 0, std::max(0, sh - 1));

        int sx = std::clamp(st.selection.anchor_x, min_x, max_x);
        int sy = std::clamp(st.selection.anchor_y, min_y, max_y);
        int ex = std::clamp(st.selection.end_x, min_x, max_x);
        int ey = std::clamp(st.selection.end_y, min_y, max_y);
        if (sy > ey || (sy == ey && sx > ex)) {
            std::swap(sx, ex);
            std::swap(sy, ey);
        }
        const Rgb sel_bg = t.cyan;
        const Rgb sel_fg = Rgb{15, 23, 42};
        for (int y = sy; y <= ey; ++y) {
            const int rx0 = (y == sy) ? sx : min_x;
            const int rx1 = (y == ey) ? ex : max_x;
            for (int x = rx0; x <= rx1; ++x) {
                scr.highlight_cell(x, y, sel_fg, sel_bg);
            }
        }
    }

    // Herdr-style floating bottom-center clipboard/action toast pill
    if (!st.toast_text.empty() && sw >= 24 && sh >= 6) {
        std::string pill = " " + st.toast_text + " ";
        const int max_pill_w = std::max(12, sw - 6);
        if (utf8_display_width(pill) > max_pill_w) {
            pill = utf8_truncate(pill, max_pill_w - 2) + "… ";
        }
        const int pw = utf8_display_width(pill);
        const int px = std::max(1, (sw - pw) / 2);
        const int py = (!L.center_bottom.empty() && L.center_bottom.y > 2)
                           ? (L.center_bottom.y - 1)
                           : std::max(1, sh - 3);
        scr.fill_rect(px, py, pw, 1, t.green, Rgb{15, 23, 42});
        scr.draw_text(px, py, pw, pill, Rgb{15, 23, 42}, t.green, true);
    }

    return L;
}

} // namespace wh::tui
