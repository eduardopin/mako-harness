#include "harness/collie_spaces_adapter.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace wh {

namespace collie_detail {

namespace {

// Decode one UTF-8 codepoint starting at s[pos], advancing pos.
// Returns U+FFFD on invalid byte sequences.
uint32_t next_utf8_cp(const std::string& s, size_t& pos) {
    unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80u) {
        ++pos;
        return b0;
    }
    if ((b0 & 0xE0u) == 0xC0u && pos + 1 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        if ((b1 & 0xC0u) == 0x80u) {
            pos += 2;
            return ((uint32_t(b0 & 0x1Fu) << 6) | uint32_t(b1 & 0x3Fu));
        }
    } else if ((b0 & 0xF0u) == 0xE0u && pos + 2 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            pos += 3;
            return ((uint32_t(b0 & 0x0Fu) << 12) | (uint32_t(b1 & 0x3Fu) << 6) | uint32_t(b2 & 0x3Fu));
        }
    } else if ((b0 & 0xF8u) == 0xF0u && pos + 3 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
            pos += 4;
            return ((uint32_t(b0 & 0x07u) << 18) | (uint32_t(b1 & 0x3Fu) << 12) |
                    (uint32_t(b2 & 0x3Fu) << 6) | uint32_t(b3 & 0x3Fu));
        }
    }
    ++pos;
    return 0xFFFDu;
}

bool is_forbidden_invisible_cp(uint32_t cp) {
    if (cp == 0x7Fu) return true;
    if (cp >= 0x80u && cp <= 0x9Fu) return true;          // C1 controls
    if (cp == 0x061Cu) return true;                       // Arabic letter mark
    if (cp >= 0x200Bu && cp <= 0x200Fu) return true;      // ZWSP..RLM
    if (cp >= 0x202Au && cp <= 0x202Eu) return true;      // Bidi overrides
    if (cp == 0x2060u) return true;                       // Word joiner
    if (cp >= 0x2066u && cp <= 0x2069u) return true;      // Bidi isolates
    if (cp == 0xFEFFu) return true;                       // BOM
    if (cp >= 0xE0000u && cp <= 0xE007Fu) return true;    // Unicode tags
    return false;
}

} // namespace

std::string utf8_truncate(const std::string& s, size_t max_bytes, bool with_ellipsis) {
    if (s.size() <= max_bytes) return s;
    if (max_bytes == 0) return "";
    size_t cut = max_bytes;
    std::string suffix;
    if (with_ellipsis && max_bytes >= 3) {
        cut = max_bytes - 3;
        suffix = "\xE2\x80\xA6"; // U+2026 '…' (3 bytes UTF-8 per WIRE.md §6)
    }
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return s.substr(0, cut) + suffix;
}

std::string utf8_truncate_chars(const std::string& s, size_t max_chars, bool with_ellipsis) {
    if (max_chars == 0) return "";
    size_t total_cp = 0;
    size_t pos = 0;
    while (pos < s.size()) {
        (void)next_utf8_cp(s, pos);
        ++total_cp;
    }
    if (total_cp <= max_chars) return s;

    const size_t keep = (with_ellipsis && max_chars >= 1) ? (max_chars - 1) : max_chars;
    pos = 0;
    size_t taken = 0;
    while (pos < s.size() && taken < keep) {
        (void)next_utf8_cp(s, pos);
        ++taken;
    }
    return s.substr(0, pos) + (with_ellipsis ? "\xE2\x80\xA6" : "");
}

std::string sanitize_multiline(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    size_t pos = 0;
    while (pos < s.size()) {
        size_t start = pos;
        uint32_t cp = next_utf8_cp(s, pos);
        if (cp < 0x20u) {
            if (cp == '\n' || cp == '\t') {
                out.push_back(static_cast<char>(cp));
            }
            continue;
        }
        if (is_forbidden_invisible_cp(cp)) continue;
        out.append(s, start, pos - start);
    }
    return out;
}

