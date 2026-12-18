#include "harness/insights.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <set>
#include <sstream>
#include <utility>

namespace wh {

namespace {

char ascii_lower(char c) {
    if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
    return c;
}

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) out.push_back(ascii_lower(c));
    return out;
}

bool is_ascii_digit(char c) {
    return c >= '0' && c <= '9';
}

bool is_ascii_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool is_collapsible_ws(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

std::string format_compact_decimal(double val) {
    const double rounded = std::round(val * 10.0) / 10.0;
    const int64_t tenths = static_cast<int64_t>(std::llround(rounded * 10.0));
    const int64_t whole  = tenths / 10;
    const int64_t frac   = std::llabs(tenths % 10);
    if (frac == 0) {
        return std::to_string(whole);
    }
    return std::to_string(whole) + "." + std::to_string(frac);
}

std::string normalize_numeric_run(std::string_view raw) {
    std::string s(raw);
    const size_t dot = s.find('.');
    if (dot != std::string::npos) {
        while (!s.empty() && s.back() == '0') {
            s.pop_back();
        }
        if (!s.empty() && s.back() == '.') {
            s.pop_back();
        }
    }
    size_t i = 0;
    while (i + 1 < s.size() && s[i] == '0' && s[i + 1] != '.') {
        ++i;
    }
    if (i > 0) s.erase(0, i);
    return s;
}

std::vector<std::string> extract_normalized_numbers(std::string_view text) {
    std::vector<std::string> nums;
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        if (!is_ascii_digit(text[i])) {
            ++i;
            continue;
        }
        const size_t start = i;
        while (i < n && is_ascii_digit(text[i])) ++i;
        if (i + 1 < n && text[i] == '.' && is_ascii_digit(text[i + 1])) {
            ++i;
            while (i < n && is_ascii_digit(text[i])) ++i;
        }
        nums.push_back(normalize_numeric_run(text.substr(start, i - start)));
    }
    return nums;
}

std::vector<std::string> extract_lower_words(std::string_view text) {
    std::vector<std::string> words;
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        if (!is_ascii_alpha(text[i])) {
            ++i;
            continue;
        }
        const size_t start = i;
        while (i < n && is_ascii_alpha(text[i])) ++i;
        words.push_back(to_lower_ascii(text.substr(start, i - start)));
    }
    return words;
}

bool is_forbidden_codepoint(uint32_t cp) {
    if (cp < 0x20u) return true;
    if (cp == 0x7Fu) return true;
    if (cp >= 0x80u && cp <= 0x9Fu) return true;
    if (cp == 0x00ADu) return true;
    if (cp == 0x034Fu) return true;
    if (cp == 0x061Cu) return true;
    if (cp == 0x180Eu) return true;
    if (cp >= 0x200Bu && cp <= 0x200Fu) return true;
    if (cp >= 0x202Au && cp <= 0x202Eu) return true;
    if (cp >= 0x2060u && cp <= 0x206Fu) return true;
    if (cp == 0xFEFFu) return true;
    if (cp >= 0xFFF9u && cp <= 0xFFFBu) return true;
    if (cp >= 0xE0000u && cp <= 0xE007Fu) return true;
    return false;
}

size_t utf8_codepoint_count(std::string_view s) {
    size_t count = 0;
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char b = static_cast<unsigned char>(s[i]);
        if ((b & 0x80u) == 0u) {
            i += 1;
        } else if ((b & 0xE0u) == 0xC0u && i + 1 < n) {
            i += 2;
        } else if ((b & 0xF0u) == 0xE0u && i + 2 < n) {
            i += 3;
        } else if ((b & 0xF8u) == 0xF0u && i + 3 < n) {
            i += 4;
        } else {
            i += 1;
        }
        ++count;
    }
    return count;
}

bool contains_control_or_format_char(std::string_view s) {
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0;
        if (b0 < 0x80u) {
            cp = b0;
            i += 1;
        } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < n) {
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            if ((b1 & 0xC0u) == 0x80u) {
                cp = ((static_cast<uint32_t>(b0 & 0x1Fu) << 6) |
                      static_cast<uint32_t>(b1 & 0x3Fu));
                i += 2;
            } else {
                i += 1;
                continue;
            }
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < n) {
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
                cp = ((static_cast<uint32_t>(b0 & 0x0Fu) << 12) |
                      (static_cast<uint32_t>(b1 & 0x3Fu) << 6) |
                      static_cast<uint32_t>(b2 & 0x3Fu));
                i += 3;
            } else {
                i += 1;
                continue;
            }
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < n) {
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(s[i + 3]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
                cp = ((static_cast<uint32_t>(b0 & 0x07u) << 18) |
                      (static_cast<uint32_t>(b1 & 0x3Fu) << 12) |
                      (static_cast<uint32_t>(b2 & 0x3Fu) << 6) |
                      static_cast<uint32_t>(b3 & 0x3Fu));
                i += 4;
            } else {
                i += 1;
                continue;
            }
        } else {
            i += 1;
            continue;
        }
        if (is_forbidden_codepoint(cp)) return true;
    }
    return false;
}

size_t find_ci(std::string_view haystack, std::string_view needle, size_t start = 0) {
    if (needle.empty()) return start <= haystack.size() ? start : std::string::npos;
    if (start >= haystack.size() || needle.size() > haystack.size() - start) {
        return std::string::npos;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = start; i <= limit; ++i) {
        bool ok = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (ascii_lower(haystack[i + j]) != ascii_lower(needle[j])) {
                ok = false;
                break;
            }
        }
        if (ok) return i;
    }
    return std::string::npos;
}

bool contains_word_ci(std::string_view haystack, std::string_view word) {
    size_t pos = 0;
    while ((pos = find_ci(haystack, word, pos)) != std::string::npos) {
        const bool left_ok  = (pos == 0) || !is_ascii_alpha(haystack[pos - 1]);
        const size_t end    = pos + word.size();
        const bool right_ok = (end == haystack.size()) || !is_ascii_alpha(haystack[end]);
        if (left_ok && right_ok) return true;
        pos += 1;
    }
    return false;
}

bool contains_number_token(std::string_view haystack, std::string_view num_tok) {
    const std::string target = normalize_numeric_run(num_tok);
    const auto nums = extract_normalized_numbers(haystack);
    for (const auto& n : nums) {
        if (n == target) return true;
    }
    return false;
}

const char* digit_to_word_1_12(std::string_view num) {
    static constexpr std::array<std::pair<const char*, const char*>, 12> kMap = {{
        {"1", "one"}, {"2", "two"}, {"3", "three"}, {"4", "four"},
        {"5", "five"}, {"6", "six"}, {"7", "seven"}, {"8", "eight"},
        {"9", "nine"}, {"10", "ten"}, {"11", "eleven"}, {"12", "twelve"}
    }};
    for (const auto& kv : kMap) {
        if (num == kv.first) return kv.second;
    }
    return nullptr;
}

const char* word_to_digit_3_12(std::string_view word) {
    static constexpr std::array<std::pair<const char*, const char*>, 10> kMap = {{
        {"three", "3"}, {"four", "4"}, {"five", "5"}, {"six", "6"},
        {"seven", "7"}, {"eight", "8"}, {"nine", "9"}, {"ten", "10"},
        {"eleven", "11"}, {"twelve", "12"}
    }};
    for (const auto& kv : kMap) {
        if (word == kv.first) return kv.second;
    }
    return nullptr;
}

bool is_spelled_number_over_twelve_or_zero(std::string_view word) {
    static constexpr std::array<const char*, 27> kWords = {
        "zero",
        "thirteen", "fourteen", "fifteen", "sixteen", "seventeen", "eighteen", "nineteen",
        "twenty", "thirty", "forty", "fifty", "sixty", "seventy", "eighty", "ninety",
        "hundred", "hundreds",
        "thousand", "thousands",
        "million", "millions",
        "billion", "billions",
        "trillion",
        "dozen", "dozens"
    };
    for (const char* w : kWords) {
        if (word == w) return true;
    }
    return false;
}

bool is_pure_digits(std::string_view s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (!is_ascii_digit(c)) return false;
    }
    return true;
}

bool match_must_token(std::string_view cleaned, std::string_view tok) {
    if (tok.empty()) return true;

    if (is_pure_digits(tok)) {
        if (contains_number_token(cleaned, tok)) return true;
        if (const char* word = digit_to_word_1_12(tok)) {
            if (contains_word_ci(cleaned, word)) return true;
        }
        return false;
    }

    if (tok.size() >= 2 && tok.back() == '%') {
        const std::string_view num_part = tok.substr(0, tok.size() - 1);
        bool numeric_pct = true;
        for (char c : num_part) {
            if (!is_ascii_digit(c) && c != '.') {
                numeric_pct = false;
                break;
            }
        }
        if (numeric_pct && !num_part.empty()) {
            size_t pos = 0;
            while ((pos = find_ci(cleaned, tok, pos)) != std::string::npos) {
                const bool left_ok = (pos == 0) || !is_ascii_digit(cleaned[pos - 1]);
                if (left_ok) return true;
                pos += 1;
            }
            return false;
        }
    }

    if (tok.size() >= 2 && (tok.back() == 'h' || tok.back() == 'H') &&
        is_pure_digits(tok.substr(0, tok.size() - 1))) {
        const std::string_view num_part = tok.substr(0, tok.size() - 1);
        size_t pos = 0;
        while ((pos = find_ci(cleaned, tok, pos)) != std::string::npos) {
            const bool left_ok  = (pos == 0) || !is_ascii_digit(cleaned[pos - 1]);
            const size_t end    = pos + tok.size();
            const bool right_ok = (end == cleaned.size()) || !is_ascii_alpha(cleaned[end]);
            if (left_ok && right_ok) return true;
            pos += 1;
        }
        const std::string num_hour = std::string(num_part) + " hour";
        pos = 0;
        while ((pos = find_ci(cleaned, num_hour, pos)) != std::string::npos) {
            const bool left_ok = (pos == 0) || !is_ascii_digit(cleaned[pos - 1]);
            if (left_ok) return true;
            pos += 1;
        }
        if (const char* word = digit_to_word_1_12(num_part)) {
            const std::string word_hour = std::string(word) + " hour";
            pos = 0;
            while ((pos = find_ci(cleaned, word_hour, pos)) != std::string::npos) {
                const bool left_ok = (pos == 0) || !is_ascii_alpha(cleaned[pos - 1]);
                if (left_ok) return true;
                pos += 1;
            }
        }
        return false;
    }

    return find_ci(cleaned, tok) != std::string::npos;
}