std::string sanitize_singleline(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prev_space = false;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t start = pos;
        uint32_t cp = next_utf8_cp(s, pos);
        if (cp == '\r' || cp == '\n' || cp == '\t' || cp == ' ') {
            if (!out.empty() && !prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
            continue;
        }
        if (cp < 0x20u || is_forbidden_invisible_cp(cp)) continue;
        out.append(s, start, pos - start);
        prev_space = false;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

int clamp_pct(float v) {
    if (!std::isfinite(v)) return 0;
    long r = std::lround(static_cast<double>(v));
    if (r < 0) return 0;
    if (r > 100) return 100;
    return static_cast<int>(r);
}

bool has_markdown_syntax(const std::string& text) {
    if (text.find("```") != std::string::npos) return true;
    if (text.find("**") != std::string::npos)  return true;
    if (text.find('[') != std::string::npos)   return true;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t line_start = pos;
        while (line_start < text.size() && text[line_start] == ' ') ++line_start;
        if (line_start < text.size()) {
            if (text[line_start] == '#') {
                size_t h = line_start;
                while (h < text.size() && text[h] == '#' && (h - line_start) < 6) ++h;
                if (h < text.size() && text[h] == ' ') return true;
            }
            if (text[line_start] == '-' && line_start + 1 < text.size() && text[line_start + 1] == ' ') {
                return true;
            }
        }
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return false;
}

} // namespace collie_detail

namespace {

bool is_valid_code_lang(const std::string& lang) {
    if (lang.empty() || lang.size() > 24u) return false;
    for (unsigned char c : lang) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '+' ||
                        c == '#' || c == '.' || c == '-';
        if (!ok) return false;
    }
    return true;
}

bool is_valid_link_href(const std::string& href) {
    if (href.size() < 9u || href.size() > 2048u) return false;
    if (href.compare(0, 8, "https://") != 0) return false;
    // Must have host, no userinfo (@ before first /), no space/control
    size_t slash = href.find('/', 8);
    std::string authority = (slash == std::string::npos) ? href.substr(8) : href.substr(8, slash - 8);
    if (authority.empty() || authority.find('@') != std::string::npos) return false;
    for (unsigned char c : href) {
        if (c <= 0x20u || c == 0x7Fu) return false;
    }
    return true;
}

bool is_absolute_cwd(const std::string& cwd) {
    return !cwd.empty() && cwd[0] == '/' && cwd.size() <= 4096u;
}

std::string wire_pane_state(const PaneSession& p, bool has_open_asks) {
    if (has_open_asks) return "waiting";
    switch (p.state) {
        case PaneState::Working: return "working";
        case PaneState::Waiting:
        case PaneState::Blocked: return "waiting";
        case PaneState::Idle:
        case PaneState::Done:
        default:                 return "idle";
    }
}

std::string map_state_event_str(const std::string& s) {
    if (s == "working") return "working";
    if (s == "waiting" || s == "blocked") return "waiting";
    return "idle";
}

Json build_ask_json(const PaneAsk& a, bool allow_always_enabled) {
    const std::string eff_kind =
        (a.kind == "permission" || a.kind == "choice" || a.kind == "text" || a.kind == "form")
            ? a.kind
            : "choice";

    const std::string raw_title = a.title.empty() ? "Action required" : a.title;
    const std::string clean_title = collie_detail::utf8_truncate(
        collie_detail::sanitize_singleline(raw_title), 256, true);

    std::string clean_reason;
    bool reason_cleaned = false;
    if (!a.body.empty()) {
        clean_reason = collie_detail::utf8_truncate(
            collie_detail::sanitize_multiline(a.body), 2048, true);
        reason_cleaned = (clean_reason != a.body);
    }

    std::string clean_tool_summary;
    bool tool_summary_cleaned = false;
    if (!a.tool_name.empty()) {
        clean_tool_summary = collie_detail::utf8_truncate(
            collie_detail::sanitize_multiline(a.tool_summary), 1024, true);
        tool_summary_cleaned = (clean_tool_summary != a.tool_summary);
    }

    const bool is_cleaned =
        a.cleaned || (clean_title != raw_title) || reason_cleaned || tool_summary_cleaned;
    const bool eff_allow_always = allow_always_enabled && !(eff_kind == "permission" && is_cleaned);

    Json aj = Json::object();
    aj["id"]         = a.id;
    aj["kind"]       = eff_kind;
    aj["toolCallId"] = a.tool_call_id.empty() ? a.id : a.tool_call_id;
    aj["revision"]   = a.revision > 0 ? a.revision : 1u;
    aj["title"]      = clean_title;
    aj["itemId"]     = a.item_id.empty() ? ("item-" + a.id) : a.item_id;
    if (eff_kind == "permission" && is_cleaned) {
        aj["cleaned"] = true;
    }

    if (!clean_reason.empty()) {
        aj["reason"] = std::move(clean_reason);
    }

    Json opts = Json::array();
    if (eff_kind == "permission") {
        size_t added = 0;
        for (const auto& o : a.structured_options) {
            if (added >= 6u) break;
            if (!eff_allow_always && o.effect == "allow-always") continue;
            std::string lbl = collie_detail::utf8_truncate(
                collie_detail::sanitize_singleline(o.label), 128, true);
            if (lbl.empty() || !is_valid_wire_id(o.id)) continue;
            Json oj = Json::object();
            oj["id"]     = o.id;
            oj["label"]  = std::move(lbl);
            oj["effect"] = o.effect.empty() ? "deny" : o.effect;
            opts.push(std::move(oj));
            ++added;
        }
    } else if (eff_kind == "choice") {
        size_t added = 0;
        for (const auto& o : a.structured_options) {
            if (added >= 8u) break;
            std::string lbl = collie_detail::utf8_truncate(
                collie_detail::sanitize_singleline(o.label), 128, true);
            if (lbl.empty() || !is_valid_wire_id(o.id)) continue;
            Json oj = Json::object();
            oj["id"]    = o.id;
            oj["label"] = std::move(lbl);
            opts.push(std::move(oj));
            ++added;
        }
        if (a.multiple) aj["multiple"] = true;
    } else if (eff_kind == "text") {
        if (!a.placeholder.empty()) {
            std::string ph = collie_detail::utf8_truncate_chars(
                collie_detail::sanitize_singleline(a.placeholder), 60, true);
            if (!ph.empty()) aj["placeholder"] = std::move(ph);
        }
        if (a.max_length >= 1 && a.max_length <= 2000) {
            aj["maxLength"] = a.max_length;
        }
    } else if (eff_kind == "form") {
        Json flds = Json::array();
        size_t fcount = 0;
        for (const auto& f : a.fields) {
            if (fcount >= 6u) break;
            if (!is_valid_wire_id(f.id)) continue;
            Json fj = Json::object();
            fj["id"] = f.id;
            std::string flbl = collie_detail::utf8_truncate(
                collie_detail::sanitize_singleline(f.label), 128, true);
            fj["label"] = flbl.empty() ? f.id : flbl;
            fj["kind"]  = (f.kind == "choice" || f.kind == "toggle") ? f.kind : "text";
            if (f.required) fj["required"] = true;
            if (f.kind == "text" && f.max_length >= 1 && f.max_length <= 2000) {
                fj["maxLength"] = f.max_length;
            }
            if (f.kind == "choice") {
                Json fopts = Json::array();
                size_t ocount = 0;
                for (const auto& fo : f.options) {
                    if (ocount >= 8u) break;
                    std::string olbl = collie_detail::utf8_truncate(
                        collie_detail::sanitize_singleline(fo.label), 128, true);
                    if (olbl.empty() || !is_valid_wire_id(fo.id)) continue;
                    Json foj = Json::object();
                    foj["id"]    = fo.id;
                    foj["label"] = std::move(olbl);
                    fopts.push(std::move(foj));
                    ++ocount;
                }
                fj["options"] = std::move(fopts);
            }
            flds.push(std::move(fj));
            ++fcount;
        }
        aj["fields"] = std::move(flds);
    }
    aj["options"] = std::move(opts);

    if (!a.tool_name.empty()) {
        Json tj = Json::object();
        tj["kind"]    = "other";
        tj["name"]    = collie_detail::utf8_truncate(collie_detail::sanitize_singleline(a.tool_name), 128, true);
        tj["summary"] = clean_tool_summary;
        if (!a.tool_output.empty()) {
            tj["output"] = collie_detail::utf8_truncate(collie_detail::sanitize_multiline(a.tool_output), 16384, true);
        }
        aj["tool"] = std::move(tj);
    }

    if (!a.push_title.empty() || !a.push_line.empty()) {
        Json pj = Json::object();
        std::string pt = collie_detail::utf8_truncate_chars(collie_detail::sanitize_singleline(a.push_title), 60, true);
        std::string pl = collie_detail::utf8_truncate_chars(collie_detail::sanitize_singleline(a.push_line), 120, true);
        if (!pt.empty()) pj["title"] = std::move(pt);
        if (!pl.empty()) pj["line"]  = std::move(pl);
        if (pj.has("title") || pj.has("line")) aj["push"] = std::move(pj);
    }

    if (a.expires_at_ms > 0) {
        aj["expiresAt"] = format_iso8601_utc(a.expires_at_ms);
    }

    return aj;
}

Json build_outcome_json(const AskOutcome& o) {
    Json j = Json::object();
    j["decidedBy"] = o.decided_by.empty() ? "program" : o.decided_by;
    j["decidedAt"] = format_iso8601_utc(o.decided_at_ms);
    if (!o.option_id.empty()) j["optionId"] = o.option_id;
    if (!o.effect.empty())    j["effect"]   = o.effect;
    return j;
}

bool is_item_event_kind(const std::string& k) {
    return k == "user" || k == "reply" || k == "markdown" || k == "thinking" ||
           k == "notice" || k == "code" || k == "link" || k == "tool";
}

Json build_item_json(const PaneEvent& e, bool& valid_out) {
    valid_out = true;
    Json item = Json::object();
    const std::string iid = e.item_id.empty() ? ("ev-" + std::to_string(e.seq)) : e.item_id;
    item["id"] = iid;
    item["ts"] = format_iso8601_utc(e.timestamp_ms);

    if (e.kind == "tool") {
        item["kind"] = "tool";
        Json tc = Json::object();
        tc["kind"]    = "other";
        tc["name"]    = collie_detail::utf8_truncate(
            collie_detail::sanitize_singleline(e.tool_name.empty() ? "tool" : e.tool_name), 128, true);
        tc["summary"] = collie_detail::utf8_truncate(
            collie_detail::sanitize_multiline(e.tool_summary.empty() ? e.text : e.tool_summary), 1024, true);
        if (!e.tool_output.empty()) {
            tc["output"] = collie_detail::utf8_truncate(
                collie_detail::sanitize_multiline(e.tool_output), 16384, true);
        }
        item["tool"] = std::move(tc);
        const std::string st = (e.tool_status == "running" || e.tool_status == "done" ||
                                e.tool_status == "failed" || e.tool_status == "denied")
                                   ? e.tool_status
                                   : "done";
        item["status"] = st;
        return item;
    }

    if (e.kind == "code") {
        item["kind"] = "code";
        item["text"] = collie_detail::utf8_truncate(collie_detail::sanitize_multiline(e.text), 32768u, true);
        if (is_valid_code_lang(e.lang)) {
            item["lang"] = e.lang;
        }
        return item;
    }

    if (e.kind == "link") {
        if (!is_valid_link_href(e.href)) {
            valid_out = false;
            return Json::object();
        }
        item["kind"] = "link";
        item["href"] = e.href;
        if (!e.label.empty()) {
            std::string lbl = collie_detail::utf8_truncate_chars(
                collie_detail::sanitize_singleline(e.label), 120, true);
            if (!lbl.empty()) item["label"] = std::move(lbl);
        }
        return item;
    }

    std::string clean_text = collie_detail::sanitize_multiline(e.text);
    std::string item_kind;
    if (e.kind == "user") {
        item_kind = "user";
    } else if (e.kind == "reply") {
        item_kind = collie_detail::has_markdown_syntax(clean_text) ? "markdown" : "reply";
    } else if (e.kind == "markdown") {
        item_kind = "markdown";
    } else if (e.kind == "thinking") {
        item_kind = "thinking";
    } else {
        item_kind = "notice";
    }

    const size_t max_bytes = (item_kind == "markdown") ? 32768u : 65536u;
    item["kind"] = item_kind;
    item["text"] = collie_detail::utf8_truncate(clean_text, max_bytes, true);
    if (item_kind == "user" && !e.request_id.empty() && is_valid_wire_id(e.request_id)) {
        item["requestId"] = e.request_id;
    }
    if ((item_kind == "reply" || item_kind == "markdown" || item_kind == "thinking" || item_kind == "notice") &&
        e.partial) {
        item["partial"] = true;
    }
    return item;
}

std::vector<PaneEvent> collect_deduped_items_in_order(const std::vector<PaneEvent>& events) {
    // Latest version of each unique item_id in order of FIRST appearance (WIRE.md §7.2)
    std::vector<std::string> order;
    std::map<std::string, PaneEvent> latest;
    std::set<std::string> removed;
    for (const auto& ev : events) {
        if (ev.kind == "remove") {
            const std::string rid = ev.item_id.empty() ? ev.text : ev.item_id;
            if (!rid.empty()) {
                removed.insert(rid);
                latest.erase(rid);
            }
            continue;
        }
        if (!is_item_event_kind(ev.kind)) continue;
        const std::string iid = ev.item_id.empty() ? ("ev-" + std::to_string(ev.seq)) : ev.item_id;
        removed.erase(iid);
        if (latest.find(iid) == latest.end()) {
            order.push_back(iid);
        }
        latest[iid] = ev;
    }
    std::vector<PaneEvent> out;
    out.reserve(latest.size());
    for (const auto& iid : order) {
        auto it = latest.find(iid);
        if (it != latest.end() && removed.find(iid) == removed.end()) {
            out.push_back(it->second);
        }
    }
    return out;
}

bool check_turn_or_ask_stale(const PaneSession& ps,
                             const std::string& turn_id,
                             const std::string& ask_id,
                             int& err_status,
                             Json& err_body) {
    if (turn_id.empty() && ask_id.empty()) return true;

    std::vector<std::string> open_ids;
    for (const auto& a : ps.open_asks) {
        if (!a.resolved) open_ids.push_back(a.id);
    }

    bool ok = true;
    if (!turn_id.empty()) {
        const std::string cur_turn = ps.turn_id.empty() ? "turn-1" : ps.turn_id;
        if (turn_id != cur_turn) ok = false;
    }
    if (!ask_id.empty()) {
        if (std::find(open_ids.begin(), open_ids.end(), ask_id) == open_ids.end()) ok = false;
    }
    if (ok) return true;

    err_status = 409;
    err_body = Json::object();
    err_body["code"]   = "stale";
    err_body["turnId"] = ps.turn_id.empty() ? "turn-1" : ps.turn_id;
    Json ask_arr = Json::array();
    for (const auto& aid : open_ids) ask_arr.push(Json(aid));
    err_body["askIds"] = std::move(ask_arr);
    return false;
}

bool parse_history_offset_cursor(const std::string& cursor, size_t& offset_out) {
    offset_out = 0;
    if (cursor.empty()) return true;
    if (cursor.size() < 3 || cursor.compare(0, 2, "c:") != 0) return false;
    size_t val = 0;
    for (size_t i = 2; i < cursor.size(); ++i) {
        char c = cursor[i];
        if (c < '0' || c > '9') return false;
        size_t d = static_cast<size_t>(c - '0');
        if (val > (SIZE_MAX - d) / 10u) return false;
        val = val * 10u + d;
    }
    offset_out = val;
    return true;
}

std::string build_pane_title_str(const std::string& clean_space_name, const PaneSession& p) {
    const std::string clean_pane_name = collie_detail::sanitize_singleline(p.name);
    std::string pane_title;
    if (!clean_space_name.empty() && !clean_pane_name.empty()) {
        const std::string prefix = clean_space_name + " / ";
        pane_title = (clean_pane_name.rfind(prefix, 0) == 0)
                         ? clean_pane_name
                         : (prefix + clean_pane_name);
    } else if (!clean_pane_name.empty()) {
        pane_title = clean_pane_name;
    } else if (!clean_space_name.empty()) {
        pane_title = clean_space_name;
    } else {
        pane_title = p.id;
    }
    return collie_detail::utf8_truncate(pane_title, 256, true);
}

std::string build_pane_subtitle_str(const Space& sp, const PaneSession& p, const std::string& harness) {
    const int hit_pct = collie_detail::clamp_pct(p.cockpit.cache_hit_pct);
    std::string profile_or_model = collie_detail::sanitize_singleline(p.cockpit.active_profile_label);
    if (profile_or_model.empty()) profile_or_model = collie_detail::sanitize_singleline(p.model_name);
    if (profile_or_model.empty()) profile_or_model = collie_detail::sanitize_singleline(p.cockpit.model_name);
    if (profile_or_model.empty()) profile_or_model = harness;

    std::string branch_str = collie_detail::sanitize_singleline(p.branch.empty() ? sp.branch : p.branch);
    std::string verdict_str(verdict_name(p.cockpit.verdict));
    std::string hit_str = "Hit " + std::to_string(hit_pct) + "%";

    std::string subtitle;
    auto append_sub = [&](const std::string& part) {
        if (part.empty()) return;
        if (!subtitle.empty()) subtitle += " \xC2\xB7 "; // ' · '
        subtitle += part;
    };
    append_sub(collie_detail::sanitize_singleline(p.title));
    append_sub(profile_or_model);
    append_sub(branch_str);
    append_sub(verdict_str);
    append_sub(hit_str);
    return collie_detail::utf8_truncate_chars(subtitle, 120, true);
}

bool is_known_pane_action(const std::string& action_id) {
    return action_id == "handoff" || action_id == "checkpoint" ||
           action_id == "repo_map" || action_id == "switch_profile" ||
           action_id == "cycle_mode" || action_id == "warpgrid_status";
}

} // namespace