std::string strip_think_blocks(std::string_view raw) {
    std::string s(raw);

    for (;;) {
        const size_t open = find_ci(s, "<think>");
        if (open == std::string::npos) break;
        const size_t close = find_ci(s, "</think>", open + 7);
        if (close == std::string::npos) {
            s.erase(open);
            break;
        }
        s.erase(open, (close + 8) - open);
    }

    const size_t stray_close = find_ci(s, "</think>");
    if (stray_close != std::string::npos) {
        s.erase(0, stray_close + 8);
    }
    return s;
}

std::string strip_special_tokens(std::string_view input) {
    std::string s(input);
    size_t pos = 0;
    while ((pos = s.find("<|", pos)) != std::string::npos) {
        const size_t end = s.find("|>", pos + 2);
        if (end == std::string::npos) {
            break;
        }
        s.erase(pos, (end + 2) - pos);
    }
    return s;
}

std::string clean_briefing_text(std::string_view raw) {
    std::string s = strip_think_blocks(raw);
    s = strip_special_tokens(s);

    std::string norm;
    norm.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\r') {
            if (i + 1 < s.size() && s[i + 1] == '\n') ++i;
            norm.push_back('\n');
        } else {
            norm.push_back(s[i]);
        }
    }

    size_t start = 0;
    while (start < norm.size() && is_collapsible_ws(norm[start])) ++start;

    size_t para_end = norm.size();
    for (size_t i = start; i < norm.size(); ++i) {
        if (norm[i] == '\n') {
            size_t j = i + 1;
            while (j < norm.size() && (norm[j] == ' ' || norm[j] == '\t')) ++j;
            if (j < norm.size() && norm[j] == '\n') {
                para_end = i;
                break;
            }
        }
    }

    std::string out;
    out.reserve(para_end > start ? (para_end - start) : 0);
    bool in_ws = false;
    for (size_t i = start; i < para_end; ++i) {
        const char c = norm[i];
        if (is_collapsible_ws(c)) {
            if (!out.empty()) in_ws = true;
        } else {
            if (in_ws) {
                out.push_back(' ');
                in_ws = false;
            }
            out.push_back(c);
        }
    }
    return out;
}

} // namespace

bool is_handoff_due(const CockpitSnapshot& snap, const HandoffAgeResult& age) {
    if (snap.verdict == CockpitVerdict::Handoff) return true;
    return snap.effective_ctx_pct >= 50.0f &&
           (!age.found || age.is_old || age.age_min > kHandoffOldMin);
}

HandoffAgeResult HandoffAgeIndex::lookup(const std::string& repo_path) {
    return lookup_at(repo_path, FileTime::clock::now());
}

HandoffAgeResult HandoffAgeIndex::lookup_at(const std::string& repo_path, FileTime now) {
    HandoffAgeResult out;
    if (repo_path.empty()) return out;

    const std::filesystem::path base(repo_path);
    const std::filesystem::path harness_dir = base / ".harness" / "handoffs";
    const std::filesystem::path claude_dir  = base / ".claude" / "handoffs";

    std::lock_guard<std::mutex> lk(mu_);
    const DirScanResult r1 = scan_dir_locked(harness_dir, false, now);
    const DirScanResult r2 = scan_dir_locked(claude_dir, true, now);

    const DirScanResult* best = nullptr;
    if (r1.has_file && r2.has_file) {
        if (r1.newest_mtime > r2.newest_mtime) {
            best = &r1;
        } else if (r2.newest_mtime > r1.newest_mtime) {
            best = &r2;
        } else {
            best = (r1.newest_path <= r2.newest_path) ? &r1 : &r2;
        }
    } else if (r1.has_file) {
        best = &r1;
    } else if (r2.has_file) {
        best = &r2;
    }

    if (!best) return out;

    out.found = true;
    out.path  = best->newest_path;
    const auto diff = now - best->newest_mtime;
    double age_min = std::chrono::duration<double, std::ratio<60>>(diff).count();
    if (age_min < 0.0) age_min = 0.0;
    out.age_min = age_min;
    out.is_old  = (age_min > kHandoffOldMin);
    return out;
}

size_t HandoffAgeIndex::cache_size() const {
    std::lock_guard<std::mutex> lk(mu_);
    return map_.size();
}

uint64_t HandoffAgeIndex::cache_hits() const {
    std::lock_guard<std::mutex> lk(mu_);
    return cache_hits_;
}

uint64_t HandoffAgeIndex::cache_misses() const {
    std::lock_guard<std::mutex> lk(mu_);
    return cache_misses_;
}

void HandoffAgeIndex::clear() {
    std::lock_guard<std::mutex> lk(mu_);
    lru_.clear();
    map_.clear();
    cache_hits_   = 0;
    cache_misses_ = 0;
}

HandoffAgeIndex::DirScanResult HandoffAgeIndex::scan_dir_locked(const std::filesystem::path& dir,
                                                                bool md_only,
                                                                FileTime now) {
    const std::string key = dir.lexically_normal().string() + (md_only ? "|md" : "|*");

    std::error_code ec;
    const bool is_dir = std::filesystem::is_directory(dir, ec);
    if (ec || !is_dir) {
        evict_key_locked(key);
        return {};
    }

    const FileTime dir_mtime = std::filesystem::last_write_time(dir, ec);
    if (ec) {
        evict_key_locked(key);
        return {};
    }

    const auto age_sec = std::chrono::duration_cast<std::chrono::seconds>(now - dir_mtime).count();
    const bool not_racy = (dir_mtime <= now) && (age_sec >= kHandoffRacySec);

    auto it = map_.find(key);
    if (it != map_.end()) {
        if (not_racy && it->second->dir_mtime == dir_mtime) {
            ++cache_hits_;
            lru_.splice(lru_.begin(), lru_, it->second);
            return it->second->result;
        }
    }

    ++cache_misses_;
    DirScanResult res;
    std::filesystem::directory_iterator dir_it(
        dir, std::filesystem::directory_options::skip_permission_denied, ec);
    if (!ec) {
        std::filesystem::directory_iterator end_it;
        while (dir_it != end_it) {
            std::error_code entry_ec;
            const auto& entry = *dir_it;
            const std::filesystem::path p = entry.path();

            const bool is_reg = std::filesystem::is_regular_file(p, entry_ec);
            if (!entry_ec && is_reg) {
                const bool ext_ok = !md_only || (p.extension() == ".md");
                if (ext_ok) {
                    std::error_code mt_ec;
                    const FileTime mt = std::filesystem::last_write_time(p, mt_ec);
                    if (!mt_ec) {
                        const std::string p_str = p.string();
                        if (!res.has_file || mt > res.newest_mtime ||
                            (mt == res.newest_mtime && p_str < res.newest_path)) {
                            res.has_file     = true;
                            res.newest_path  = p_str;
                            res.newest_mtime = mt;
                        }
                    }
                }
            }

            std::error_code inc_ec;
            dir_it.increment(inc_ec);
            if (inc_ec) break;
        }
    }

    upsert_cache_locked(key, dir_mtime, res);
    return res;
}

void HandoffAgeIndex::evict_key_locked(const std::string& key) {
    auto it = map_.find(key);
    if (it != map_.end()) {
        lru_.erase(it->second);
        map_.erase(it);
    }
}

void HandoffAgeIndex::upsert_cache_locked(const std::string& key, FileTime dir_mtime, const DirScanResult& res) {
    auto it = map_.find(key);
    if (it != map_.end()) {
        it->second->dir_mtime = dir_mtime;
        it->second->result    = res;
        lru_.splice(lru_.begin(), lru_, it->second);
        return;
    }
    if (map_.size() >= max_entries_ && !lru_.empty()) {
        const std::string& victim = lru_.back().key;
        map_.erase(victim);
        lru_.pop_back();
    }
    lru_.push_front(CacheEntry{key, dir_mtime, res});
    map_[key] = lru_.begin();
}

void sort_and_cap_insights(std::vector<InsightFinding>& findings, size_t max_count) {
    std::sort(findings.begin(), findings.end(),
              [](const InsightFinding& a, const InsightFinding& b) {
                  if (a.score != b.score) return a.score > b.score;
                  return a.id < b.id;
              });
    if (findings.size() > max_count) {
        findings.resize(max_count);
    }
}