CollieAdapter make_collie_space_adapter(SpaceManager& mgr,
                                        const std::string& host_name,
                                        CollieSpaceHooks hooks) {
    CollieAdapter ad;
    std::string clean_host = collie_detail::utf8_truncate(
        collie_detail::sanitize_singleline(host_name), 64, false);
    ad.host_name      = clean_host.empty() ? "warp-harness" : clean_host;
    ad.supports_steer = hooks.supports_steer;

    auto transport_is_unix = std::make_shared<std::atomic<bool>>(true);
    ad.transport_is_unix   = transport_is_unix;

    ad.get_revision = [&mgr]() -> uint64_t {
        mgr.expire_overdue_asks();
        return mgr.revision();
    };

    ad.build_snapshot_json = [&mgr, transport_is_unix]() -> Json {
        mgr.expire_overdue_asks();
        const bool allow_always = transport_is_unix->load(std::memory_order_acquire);

        // H6: Read spaces, revision, and active_pane_id atomically under SpaceManager's single mutex
        // so ETag never stamps an older snapshot body with a newer revision.
        uint64_t rev = 0;
        std::string active_id;
        auto spaces = mgr.snapshot_spaces_with_rev(rev, &active_id);

        SpacesSummary sum;
        sum.total_spaces = static_cast<uint32_t>(spaces.size());
        for (const auto& sp : spaces) {
            for (const auto& p : sp.panes) {
                ++sum.total_panes;
                if (p.state == PaneState::Working) ++sum.working_panes;
                if (p.state == PaneState::Waiting) ++sum.waiting_panes;
                sum.total_spend_30m += p.cockpit.spend_30m_weighted;
            }
        }

        Json root = Json::object();
        root["rev"] = rev;

        Json workspaces = Json::array();
        Json tabs       = Json::array();
        Json panes      = Json::array();
        Json asks       = Json::array();
        Json starters   = Json::array();

        size_t ws_count = 0;
        size_t tab_count = 0;
        size_t pane_count = 0;
        size_t starter_count = 0;

        for (const auto& sp : spaces) {
            if (ws_count >= 64u) break;
            ++ws_count;

            const std::string clean_space_name = collie_detail::sanitize_singleline(sp.name);
            const std::string bounded_ws_title = collie_detail::utf8_truncate(
                clean_space_name.empty() ? sp.id : clean_space_name, 256, true);
            const std::string clean_space_branch = collie_detail::sanitize_singleline(sp.branch);

            Json ws = Json::object();
            ws["id"]       = sp.id;
            ws["title"]    = bounded_ws_title;
            if (is_absolute_cwd(sp.repo_path)) {
                ws["cwd"] = sp.repo_path;
            }
            ws["path"]     = sp.repo_path;
            ws["branch"]   = collie_detail::utf8_truncate(clean_space_branch, 120, true);
            ws["expanded"] = sp.expanded;
            workspaces.push(std::move(ws));

            if (!sp.tab_closed && tab_count < 256u) {
                ++tab_count;
                std::string tab_title = sp.tab_title.empty()
                                            ? bounded_ws_title
                                            : collie_detail::utf8_truncate(
                                                  collie_detail::sanitize_singleline(sp.tab_title), 256, true);
                Json tb = Json::object();
                tb["id"]          = sp.id + "-main";
                tb["workspaceId"] = sp.id;
                tb["title"]       = tab_title.empty() ? bounded_ws_title : tab_title;
                tabs.push(std::move(tb));
            }

            if (starter_count < 50u) {
                ++starter_count;
                std::string starter_label = collie_detail::utf8_truncate(
                    collie_detail::sanitize_singleline("New pane in " + clean_space_name), 64, true);
                if (starter_label.empty()) starter_label = "New pane";

                Json st = Json::object();
                st["id"]          = "new-" + sp.id;
                st["workspaceId"] = sp.id;
                st["label"]       = starter_label;
                st["title"]       = starter_label;
                starters.push(std::move(st));
            }

            for (const auto& p : sp.panes) {
                if (pane_count >= 256u) break;
                ++pane_count;

                const int ctx_pct = collie_detail::clamp_pct(p.cockpit.effective_ctx_pct);
                const int hit_pct = collie_detail::clamp_pct(p.cockpit.cache_hit_pct);

                const std::string pane_title = build_pane_title_str(clean_space_name, p);
                std::string harness = collie_detail::utf8_truncate(
                    collie_detail::sanitize_singleline(p.agent_kind.empty() ? "warp-harness" : p.agent_kind),
                    64, true);
                if (harness.empty()) harness = "warp-harness";

                const std::string subtitle = build_pane_subtitle_str(sp, p, harness);

                // Open asks (oldest first, max 50 per WIRE.md §6)
                Json pane_open_asks = Json::array();
                size_t open_ask_count = 0;
                for (const auto& a : p.open_asks) {
                    if (a.resolved) continue;
                    if (open_ask_count >= 50u) break;
                    ++open_ask_count;
                    Json aj = build_ask_json(a, allow_always);
                    pane_open_asks.push(aj);
                    aj["paneId"] = p.id;
                    asks.push(std::move(aj));
                }

                const std::string wire_state = wire_pane_state(p, open_ask_count > 0);
                const int64_t last_active = (p.last_active_ms > 0) ? p.last_active_ms : spaces_now_ms();
                const std::string turn_id = p.turn_id.empty() ? "turn-1" : p.turn_id;
                const std::string sess_id = p.session_id.empty() ? p.id : p.session_id;

                const std::string cwd_raw =
                    p.cockpit.cwd.empty() ? sp.repo_path : collie_detail::sanitize_singleline(p.cockpit.cwd);

                Json pj = Json::object();
                pj["id"]           = p.id;
                pj["workspaceId"]  = sp.id;
                pj["tabId"]        = sp.id + "-main";
                pj["title"]        = pane_title;
                pj["harness"]      = harness;
                pj["state"]        = wire_state;
                pj["lastActiveAt"] = last_active;
                pj["turnId"]       = turn_id;
                pj["openAsks"]     = std::move(pane_open_asks);
                if (is_valid_wire_id(sess_id)) {
                    pj["sessionId"] = sess_id;
                }
                if (is_absolute_cwd(cwd_raw)) {
                    pj["cwd"] = cwd_raw;
                }
                if (!subtitle.empty()) {
                    pj["subtitle"] = subtitle;
                }

                // Mobile badge (<= 12 chars)
                Json badge = Json::object();
                if (p.cockpit.verdict == CockpitVerdict::Loop) {
                    badge["text"] = "LOOP!";
                } else if (p.cockpit.verdict == CockpitVerdict::Handoff || p.cockpit.handoff_due) {
                    badge["text"] = "HANDOFF";
                } else {
                    badge["text"] = "CTX " + std::to_string(ctx_pct) + "%";
                }
                pj["badge"] = std::move(badge);

                // Native Collie mobile progress bar (label <= 60 chars)
                Json progress = Json::object();
                progress["kind"]  = "percent";
                progress["value"] = ctx_pct;
                progress["label"] = collie_detail::utf8_truncate_chars(
                    "CTX " + std::to_string(ctx_pct) + "% \xC2\xB7 Hit " + std::to_string(hit_pct) + "%",
                    60, true);
                pj["progress"] = std::move(progress);

                // Primary 4 belt actions (max 4, label <= 16 chars, official icons)
                Json actions = Json::array();
                auto push_action = [&](Json& dst, const char* id, const char* label, const char* icon) {
                    Json a = Json::object();
                    a["id"]    = id;
                    a["label"] = label;
                    a["icon"]  = icon;
                    dst.push(std::move(a));
                };
                push_action(actions, "handoff",        "Compactar",    "refresh");
                push_action(actions, "checkpoint",     "Checkpoint",   "check");
                push_action(actions, "repo_map",       "Repo Map",     "search");
                push_action(actions, "switch_profile", "Trocar Conta", "star");
                pj["actions"] = std::move(actions);

                // Additive MAKO metadata fields (ignored by strict WIRE.md readers per §2 point 8)
                pj["agent"]     = p.agent_kind;
                pj["model"]     = p.model_name;
                pj["branch"]    = p.branch;
                pj["active"]    = (p.id == active_id);
                pj["unread"]    = p.unread_count;
                pj["latestSeq"] = (p.next_event_seq > 1) ? (p.next_event_seq - 1) : 0;

                const float kv_pct =
                    (p.cockpit.kv_usage_pct > 0.0f)
                        ? p.cockpit.kv_usage_pct
                        : ((p.cockpit.kv_blocks_total > 0)
                               ? (100.0f * static_cast<float>(p.cockpit.kv_blocks_used) /
                                  static_cast<float>(p.cockpit.kv_blocks_total))
                               : 0.0f);
                const std::string dash_url = collie_detail::sanitize_singleline(p.cockpit.dashboard_url);
                const std::string approval_mode_str =
                    p.cockpit.approval_mode.empty()
                        ? "MANUAL"
                        : collie_detail::sanitize_singleline(p.cockpit.approval_mode);
                const std::string branch_str = collie_detail::sanitize_singleline(
                    !p.cockpit.git_branch.empty() ? p.cockpit.git_branch
                                                  : (p.branch.empty() ? sp.branch : p.branch));
                const std::string git_remote_str = collie_detail::sanitize_singleline(p.cockpit.git_remote);

                Json ck = Json::object();
                ck["verdict"]          = std::string(verdict_name(p.cockpit.verdict));
                ck["zone"]             = std::string(zone_name(p.cockpit.zone));
                ck["effectiveCtxPct"]  = static_cast<double>(p.cockpit.effective_ctx_pct);
                ck["cacheHitPct"]      = static_cast<double>(p.cockpit.cache_hit_pct);
                ck["spend30mWeighted"] = p.cockpit.spend_30m_weighted;
                ck["rereadSharePct"]   = static_cast<double>(p.cockpit.reread_share_pct);
                ck["decodeTokS"]       = static_cast<double>(p.cockpit.decode_tok_s);
                ck["dashboard_url"]    = dash_url;
                ck["warpgrid_online"]  = p.cockpit.warpgrid_connected;
                ck["decode_tps"]       = static_cast<double>(p.cockpit.decode_tok_s);
                ck["vram_used_mib"]    = p.cockpit.vram_used_mib;
                ck["kv_usage_pct"]     = static_cast<double>(kv_pct);
                ck["approval_mode"]    = approval_mode_str;
                ck["cwd"]              = cwd_raw;
                ck["git_branch"]       = branch_str;
                ck["git_remote"]       = git_remote_str;
                pj["cockpit"]          = std::move(ck);

                Json meta = Json::object();
                meta["dashboard_url"]   = dash_url;
                meta["warpgrid_online"] = p.cockpit.warpgrid_connected;
                meta["decode_tps"]      = static_cast<double>(p.cockpit.decode_tok_s);
                meta["vram_used_mib"]   = p.cockpit.vram_used_mib;
                meta["kv_usage_pct"]    = static_cast<double>(kv_pct);
                meta["approval_mode"]   = approval_mode_str;
                meta["cwd"]             = cwd_raw;
                meta["git_branch"]      = branch_str;
                meta["git_remote"]      = git_remote_str;
                pj["meta"]              = std::move(meta);

                Json extra_actions = Json::array();
                push_action(extra_actions, "cycle_mode",      "Mode",     "flag");
                push_action(extra_actions, "warpgrid_status", "WarpGrid", "note");
                pj["extraActions"] = std::move(extra_actions);

                panes.push(std::move(pj));
            }
        }

        // Additive belt summary
        Json belt = Json::object();
        belt["spaces"]       = sum.total_spaces;
        belt["panes"]        = sum.total_panes;
        belt["working"]      = sum.working_panes;
        belt["waiting"]      = sum.waiting_panes;
        belt["spend30m"]     = sum.total_spend_30m;
        belt["activePaneId"] = active_id;
        {
            Json belt_actions = Json::array();
            auto push_belt = [&](const char* id, const char* label, const char* icon) {
                Json a = Json::object();
                a["id"]    = id;
                a["label"] = label;
                a["icon"]  = icon;
                belt_actions.push(std::move(a));
            };
            push_belt("handoff",         "Compactar",    "refresh");
            push_belt("checkpoint",      "Checkpoint",   "check");
            push_belt("repo_map",        "Repo Map",     "search");
            push_belt("switch_profile",  "Trocar Conta", "star");
            push_belt("cycle_mode",      "Mode",         "flag");
            push_belt("warpgrid_status", "WarpGrid",     "note");
            belt["actions"] = std::move(belt_actions);
        }

        root["workspaces"] = std::move(workspaces);
        root["tabs"]       = std::move(tabs);
        root["panes"]      = std::move(panes);
        root["starters"]   = std::move(starters);
        root["asks"]       = std::move(asks);
        root["belt"]       = std::move(belt);
        return root;
    };

    ad.get_pane_events = [&mgr, transport_is_unix](const std::string& pane_id,
                                                   uint64_t after,
                                                   const std::string& req_epoch,
                                                   const std::string& server_epoch,
                                                   Json& out,
                                                   int& err_status,
                                                   Json& err_body) -> bool {
        mgr.expire_overdue_asks();
        const bool allow_always = transport_is_unix->load(std::memory_order_acquire);

        PaneSession ps;
        if (!mgr.get_pane(pane_id, ps)) {
            err_status = 404;
            err_body = Json::object();
            err_body["code"] = "no-such-pane";
            return false;
        }

        const uint64_t current_seq = (ps.next_event_seq > 1) ? (ps.next_event_seq - 1) : 0;
        const uint64_t oldest_seq  = ps.events.empty() ? 1 : ps.events.front().seq;

        std::vector<PaneAsk> open_asks;
        for (const auto& a : ps.open_asks) {
            if (!a.resolved) open_asks.push_back(a);
        }

        const bool epoch_differs  = (req_epoch != server_epoch);
        const bool fell_behind    = (!ps.events.empty() && oldest_seq > 1 && after < oldest_seq - 1);
        const bool ahead          = (after > current_seq);
        const bool init_with_data = (after == 0 && (!ps.events.empty() || !open_asks.empty()));

        out = Json::object();
        out["epoch"] = server_epoch;

        if (epoch_differs || fell_behind || ahead || init_with_data) {
            // H5: Enforce 7.5 MiB byte ceiling on reset replies (safely below Collie's 8 MiB cap),
            // keeping the NEWEST unique items (up to 2000) and reporting omitted count in "trimmed".
            static constexpr size_t kMaxResetBytes = 7u * 1024u * 1024u + 512u * 1024u;

            Json reset_ev = Json::object();
            reset_ev["type"] = "reset";

            std::vector<Json> ask_events;
            ask_events.reserve(std::min<size_t>(open_asks.size(), 50u));
            for (size_t i = 0; i < open_asks.size() && i < 50u; ++i) {
                Json ev = Json::object();
                ev["type"] = "ask";
                ev["ask"]  = build_ask_json(open_asks[i], allow_always);
                ask_events.push_back(std::move(ev));
            }

            Json state_ev = Json::object();
            state_ev["type"]  = "state";
            state_ev["state"] = wire_pane_state(ps, !open_asks.empty());

            Json synced_ev = Json::object();
            synced_ev["type"] = "synced";

            size_t used_bytes = 256u + reset_ev.dump().size() + state_ev.dump().size() + synced_ev.dump().size();
            for (const auto& aev : ask_events) {
                used_bytes += aev.dump().size() + 2u;
            }

            // 2. Build newest unique items that fit within both 2000-item and 7.5 MiB caps
            auto unique_items = collect_deduped_items_in_order(ps.events);
            std::vector<Json> kept_reversed;
            kept_reversed.reserve(std::min<size_t>(unique_items.size(), 2000u));
            size_t dropped_items = 0;
            bool budget_exhausted = false;

            for (size_t idx = unique_items.size(); idx-- > 0;) {
                bool ok = true;
                Json item = build_item_json(unique_items[idx], ok);
                if (!ok) continue;

                if (budget_exhausted || kept_reversed.size() >= 2000u) {
                    ++dropped_items;
                    continue;
                }

                Json ev = Json::object();
                ev["type"] = "item";
                ev["item"] = std::move(item);
                const size_t ev_bytes = ev.dump().size() + 2u;
                if (!kept_reversed.empty() && used_bytes + ev_bytes > kMaxResetBytes) {
                    budget_exhausted = true;
                    ++dropped_items;
                    continue;
                }
                used_bytes += ev_bytes;
                kept_reversed.push_back(std::move(ev));
            }

            Json events = Json::array();
            events.push(std::move(reset_ev));
            for (auto it = kept_reversed.rbegin(); it != kept_reversed.rend(); ++it) {
                events.push(std::move(*it));
            }
            for (auto& aev : ask_events) {
                events.push(std::move(aev));
            }
            events.push(std::move(state_ev));
            events.push(std::move(synced_ev));

            if (dropped_items > 0) {
                out["trimmed"] = static_cast<uint64_t>(dropped_items);
            }
            out["reset"]  = true;
            out["next"]   = current_seq;
            out["events"] = std::move(events);
            return true;
        }

        // Incremental reply: events after cursor, max 1000 events and <= 7.5 MiB
        static constexpr size_t kMaxIncrementalEvents = 1000u;
        static constexpr size_t kMaxIncrementalBytes  = 7u * 1024u * 1024u + 512u * 1024u;

        // Map asks by id so "ask" events can emit full WIRE.md Ask object
        std::map<std::string, const PaneAsk*> ask_by_id;
        for (const auto& a : ps.open_asks) {
            ask_by_id[a.id] = &a;
        }

        Json events = Json::array();
        uint64_t next_cursor = after;
        size_t sent_count = 0;
        size_t approx_bytes = 64u;
        bool has_more = false;

        for (size_t i = 0; i < ps.events.size(); ++i) {
            const auto& e = ps.events[i];
            if (e.seq <= after) continue;

            if (sent_count >= kMaxIncrementalEvents) {
                has_more = true;
                break;
            }

            Json ev = Json::object();
            bool include = true;

            if (is_item_event_kind(e.kind)) {
                bool ok = true;
                Json item = build_item_json(e, ok);
                if (!ok) {
                    next_cursor = e.seq;
                    continue;
                }
                ev["type"] = "item";
                ev["item"] = std::move(item);
            } else if (e.kind == "ask") {
                auto ait = ask_by_id.find(e.ask_id);
                if (ait != ask_by_id.end()) {
                    ev["type"] = "ask";
                    ev["ask"]  = build_ask_json(*ait->second, allow_always);
                } else {
                    include = false;
                }
            } else if (e.kind == "ask-closed") {
                ev["type"]      = "ask-closed";
                ev["askId"]     = e.ask_id;
                ev["by"]        = e.closed_by.empty() ? "stopped" : e.closed_by;
                ev["decidedBy"] = e.decided_by.empty() ? "program" : e.decided_by;
                ev["decidedAt"] = format_iso8601_utc(e.decided_at_ms > 0 ? e.decided_at_ms : e.timestamp_ms);
                if (e.waited_ms > 0) ev["waitedMs"] = e.waited_ms;
            } else if (e.kind == "state") {
                ev["type"]  = "state";
                ev["state"] = map_state_event_str(e.text);
            } else if (e.kind == "settled") {
                ev["type"]    = "settled";
                ev["inputId"] = e.input_id.empty() ? ("ev-" + std::to_string(e.seq)) : e.input_id;
                if (!e.request_id.empty() && is_valid_wire_id(e.request_id)) {
                    ev["requestId"] = e.request_id;
                }
                ev["status"] = (e.settled_status == "answered") ? "answered" : "unanswered";
                if (!e.settled_reason.empty()) {
                    ev["reason"] = collie_detail::utf8_truncate(
                        collie_detail::sanitize_singleline(e.settled_reason), 128, true);
                }
            } else if (e.kind == "remove") {
                ev["type"] = "remove";
                ev["id"]   = e.item_id.empty() ? e.text : e.item_id;
            } else {
                include = false;
            }

            if (include) {
                const size_t ev_bytes = ev.dump().size() + 2u;
                if (sent_count > 0 && approx_bytes + ev_bytes > kMaxIncrementalBytes) {
                    has_more = true;
                    break;
                }
                approx_bytes += ev_bytes;
                events.push(std::move(ev));
                ++sent_count;
            }
            next_cursor = e.seq;
        }

        out["events"] = std::move(events);
        out["next"]   = next_cursor;
        if (has_more) out["more"] = true;
        return true;
    };

    ad.on_send = [&mgr, hooks](const std::string& pane_id,
                               const std::string& text,
                               bool steer,
                               const std::string& request_id,
                               const std::string& turn_id,
                               const std::string& ask_id,
                               Json& out,
                               int& err_status,
                               Json& err_body) -> bool {
        mgr.expire_overdue_asks();
        PaneSession ps;
        if (!mgr.get_pane(pane_id, ps)) {
            err_status = 404;
            err_body = Json::object();
            err_body["code"] = "no-such-pane";
            return false;
        }
        if (!check_turn_or_ask_stale(ps, turn_id, ask_id, err_status, err_body)) {
            return false;
        }
        if (hooks.validate_send_pane && !hooks.validate_send_pane(pane_id, err_status, err_body)) {
            return false;
        }
        const std::string explicit_item_id =
            hooks.make_user_item_id ? hooks.make_user_item_id(pane_id) : "";
        uint64_t seq = 0;
        std::string input_id;
        std::string allocated_turn_id;
        if (!mgr.start_pane_turn(pane_id, text, request_id, steer, seq,
                                 &input_id, &allocated_turn_id, explicit_item_id)) {
            err_status = 404;
            err_body = Json::object();
            err_body["code"] = "no-such-pane";
            return false;
        }
        if (hooks.on_remote_send_turn) {
            hooks.on_remote_send_turn(pane_id, text, steer, request_id, input_id, allocated_turn_id);
        }
        if (hooks.on_remote_send_ex) {
            hooks.on_remote_send_ex(pane_id, text, steer, request_id);
        }
        if (hooks.on_remote_send) {
            hooks.on_remote_send(pane_id, text);
        }
        out = Json::object();
        out["ok"] = true;
        return true;
    };

    ad.on_answer = [&mgr, hooks, transport_is_unix](const std::string& pane_id,
                                                    const std::string& ask_id,
                                                    uint32_t revision,
                                                    const Json& answer_obj,
                                                    Json& out,
                                                    int& err_status,
                                                    Json& err_body) -> bool {
        const bool allow_always = transport_is_unix->load(std::memory_order_acquire);
        auto res = mgr.resolve_pane_ask_wire(pane_id, ask_id, revision, answer_obj, allow_always, "phone");

        switch (res.status) {
            case AskResolveStatus::NoSuchPane:
                err_status = 404;
                err_body = Json::object();
                err_body["code"] = "no-such-pane";
                return false;

            case AskResolveStatus::Decided:
                err_status = 409;
                err_body = Json::object();
                err_body["code"]    = "decided";
                err_body["outcome"] = build_outcome_json(res.outcome);
                return false;

            case AskResolveStatus::StaleRevision:
                err_status = 409;
                err_body = Json::object();
                err_body["code"] = "stale";
                err_body["ask"]  = build_ask_json(res.current_ask, allow_always);
                return false;

            case AskResolveStatus::BadOption:
                err_status = 400;
                err_body = Json::object();
                err_body["code"] = "bad-option";
                return false;

            case AskResolveStatus::BadBody:
                err_status = 400;
                err_body = Json::object();
                err_body["code"] = "bad-body";
                return false;

            case AskResolveStatus::TooLate:
                out = Json::object();
                out["result"] = "too-late";
                return true;

            case AskResolveStatus::Taken:
                if (hooks.on_remote_answer_ex) {
                    hooks.on_remote_answer_ex(pane_id, ask_id, res.option_id, res.effect, res.resolved_text);
                }
                if (hooks.on_remote_answer) {
                    hooks.on_remote_answer(pane_id, ask_id, res.resolved_text);
                }
                out = Json::object();
                out["result"] = "taken";
                return true;
        }
        return false;
    };

    ad.on_abort = [&mgr, hooks](const std::string& pane_id,
                                const std::string& turn_id,
                                const std::string& ask_id,
                                int& err_status,
                                Json& err_body) -> bool {
        mgr.expire_overdue_asks();
        PaneSession ps;
        if (!mgr.get_pane(pane_id, ps)) {
            err_status = 404;
            err_body = Json::object();
            err_body["code"] = "no-such-pane";
            return false;
        }
        if (!check_turn_or_ask_stale(ps, turn_id, ask_id, err_status, err_body)) {
            return false;
        }
        (void)mgr.abort_pane_turn(pane_id);
        if (hooks.on_remote_abort) {
            hooks.on_remote_abort(pane_id);
        }
        return true;
    };

    ad.on_action = [&mgr, hooks, transport_is_unix](const std::string& pane_id,
                                                    const std::string& action_id,
                                                    const std::string& turn_id,
                                                    Json& out,
                                                    int& err_status,
                                                    Json& err_body) -> bool {
        mgr.expire_overdue_asks();
        PaneSession ps;
        if (!mgr.get_pane(pane_id, ps)) {
            err_status = 404;
            err_body = Json::object();
            err_body["code"] = "no-such-pane";
            return false;
        }
        if (!is_known_pane_action(action_id)) {
            err_status = 404;
            err_body = Json::object();
            err_body["code"] = "no-such-action";
            return false;
        }
        if (!turn_id.empty() && !check_turn_or_ask_stale(ps, turn_id, "", err_status, err_body)) {
            return false;
        }
        // H7: Never allow remote cycle_mode over HTTP/TLS transport!
        if (action_id == "cycle_mode" && !transport_is_unix->load(std::memory_order_acquire)) {
            err_status = 422;
            err_body = Json::object();
            err_body["code"]    = "action-refused";
            err_body["message"] = "cycle_mode bloqueado sobre HTTP/TLS";
            return false;
        }

        std::string note = "Executed action: " + action_id;
        if (hooks.on_remote_action) {
            if (!hooks.on_remote_action(pane_id, action_id, note)) {
                err_status = 422;
                err_body = Json::object();
                err_body["code"] = "action-refused";
                if (!note.empty()) {
                    err_body["message"] = collie_detail::utf8_truncate(
                        collie_detail::sanitize_singleline(note), 512, true);
                }
                return false;
            }
        } else if (action_id == "cycle_mode") {
            // H7: Clamp remote cycle_mode to PLAN <-> MANUAL (never escalate remotely to AUTO).
            const std::string next_mode =
                (ps.cockpit.approval_mode == "PLAN") ? "MANUAL" : "PLAN";
            mgr.mutate_pane(pane_id, [&](PaneSession& target) {
                target.cockpit.approval_mode = next_mode;
            });
            note = "Mode -> " + next_mode;
        } else if (action_id == "warpgrid_status") {
            char buf[256];
            const float kv_pct =
                (ps.cockpit.kv_usage_pct > 0.0f)
                    ? ps.cockpit.kv_usage_pct
                    : ((ps.cockpit.kv_blocks_total > 0)
                           ? (100.0f * static_cast<float>(ps.cockpit.kv_blocks_used) /
                              static_cast<float>(ps.cockpit.kv_blocks_total))
                           : 0.0f);
            std::snprintf(buf, sizeof(buf),
                          "WarpGrid %s \xC2\xB7 %.1f tok/s \xC2\xB7 VRAM %llu MiB \xC2\xB7 KV %.1f%% (%u/%u)%s%s",
                          ps.cockpit.warpgrid_connected ? "ONLINE" : "OFFLINE",
                          static_cast<double>(ps.cockpit.decode_tok_s),
                          static_cast<unsigned long long>(ps.cockpit.vram_used_mib),
                          static_cast<double>(kv_pct),
                          ps.cockpit.kv_blocks_used,
                          ps.cockpit.kv_blocks_total,
                          ps.cockpit.dashboard_url.empty() ? "" : " \xC2\xB7 ",
                          ps.cockpit.dashboard_url.c_str());
            note = buf;
        }
        uint64_t seq = mgr.append_pane_event(pane_id, "notice", note);
        out = Json::object();
        out["ok"]       = true;
        out["paneId"]   = pane_id;
        out["actionId"] = action_id;
        out["seq"]      = seq;
        out["note"]     = note;
        return true;
    };

    ad.on_rename = [&mgr](const std::string& kind,
                          const std::string& target_id,
                          const std::string& new_title,
                          int& err_status,
                          Json& err_body) -> bool {
        bool ok = false;
        if (kind == "workspace") {
            ok = mgr.rename_space(target_id, new_title);
        } else if (kind == "tab") {
            ok = mgr.rename_tab(target_id, new_title);
        }
        if (!ok) {
            err_status = 404;
            err_body = Json::object();
            err_body["code"] = "no-such-target";
            return false;
        }
        return true;
    };

    ad.on_close = [&mgr](const std::string& kind,
                         const std::string& target_id,
                         int& err_status,
                         Json& err_body) -> bool {
        bool ok = false;
        if (kind == "pane") {
            ok = mgr.close_pane(target_id);
        } else if (kind == "tab") {
            ok = mgr.close_tab(target_id);
        } else if (kind == "workspace") {
            ok = mgr.remove_space(target_id);
        }
        if (!ok) {
            err_status = 404;
            err_body = Json::object();
            err_body["code"] = "no-such-target";
            return false;
        }
        return true;
    };

    ad.on_starter = [&mgr](const std::string& starter_id,
                           Json& out,
                           int& err_status,
                           Json& err_body) -> bool {
        std::string space_id = starter_id;
        if (space_id.rfind("new:", 0) == 0 || space_id.rfind("new-", 0) == 0) {
            space_id = space_id.substr(4);
        }
        Space sp;
        if (!mgr.get_space(space_id, sp)) {
            err_status = 404;
            err_body = Json::object();
            err_body["code"] = "no-such-starter";
            return false;
        }
        std::string pname = "pane-" + std::to_string(sp.panes.size() + 1);
        std::string new_id = mgr.add_pane(space_id, pname, "warpgrid", "", sp.branch);
        if (new_id.empty()) {
            err_status = 422;
            err_body = Json::object();
            err_body["code"]    = "starter-failed";
            err_body["message"] = "failed to create pane";
            return false;
        }
        out = Json::object();
        out["paneId"] = new_id;
        return true;
    };

    ad.list_conversations = [&mgr](const std::string& after_cursor,
                                   uint32_t limit,
                                   Json& out,
                                   int& err_status,
                                   Json& err_body) -> bool {
        size_t offset = 0;
        if (!parse_history_offset_cursor(after_cursor, offset)) {
            err_status = 400;
            err_body = Json::object();
            err_body["code"] = "bad-cursor";
            return false;
        }

        struct RowRec {
            int64_t sort_ms = 0;
            Json    row;
        };
        std::vector<RowRec> rows;

        auto spaces = mgr.snapshot_spaces();
        for (const auto& sp : spaces) {
            const std::string clean_sp = collie_detail::sanitize_singleline(sp.name);
            for (const auto& p : sp.panes) {
                auto dedup_items = collect_deduped_items_in_order(p.events);
                const std::string cid = p.session_id.empty() ? p.id : p.session_id;
                std::string harness = collie_detail::utf8_truncate(
                    collie_detail::sanitize_singleline(p.agent_kind.empty() ? "warp-harness" : p.agent_kind),
                    64, true);
                const std::string sub = build_pane_subtitle_str(sp, p, harness);

                Json r = Json::object();
                r["id"]          = cid;
                r["title"]       = build_pane_title_str(clean_sp, p);
                if (!sub.empty()) r["subtitle"] = sub;
                r["workspaceId"] = sp.id;
                r["tabId"]       = sp.id + "-main";
                r["startedAt"]   = format_iso8601_utc(p.created_at_ms > 0 ? p.created_at_ms : p.last_active_ms);
                r["state"]       = "open";
                r["items"]       = static_cast<uint64_t>(dedup_items.size());

                int64_t sort_key = p.last_active_ms > 0 ? p.last_active_ms : p.created_at_ms;
                rows.push_back({sort_key, std::move(r)});
            }
        }

        auto closed = mgr.snapshot_closed_conversations();
        for (const auto& cc : closed) {
            auto dedup_items = collect_deduped_items_in_order(cc.pane.events);
            const std::string cid = cc.pane.session_id.empty() ? cc.pane.id : cc.pane.session_id;
            const std::string clean_sp = collie_detail::sanitize_singleline(cc.space_name);

            Space tmp_sp;
            tmp_sp.id     = cc.space_id;
            tmp_sp.name   = cc.space_name;
            tmp_sp.branch = cc.space_branch;
            std::string harness = collie_detail::utf8_truncate(
                collie_detail::sanitize_singleline(cc.pane.agent_kind.empty() ? "warp-harness" : cc.pane.agent_kind),
                64, true);
            const std::string sub = build_pane_subtitle_str(tmp_sp, cc.pane, harness);

            Json r = Json::object();
            r["id"]          = cid;
            r["title"]       = build_pane_title_str(clean_sp, cc.pane);
            if (!sub.empty()) r["subtitle"] = sub;
            r["workspaceId"] = cc.space_id;
            r["tabId"]       = cc.tab_id;
            r["startedAt"]   = format_iso8601_utc(
                cc.pane.created_at_ms > 0 ? cc.pane.created_at_ms : cc.ended_at_ms);
            r["endedAt"]     = format_iso8601_utc(cc.ended_at_ms);
            r["state"]       = "closed";
            r["items"]       = static_cast<uint64_t>(dedup_items.size());

            int64_t sort_key = cc.ended_at_ms > 0 ? cc.ended_at_ms : cc.pane.last_active_ms;
            rows.push_back({sort_key, std::move(r)});
        }

        // Newest first (WIRE.md §7.16)
        std::stable_sort(rows.begin(), rows.end(),
                         [](const RowRec& a, const RowRec& b) { return a.sort_ms > b.sort_ms; });

        if (offset > rows.size()) {
            err_status = 400;
            err_body = Json::object();
            err_body["code"] = "bad-cursor";
            return false;
        }

        const size_t end = std::min(rows.size(), offset + static_cast<size_t>(limit));
        Json items = Json::array();
        for (size_t i = offset; i < end; ++i) {
            items.push(std::move(rows[i].row));
        }

        out = Json::object();
        out["items"] = std::move(items);
        if (end < rows.size()) {
            out["next"] = "c:" + std::to_string(end);
        }
        return true;
    };

    ad.get_conversation_items = [&mgr](const std::string& conv_id,
                                       const std::string& after_cursor,
                                       uint32_t limit,
                                       Json& out,
                                       int& err_status,
                                       Json& err_body) -> bool {
        size_t offset = 0;
        if (!parse_history_offset_cursor(after_cursor, offset)) {
            err_status = 400;
            err_body = Json::object();
            err_body["code"] = "bad-cursor";
            return false;
        }

        bool found = false;
        PaneSession target;
        auto spaces = mgr.snapshot_spaces();
        for (const auto& sp : spaces) {
            for (const auto& p : sp.panes) {
                if (p.id == conv_id || p.session_id == conv_id) {
                    target = p;
                    found  = true;
                    break;
                }
            }
            if (found) break;
        }
        if (!found) {
            auto closed = mgr.snapshot_closed_conversations();
            for (const auto& cc : closed) {
                if (cc.pane.id == conv_id || cc.pane.session_id == conv_id) {
                    target = cc.pane;
                    found  = true;
                    break;
                }
            }
        }
        if (!found) {
            err_status = 404;
            err_body = Json::object();
            err_body["code"] = "no-such-conversation";
            return false;
        }

        auto dedup = collect_deduped_items_in_order(target.events);
        std::vector<Json> built;
        built.reserve(dedup.size());
        for (const auto& ev : dedup) {
            bool ok = true;
            Json item = build_item_json(ev, ok);
            if (ok) built.push_back(std::move(item));
        }

        if (offset > built.size()) {
            err_status = 400;
            err_body = Json::object();
            err_body["code"] = "bad-cursor";
            return false;
        }

        static constexpr size_t kMaxHistoryBytes = 7u * 1024u * 1024u + 512u * 1024u;
        Json items = Json::array();
        size_t cur = offset;
        size_t approx_bytes = 64u;
        while (cur < built.size() && (cur - offset) < static_cast<size_t>(limit)) {
            const size_t sz = built[cur].dump().size() + 2u;
            if (cur > offset && approx_bytes + sz > kMaxHistoryBytes) break;
            approx_bytes += sz;
            items.push(std::move(built[cur]));
            ++cur;
        }

        const bool more = (cur < built.size());
        out = Json::object();
        out["items"] = std::move(items);
        out["more"]  = more;
        if (more) {
            out["next"] = "c:" + std::to_string(cur);
        }
        return true;
    };

    ad.on_reopen = [&mgr](const std::string& conv_id,
                          int& err_status,
                          Json& err_body) -> bool {
        auto st = mgr.reopen_conversation(conv_id);
        if (st == ReopenStatus::NotFound) {
            err_status = 404;
            err_body = Json::object();
            err_body["code"] = "no-such-target";
            return false;
        }
        return true;
    };

    return ad;
}

} // namespace wh