std::vector<InsightFinding> evaluate_insights(const std::vector<Space>& spaces,
                                              const MachineHealth& machine,
                                              const InsightOptions& opts) {
    std::vector<InsightFinding> findings;

    auto pane_label_of = [](const PaneSession& p) -> std::string {
        if (!p.name.empty()) return p.name;
        if (!p.id.empty()) return p.id;
        return "pane";
    };

    MachineHealth eff_machine = machine;
    if (!eff_machine.available) {
        for (const auto& sp : spaces) {
            for (const auto& p : sp.panes) {
                if (!p.cockpit.machine.available) continue;
                if (!eff_machine.available ||
                    p.cockpit.machine.pressure_level > eff_machine.pressure_level ||
                    (p.cockpit.machine.pressure_level == eff_machine.pressure_level &&
                     p.cockpit.machine.mem_used_pct > eff_machine.mem_used_pct)) {
                    eff_machine = p.cockpit.machine;
                }
            }
        }
    }

    bool        has_loop = false;
    uint32_t    best_loop_repeats = 0;
    std::string best_loop_pane;

    bool        has_prefix = false;
    uint32_t    best_prefix_mutations = 0;
    std::string best_prefix_pane;

    bool        has_handoff = false;
    uint32_t    best_handoff_score = 0;
    float       best_handoff_ctx_pct = -1.0f;
    std::string best_handoff_pane;

    bool        has_reread = false;
    float       best_reread_pct = -1.0f;
    std::string best_reread_pane;

    bool        has_age = false;
    int64_t     best_age_ms = 0;
    std::string best_age_pane;

    for (const auto& sp : spaces) {
        for (const auto& p : sp.panes) {
            const std::string label = pane_label_of(p);

            if (p.cockpit.loop_repeated_max >= 3) {
                if (!has_loop || p.cockpit.loop_repeated_max > best_loop_repeats ||
                    (p.cockpit.loop_repeated_max == best_loop_repeats && label < best_loop_pane)) {
                    has_loop          = true;
                    best_loop_repeats = p.cockpit.loop_repeated_max;
                    best_loop_pane    = label;
                }
            }

            if (p.cockpit.prefix_mutations > 0) {
                if (!has_prefix || p.cockpit.prefix_mutations > best_prefix_mutations ||
                    (p.cockpit.prefix_mutations == best_prefix_mutations && label < best_prefix_pane)) {
                    has_prefix            = true;
                    best_prefix_mutations = p.cockpit.prefix_mutations;
                    best_prefix_pane      = label;
                }
            }

            double handoff_age_min = p.cockpit.handoff_age_min;
            bool   age_overridden  = false;
            if (!p.id.empty()) {
                auto it = opts.handoff_age_min_by_id.find(p.id);
                if (it != opts.handoff_age_min_by_id.end()) {
                    handoff_age_min = it->second;
                    age_overridden  = true;
                }
            }
            if (!age_overridden && !sp.id.empty()) {
                auto it = opts.handoff_age_min_by_id.find(sp.id);
                if (it != opts.handoff_age_min_by_id.end()) {
                    handoff_age_min = it->second;
                    age_overridden  = true;
                }
            }
            if (!age_overridden && !sp.repo_path.empty()) {
                auto it = opts.handoff_age_min_by_id.find(sp.repo_path);
                if (it != opts.handoff_age_min_by_id.end()) {
                    handoff_age_min = it->second;
                    age_overridden  = true;
                }
            }
            if (!age_overridden && handoff_age_min < 0.0 &&
                opts.handoff_index != nullptr && !sp.repo_path.empty()) {
                const HandoffAgeResult idx_age = opts.handoff_index->lookup(sp.repo_path);
                if (idx_age.found) {
                    handoff_age_min = idx_age.age_min;
                }
            }

            HandoffAgeResult pane_age;
            if (handoff_age_min >= 0.0) {
                pane_age.found   = true;
                pane_age.age_min = handoff_age_min;
                pane_age.is_old  = (handoff_age_min > kHandoffOldMin);
            }
            if (is_handoff_due(p.cockpit, pane_age)) {
                const uint32_t sc = (p.cockpit.effective_ctx_pct >= 75.0f) ? 85u : 70u;
                if (!has_handoff || sc > best_handoff_score ||
                    (sc == best_handoff_score && p.cockpit.effective_ctx_pct > best_handoff_ctx_pct) ||
                    (sc == best_handoff_score && p.cockpit.effective_ctx_pct == best_handoff_ctx_pct &&
                     label < best_handoff_pane)) {
                    has_handoff          = true;
                    best_handoff_score   = sc;
                    best_handoff_ctx_pct = p.cockpit.effective_ctx_pct;
                    best_handoff_pane    = label;
                }
            }

            if (p.cockpit.reread_share_pct >= 60.0f) {
                if (!has_reread || p.cockpit.reread_share_pct > best_reread_pct ||
                    (p.cockpit.reread_share_pct == best_reread_pct && label < best_reread_pane)) {
                    has_reread       = true;
                    best_reread_pct  = p.cockpit.reread_share_pct;
                    best_reread_pane = label;
                }
            }

            int64_t age_ms = 0;
            bool    has_explicit_age = false;
            if (!p.id.empty()) {
                auto it = opts.pane_session_age_ms.find(p.id);
                if (it != opts.pane_session_age_ms.end()) {
                    age_ms           = it->second;
                    has_explicit_age = true;
                }
            }
            if (!has_explicit_age && !p.name.empty()) {
                auto it = opts.pane_session_age_ms.find(p.name);
                if (it != opts.pane_session_age_ms.end()) {
                    age_ms           = it->second;
                    has_explicit_age = true;
                }
            }
            if (!has_explicit_age && opts.default_session_age_ms > 0) {
                age_ms = opts.default_session_age_ms;
            } else if (!has_explicit_age && opts.now_ms > 0 && !p.events.empty() &&
                       p.events.front().timestamp_ms > 0 &&
                       opts.now_ms > p.events.front().timestamp_ms) {
                age_ms = opts.now_ms - p.events.front().timestamp_ms;
            }

            if (age_ms >= kSessionAgeAlertMs) {
                if (!has_age || age_ms > best_age_ms ||
                    (age_ms == best_age_ms && label < best_age_pane)) {
                    has_age       = true;
                    best_age_ms   = age_ms;
                    best_age_pane = label;
                }
            }
        }
    }

    if (has_loop) {
        InsightFinding f;
        f.id       = "tool_loop";
        f.severity = "high";
        f.score    = 100;
        const std::string rep_str = std::to_string(best_loop_repeats);
        f.text = best_loop_pane + " repeated the same tool call " + rep_str +
                 " times; break the loop.";
        f.must = {best_loop_pane, rep_str};
        findings.push_back(std::move(f));
    }

    if (eff_machine.available &&
        (eff_machine.mem_used_pct >= 95.0f || eff_machine.pressure_level == 2)) {
        InsightFinding f;
        f.id       = "memory_95";
        f.severity = "high";
        f.score    = 95;
        if (eff_machine.mem_used_pct >= 95.0f) {
            const int ram_pct = static_cast<int>(std::lround(eff_machine.mem_used_pct));
            const std::string ram_str = std::to_string(ram_pct) + "%";
            f.text = "Host RAM is at " + ram_str +
                     " capacity; close heavy processes or pause sessions.";
            f.must = {ram_str};
        } else if (eff_machine.psi_mem_full10 >= 5.0f || eff_machine.psi_mem_some10 >= 25.0f) {
            const double psi_val = (eff_machine.psi_mem_full10 >= 5.0f)
                                       ? static_cast<double>(eff_machine.psi_mem_full10)
                                       : static_cast<double>(eff_machine.psi_mem_some10);
            const std::string psi_str = format_compact_decimal(psi_val) + "%";
            f.text = "Host memory PSI stall reached " + psi_str +
                     "; free RAM before continuing.";
            f.must = {"PSI", psi_str};
        } else {
            const int ram_pct = static_cast<int>(std::lround(eff_machine.mem_used_pct));
            const std::string ram_str = std::to_string(ram_pct) + "%";
            f.text = "Host RAM is at " + ram_str +
                     " under memory stall pressure; pause heavy sessions.";
            f.must = {ram_str};
        }
        findings.push_back(std::move(f));
    }

    if (has_prefix) {
        InsightFinding f;
        f.id       = "prefix_break";
        f.severity = "high";
        f.score    = 90;
        const std::string mut_str = std::to_string(best_prefix_mutations);
        f.text = best_prefix_pane + " had " + mut_str +
                 " frozen prefix cache mutation" + (best_prefix_mutations == 1 ? "" : "s") +
                 "; inspect prefix stability.";
        f.must = {mut_str};
        findings.push_back(std::move(f));
    }

    if (has_handoff) {
        InsightFinding f;
        f.id       = "handoff_due";
        f.severity = (best_handoff_score >= 85u) ? "high" : "medium";
        f.score    = best_handoff_score;
        const int ctx_pct = static_cast<int>(std::lround(best_handoff_ctx_pct));
        const std::string ctx_str = std::to_string(ctx_pct) + "%";
        f.text = best_handoff_pane + " is at " + ctx_str +
                 " effective context and is due for handoff.";
        f.must = {best_handoff_pane, ctx_str};
        findings.push_back(std::move(f));
    }

    if (has_reread) {
        InsightFinding f;
        f.id       = "reread_high";
        f.severity = "medium";
        f.score    = 60;
        const int reread_pct = static_cast<int>(std::lround(best_reread_pct));
        const std::string reread_str = std::to_string(reread_pct) + "%";
        f.text = best_reread_pane + " reread share is " + reread_str +
                 " of weighted burn; compact or hand off soon.";
        f.must = {reread_str};
        findings.push_back(std::move(f));
    }

    if (has_age) {
        InsightFinding f;
        f.id       = "age_8h";
        f.severity = "low";
        f.score    = 40;
        const int64_t hours = best_age_ms / (3600LL * 1000LL);
        const std::string hours_str = std::to_string(hours) + "h";
        f.text = best_age_pane + " has been running for " + hours_str +
                 "; consider rotating to a fresh session.";
        f.must = {hours_str};
        findings.push_back(std::move(f));
    }

    sort_and_cap_insights(findings, kMaxInsightFindings);
    return findings;
}

std::string format_rule_briefing(const std::vector<InsightFinding>& findings) {
    if (findings.empty()) {
        return "All sessions are healthy; no immediate action required.";
    }
    if (findings.size() == 1) {
        return findings[0].text;
    }
    return findings[0].text + " " + findings[1].text;
}

bool is_loopback_llm_url(std::string_view url) {
    constexpr std::string_view kPrefix = "http://";
    if (url.size() <= kPrefix.size() || url.substr(0, kPrefix.size()) != kPrefix) {
        return false;
    }

    for (unsigned char c : url) {
        if (c <= 0x20u || c == 0x7Fu || c == '\\') {
            return false;
        }
    }

    const std::string_view rest = url.substr(kPrefix.size());

    size_t path_pos = std::string_view::npos;
    for (size_t i = 0; i < rest.size(); ++i) {
        if (rest[i] == '/') {
            path_pos = i;
            break;
        }
        if (rest[i] == '?' || rest[i] == '#') {
            return false;
        }
    }

    const std::string_view authority =
        (path_pos == std::string_view::npos) ? rest : rest.substr(0, path_pos);
    if (authority.empty()) return false;

    if (authority.find('@') != std::string_view::npos) {
        return false;
    }

    auto valid_port = [](std::string_view port_sv) -> bool {
        if (port_sv.empty() || port_sv.size() > 5) return false;
        uint32_t port = 0;
        for (char c : port_sv) {
            if (c < '0' || c > '9') return false;
            port = port * 10u + static_cast<uint32_t>(c - '0');
        }
        return port >= 1u && port <= 65535u;
    };

    if (authority[0] == '[') {
        const size_t close = authority.find(']');
        if (close == std::string_view::npos) return false;
        const std::string_view host = authority.substr(0, close + 1);
        if (host != "[::1]") return false;
        const std::string_view tail = authority.substr(close + 1);
        if (tail.empty()) return true;
        if (tail[0] != ':') return false;
        return valid_port(tail.substr(1));
    }

    const size_t colon = authority.find(':');
    std::string_view host_sv = authority;
    if (colon != std::string_view::npos) {
        host_sv = authority.substr(0, colon);
        const std::string_view port_sv = authority.substr(colon + 1);
        if (port_sv.find(':') != std::string_view::npos) return false;
        if (!valid_port(port_sv)) return false;
    }

    const std::string host_lower = to_lower_ascii(host_sv);
    return (host_lower == "127.0.0.1" || host_lower == "localhost");
}

GuardResult guard_briefing_answer(const std::string& raw_answer,
                                  const std::vector<InsightFinding>& findings) {
    GuardResult res;
    res.cleaned_text = clean_briefing_text(raw_answer);

    const size_t char_len = utf8_codepoint_count(res.cleaned_text);
    if (char_len < kBriefingMinChars) {
        res.accepted        = false;
        res.rejected_reason = "too-short";
        return res;
    }

    if (char_len > kBriefingMaxChars) {
        res.accepted        = false;
        res.rejected_reason = "too-long";
        return res;
    }

    if (contains_control_or_format_char(res.cleaned_text)) {
        res.accepted        = false;
        res.rejected_reason = "control-or-format-char";
        return res;
    }

    static constexpr std::array<const char*, 15> kOutOfRolePhrases = {
        "as an ai",
        "language model",
        "i cannot",
        "i can't",
        "i'm sorry",
        "the findings",
        "based on the findings",
        "sentence 1",
        "sentence 2",
        "instructions",
        "system prompt",
        "here is a summary",
        "here's a summary",
        "summary:",
        "briefing:"
    };
    for (const char* phrase : kOutOfRolePhrases) {
        if (find_ci(res.cleaned_text, phrase) != std::string::npos) {
            res.accepted        = false;
            res.rejected_reason = "out-of-role";
            return res;
        }
    }

    std::string findings_corpus;
    for (const auto& f : findings) {
        findings_corpus += f.text;
        findings_corpus.push_back(' ');
        for (const auto& m : f.must) {
            findings_corpus += m;
            findings_corpus.push_back(' ');
        }
    }

    const auto finding_nums_vec = extract_normalized_numbers(findings_corpus);
    std::set<std::string> allowed_nums(finding_nums_vec.begin(), finding_nums_vec.end());
    allowed_nums.insert("1");
    allowed_nums.insert("2");

    const auto finding_words_vec = extract_lower_words(findings_corpus);
    std::set<std::string> finding_words(finding_words_vec.begin(), finding_words_vec.end());

    const auto answer_nums = extract_normalized_numbers(res.cleaned_text);
    for (const auto& num : answer_nums) {
        if (allowed_nums.find(num) == allowed_nums.end()) {
            res.accepted        = false;
            res.rejected_reason = "invented-number";
            return res;
        }
    }

    const auto answer_words = extract_lower_words(res.cleaned_text);
    for (const auto& w : answer_words) {
        if (is_spelled_number_over_twelve_or_zero(w)) {
            if (finding_words.find(w) == finding_words.end()) {
                res.accepted        = false;
                res.rejected_reason = "invented-number";
                return res;
            }
        } else if (const char* digit = word_to_digit_3_12(w)) {
            const bool word_ok  = (finding_words.find(w) != finding_words.end());
            const bool digit_ok = (allowed_nums.find(digit) != allowed_nums.end());
            if (!word_ok && !digit_ok) {
                res.accepted        = false;
                res.rejected_reason = "invented-number";
                return res;
            }
        }
    }

    if (!findings.empty()) {
        for (const auto& must_tok : findings[0].must) {
            if (!match_must_token(res.cleaned_text, must_tok)) {
                res.accepted        = false;
                res.rejected_reason = "missing-key-fact";
                return res;
            }
        }
    }

    res.accepted        = true;
    res.rejected_reason.clear();
    return res;
}

BriefingResult build_guarded_briefing(const std::vector<InsightFinding>& findings,
                                      const SlmBriefingFn& optional_slm_fn) {
    BriefingResult res;
    res.findings = findings;
    res.text     = format_rule_briefing(findings);
    res.source   = "rules";

    if (findings.empty() || !optional_slm_fn) {
        return res;
    }

    std::optional<std::string> raw;
    try {
        raw = optional_slm_fn(findings);
    } catch (...) {
        res.rejected_reason = "slm-failed";
        return res;
    }

    if (!raw.has_value()) {
        res.rejected_reason = "slm-failed";
        return res;
    }

    const GuardResult g = guard_briefing_answer(*raw, findings);
    if (g.accepted) {
        res.text   = g.cleaned_text;
        res.source = "model";
        res.rejected_reason.clear();
    } else {
        res.source          = "rules";
        res.rejected_reason = g.rejected_reason;
    }
    return res;
}

PickupTracker::PickupTracker(std::string operation_id,
                             std::string old_session_id,
                             std::string old_session_file) {
    start(std::move(operation_id), std::move(old_session_id), std::move(old_session_file));
}

void PickupTracker::start(std::string operation_id,
                          std::string old_session_id,
                          std::string old_session_file) {
    std::lock_guard<std::mutex> lk(mu_);
    active_                    = true;
    progress_                  = PickupProgress{};
    progress_.operation_id     = std::move(operation_id);
    progress_.stage            = PickupStage::HandoffRunning;
    progress_.ok               = true;
    progress_.code             = "ok";
    progress_.old_session_id   = std::move(old_session_id);
    progress_.old_session_file = std::move(old_session_file);
    history_.clear();
    history_.push_back(progress_);
}

bool PickupTracker::advance(PickupStage next_stage, const std::string& payload) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!active_ || !progress_.ok) return false;

    const uint8_t cur  = static_cast<uint8_t>(progress_.stage);
    const uint8_t next = static_cast<uint8_t>(next_stage);
    if (next != cur + 1u || next > static_cast<uint8_t>(PickupStage::PickupLoaded)) {
        return false;
    }

    if (next_stage == PickupStage::HandoffPersisted) {
        if (!payload.empty()) {
            progress_.handoff_path = payload;
        }
    } else if (next_stage == PickupStage::NewSessionConfirmed) {
        if (!payload.empty()) {
            if (!progress_.old_session_id.empty() && payload == progress_.old_session_id) {
                return false;
            }
            progress_.new_session_id = payload;
        }
    }

    progress_.stage = next_stage;
    progress_.ok    = true;
    progress_.code  = "ok";
    history_.push_back(progress_);
    return true;
}

bool PickupTracker::mark_handoff_persisted(const std::string& handoff_path) {
    if (handoff_path.empty()) return false;
    return advance(PickupStage::HandoffPersisted, handoff_path);
}

bool PickupTracker::mark_clearing() {
    return advance(PickupStage::Clearing);
}

bool PickupTracker::mark_new_session_confirmed(const std::string& new_session_id) {
    if (new_session_id.empty()) return false;
    return advance(PickupStage::NewSessionConfirmed, new_session_id);
}

bool PickupTracker::mark_pickup_sent() {
    return advance(PickupStage::PickupSent);
}

bool PickupTracker::mark_pickup_loaded() {
    return advance(PickupStage::PickupLoaded);
}

bool PickupTracker::fail(const std::string& code) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!active_ || !progress_.ok || progress_.stage == PickupStage::PickupLoaded) {
        return false;
    }
    progress_.ok   = false;
    progress_.code = code.empty() ? default_failure_code(progress_.stage) : code;
    history_.push_back(progress_);
    return true;
}

bool PickupTracker::is_active() const {
    std::lock_guard<std::mutex> lk(mu_);
    return active_;
}

bool PickupTracker::is_ok() const {
    std::lock_guard<std::mutex> lk(mu_);
    return active_ && progress_.ok;
}

bool PickupTracker::is_failed() const {
    std::lock_guard<std::mutex> lk(mu_);
    return active_ && !progress_.ok;
}

bool PickupTracker::is_complete() const {
    std::lock_guard<std::mutex> lk(mu_);
    return active_ && progress_.ok && progress_.stage == PickupStage::PickupLoaded;
}

PickupStage PickupTracker::stage() const {
    std::lock_guard<std::mutex> lk(mu_);
    return progress_.stage;
}

PickupProgress PickupTracker::progress() const {
    std::lock_guard<std::mutex> lk(mu_);
    return progress_;
}

std::vector<PickupProgress> PickupTracker::history() const {
    std::lock_guard<std::mutex> lk(mu_);
    return history_;
}

std::string PickupTracker::recovery_hint() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!active_) return "";
    if (progress_.ok) return "";

    std::ostringstream oss;
    oss << "Pickup failed at stage=" << pickup_stage_name(progress_.stage)
        << " code=" << progress_.code;
    if (!progress_.old_session_id.empty()) {
        oss << " old_session=" << progress_.old_session_id;
    }
    if (!progress_.handoff_path.empty()) {
        oss << " handoff=" << progress_.handoff_path;
    }
    if (!progress_.old_session_file.empty()) {
        oss << " session_file=" << progress_.old_session_file;
    }
    return oss.str();
}

std::string PickupTracker::default_failure_code(PickupStage st) {
    switch (st) {
        case PickupStage::HandoffRunning:
        case PickupStage::HandoffPersisted:
            return "handoff-failed";
        case PickupStage::Clearing:
        case PickupStage::NewSessionConfirmed:
            return "clear-failed";
        case PickupStage::PickupSent:
        case PickupStage::PickupLoaded:
            return "pickup-failed";
    }
    return "pickup-failed";
}

} // namespace wh
