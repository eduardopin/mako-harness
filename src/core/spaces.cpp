#include "harness/spaces.hpp"

#include "harness/json.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <set>

namespace wh {

namespace {

size_t utf8_codepoint_count(const std::string& s) {
    size_t count = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0u) != 0x80u) ++count;
    }
    return count;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool has_any_unresolved_ask(const PaneSession& p) {
    for (const auto& a : p.open_asks) {
        if (!a.resolved) return true;
    }
    return false;
}

uint32_t decode_utf8_cp(const std::string& s, size_t& pos) {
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
    if (cp >= 0x80u && cp <= 0x9Fu) return true;
    if (cp == 0x061Cu) return true;
    if (cp >= 0x200Bu && cp <= 0x200Fu) return true;
    if (cp >= 0x202Au && cp <= 0x202Eu) return true;
    if (cp == 0x2060u) return true;
    if (cp >= 0x2066u && cp <= 0x2069u) return true;
    if (cp == 0xFEFFu) return true;
    if (cp >= 0xE0000u && cp <= 0xE007Fu) return true;
    return false;
}

bool needs_wire_cleaning(const std::string& s, size_t max_bytes, bool allow_multiline) {
    if (s.size() > max_bytes) return true;
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decode_utf8_cp(s, pos);
        if (cp < 0x20u) {
            if (allow_multiline && (cp == '\n' || cp == '\t')) continue;
            return true;
        }
        if (is_forbidden_invisible_cp(cp)) return true;
    }
    return false;
}

} // namespace

int64_t spaces_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string format_iso8601_utc(int64_t epoch_ms) {
    if (epoch_ms <= 0) epoch_ms = spaces_now_ms();
    time_t secs = static_cast<time_t>(epoch_ms / 1000);
    int ms = static_cast<int>(epoch_ms % 1000);
    if (ms < 0) {
        ms += 1000;
        --secs;
    }
    struct tm tm_utc{};
#ifdef _WIN32
    gmtime_s(&tm_utc, &secs);
#else
    ::gmtime_r(&secs, &tm_utc);
#endif
    char buf[80];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                  tm_utc.tm_year + 1900,
                  tm_utc.tm_mon + 1,
                  tm_utc.tm_mday,
                  tm_utc.tm_hour,
                  tm_utc.tm_min,
                  tm_utc.tm_sec,
                  ms);
    return std::string(buf);
}

bool is_safe_collie_id(const std::string& id) {
    if (id.empty()) return false;
    for (unsigned char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == ':' || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

bool is_valid_wire_id(const std::string& id) {
    if (id.empty() || id.size() > 128u) return false;
    for (size_t i = 0; i < id.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(id[i]);
        if (c <= 0x20u || c == 0x7Fu) return false; // C0, space, DEL
        if (c == '/' || c == '?' || c == '#') return false;
        // C1 control characters U+0080..U+009F are 0xC2 0x80..0x9F in UTF-8
        if (c == 0xC2u && i + 1 < id.size()) {
            unsigned char next = static_cast<unsigned char>(id[i + 1]);
            if (next >= 0x80u && next <= 0x9Fu) return false;
        }
    }
    return true;
}

PaneState parse_pane_state(const std::string& s) {
    if (s == "working") return PaneState::Working;
    if (s == "waiting") return PaneState::Waiting;
    if (s == "blocked") return PaneState::Blocked;
    if (s == "done")    return PaneState::Done;
    return PaneState::Idle;
}

StepStatus parse_step_status(const std::string& s) {
    if (s == "in_progress") return StepStatus::InProgress;
    if (s == "done")        return StepStatus::Done;
    if (s == "failed")      return StepStatus::Failed;
    if (s == "skipped")     return StepStatus::Skipped;
    return StepStatus::Pending;
}

Zone parse_zone_name(const std::string& s) {
    if (s == "YELLOW") return Zone::Yellow;
    if (s == "ORANGE") return Zone::Orange;
    if (s == "RED")    return Zone::Red;
    return Zone::Green;
}

CockpitVerdict parse_verdict_name(const std::string& s) {
    if (s == "COMPACTAR") return CockpitVerdict::Compactar;
    if (s == "HANDOFF")   return CockpitVerdict::Handoff;
    if (s == "LOOP!")     return CockpitVerdict::Loop;
    return CockpitVerdict::Ok;
}

uint64_t SpaceManager::revision() const {
    std::lock_guard<std::mutex> lk(mu_);
    return revision_;
}

void SpaceManager::set_runtime_nonce(const std::string& nonce) {
    std::lock_guard<std::mutex> lk(mu_);
    runtime_nonce_ = nonce;
}

std::string SpaceManager::add_space(const std::string& name,
                                    const std::string& repo_path,
                                    const std::string& branch,
                                    bool expanded,
                                    const std::string& explicit_space_id) {
    std::lock_guard<std::mutex> lk(mu_);
    Space sp;
    if (!explicit_space_id.empty() && is_valid_wire_id(explicit_space_id) &&
        find_space_locked(explicit_space_id) == spaces_.end()) {
        sp.id = explicit_space_id;
    } else {
        sp.id = next_space_id_locked();
    }
    sp.name      = name;
    sp.repo_path = repo_path;
    sp.branch    = branch;
    sp.expanded  = expanded;
    spaces_.push_back(std::move(sp));
    ++revision_;
    return spaces_.back().id;
}

bool SpaceManager::remove_space(const std::string& space_id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = find_space_locked(space_id);
    if (it == spaces_.end()) return false;

    const int64_t now_ms = spaces_now_ms();
    bool active_removed    = false;
    bool secondary_removed = false;
    for (auto& p : it->panes) {
        if (p.id == active_pane_id_) active_removed = true;
        if (p.id == secondary_pane_id_) secondary_removed = true;
        finalize_open_partials_locked(p);
        close_open_asks_stopped_locked(p, "program");
        archive_closed_pane_locked(*it, p, now_ms);
        pre_ask_state_.erase(p.id);
    }

    spaces_.erase(it);
    next_pane_seq_by_space_.erase(space_id);

    if (secondary_removed) {
        secondary_pane_id_.clear();
    }
    if (active_removed) {
        active_pane_id_ = first_pane_id_locked();
        if (!active_pane_id_.empty() && active_pane_id_ == secondary_pane_id_) {
            secondary_pane_id_.clear();
        }
    }

    ++revision_;
    return true;
}

bool SpaceManager::toggle_space_expanded(const std::string& space_id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = find_space_locked(space_id);
    if (it == spaces_.end()) return false;
    it->expanded = !it->expanded;
    ++revision_;
    return true;
}

bool SpaceManager::set_space_expanded(const std::string& space_id, bool expanded) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = find_space_locked(space_id);
    if (it == spaces_.end()) return false;
    if (it->expanded != expanded) {
        it->expanded = expanded;
        ++revision_;
    }
    return true;
}

bool SpaceManager::rename_space(const std::string& space_id, const std::string& new_name) {
    if (new_name.empty()) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = find_space_locked(space_id);
    if (it == spaces_.end()) return false;
    if (it->name != new_name) {
        it->name = new_name;
        ++revision_;
    }
    return true;
}

bool SpaceManager::set_space_git_counts(const std::string& space_id,
                                        int modified_count,
                                        int added_count,
                                        const std::string& branch) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = find_space_locked(space_id);
    if (it == spaces_.end()) return false;
    bool changed = false;
    if (it->modified_count != modified_count) {
        it->modified_count = modified_count;
        changed = true;
    }
    if (it->added_count != added_count) {
        it->added_count = added_count;
        changed = true;
    }
    if (!branch.empty() && it->branch != branch) {
        it->branch = branch;
        changed = true;
    }
    if (changed) ++revision_;
    return true;
}

bool SpaceManager::update_space_path(const std::string& space_id,
                                     const std::string& new_repo_path,
                                     const std::string& new_name,
                                     const std::string& new_branch,
                                     int modified_count,
                                     int added_count) {
    if (new_repo_path.empty()) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = find_space_locked(space_id);
    if (it == spaces_.end()) return false;
    bool changed = false;
    if (it->repo_path != new_repo_path) {
        it->repo_path = new_repo_path;
        changed = true;
    }
    if (!new_name.empty() && it->name != new_name) {
        it->name = new_name;
        changed = true;
    }
    if (!new_branch.empty() && it->branch != new_branch) {
        it->branch = new_branch;
        for (auto& p : it->panes) {
            p.branch = new_branch;
        }
        changed = true;
    }
    if (it->modified_count != modified_count) {
        it->modified_count = modified_count;
        changed = true;
    }
    if (it->added_count != added_count) {
        it->added_count = added_count;
        changed = true;
    }
    if (changed) ++revision_;
    return true;
}

std::string SpaceManager::add_pane(const std::string& space_id,
                                   const std::string& name,
                                   const std::string& agent_kind,
                                   const std::string& model_name,
                                   const std::string& branch,
                                   const std::string& explicit_pane_id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto sp = find_space_locked(space_id);
    if (sp == spaces_.end()) return "";

    const int64_t now_ms = spaces_now_ms();
    PaneSession pane;
    if (!explicit_pane_id.empty() && is_valid_wire_id(explicit_pane_id) &&
        find_pane_locked(explicit_pane_id) == nullptr) {
        pane.id = explicit_pane_id;
    } else {
        pane.id = next_pane_id_locked(space_id);
    }
    pane.space_id           = space_id;
    pane.name               = name;
    pane.agent_kind         = agent_kind.empty() ? "warpgrid" : agent_kind;
    pane.model_name         = model_name;
    pane.branch             = branch.empty() ? sp->branch : branch;
    pane.state              = PaneState::Idle;
    pane.created_at_ms      = now_ms;
    pane.last_active_ms     = now_ms;
    pane.turn_seq           = 1;
    pane.turn_id            = "turn-1";
    pane.session_id         = pane.id;
    pane.cockpit.model_name = model_name;

    sp->tab_closed = false;

    const std::string id = pane.id;
    sp->panes.push_back(std::move(pane));
    if (active_pane_id_.empty()) {
        active_pane_id_ = id;
    }
    ++revision_;
    return id;
}

bool SpaceManager::close_pane(const std::string& pane_id) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto sp_it = spaces_.begin(); sp_it != spaces_.end(); ++sp_it) {
        for (auto p_it = sp_it->panes.begin(); p_it != sp_it->panes.end(); ++p_it) {
            if (p_it->id != pane_id) continue;

            const int64_t now_ms = spaces_now_ms();
            finalize_open_partials_locked(*p_it);
            close_open_asks_stopped_locked(*p_it, "program");
            archive_closed_pane_locked(*sp_it, *p_it, now_ms);

            const size_t idx = static_cast<size_t>(p_it - sp_it->panes.begin());
            sp_it->panes.erase(p_it);
            pre_ask_state_.erase(pane_id);

            if (secondary_pane_id_ == pane_id) {
                secondary_pane_id_.clear();
            }
            if (active_pane_id_ == pane_id) {
                if (!sp_it->panes.empty()) {
                    const size_t next_idx = std::min(idx, sp_it->panes.size() - 1);
                    active_pane_id_ = sp_it->panes[next_idx].id;
                } else {
                    active_pane_id_ = first_pane_id_locked();
                }
                if (!active_pane_id_.empty() && active_pane_id_ == secondary_pane_id_) {
                    secondary_pane_id_.clear();
                }
            }

            ++revision_;
            return true;
        }
    }
    return false;
}

bool SpaceManager::rename_pane(const std::string& pane_id, const std::string& new_name) {
    if (new_name.empty()) return false;
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return false;
    if (p->name != new_name) {
        p->name = new_name;
        ++revision_;
    }
    return true;
}

bool SpaceManager::select_pane(const std::string& pane_id) {
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return false;
    bool changed = false;
    if (active_pane_id_ != pane_id) {
        active_pane_id_ = pane_id;
        changed = true;
    }
    if (secondary_pane_id_ == pane_id) {
        secondary_pane_id_.clear();
        changed = true;
    }
    if (p->unread_count != 0) {
        p->unread_count = 0;
        changed = true;
    }
    if (changed) ++revision_;
    return true;
}

std::string SpaceManager::active_pane_id() const {
    std::lock_guard<std::mutex> lk(mu_);
    return active_pane_id_;
}

std::string SpaceManager::secondary_pane_id() const {
    std::lock_guard<std::mutex> lk(mu_);
    return secondary_pane_id_;
}

bool SpaceManager::select_secondary_pane(const std::string& pane_id) {
    std::lock_guard<std::mutex> lk(mu_);
    if (pane_id.empty()) {
        if (!secondary_pane_id_.empty()) {
            secondary_pane_id_.clear();
            ++revision_;
        }
        return true;
    }
    if (!find_pane_locked(pane_id)) return false;
    if (secondary_pane_id_ != pane_id) {
        secondary_pane_id_ = pane_id;
        ++revision_;
    }
    return true;
}

std::string SpaceManager::cycle_active_pane(int delta) {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<PaneSession*> flat;
    for (auto& sp : spaces_) {
        for (auto& p : sp.panes) {
            flat.push_back(&p);
        }
    }
    if (flat.empty()) {
        active_pane_id_.clear();
        return "";
    }

    int cur_idx = -1;
    for (size_t i = 0; i < flat.size(); ++i) {
        if (flat[i]->id == active_pane_id_) {
            cur_idx = static_cast<int>(i);
            break;
        }
    }

    const int n = static_cast<int>(flat.size());
    int next_idx = 0;
    if (cur_idx < 0) {
        next_idx = 0;
    } else {
        next_idx = ((cur_idx + delta) % n + n) % n;
    }

    PaneSession* target = flat[static_cast<size_t>(next_idx)];
    bool changed = false;
    if (active_pane_id_ != target->id) {
        active_pane_id_ = target->id;
        changed = true;
    }
    if (target->unread_count != 0) {
        target->unread_count = 0;
        changed = true;
    }
    if (changed) ++revision_;
    return active_pane_id_;
}

bool SpaceManager::set_pane_state(const std::string& pane_id, PaneState st) {
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return false;
    if (p->state != st) {
        const PaneState prev = p->state;
        if (prev == PaneState::Working && st != PaneState::Working) {
            finalize_open_partials_locked(*p);
        }
        if ((prev == PaneState::Idle || prev == PaneState::Done) && st == PaneState::Working) {
            ++p->turn_seq;
            p->turn_id = "turn-" + std::to_string(p->turn_seq);
        }
        p->state = st;
        if (st != PaneState::Waiting) {
            pre_ask_state_.erase(pane_id);
        }
        append_event_locked(*p, "state", pane_state_name(st), "");
        ++revision_;
    }
    return true;
}

bool SpaceManager::update_pane_cockpit(const std::string& pane_id, const CockpitSnapshot& snap) {
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return false;
    p->cockpit = snap;
    if (p->model_name.empty() && !snap.model_name.empty()) {
        p->model_name = snap.model_name;
    }
    p->last_active_ms = spaces_now_ms();
    ++revision_;
    return true;
}

uint64_t SpaceManager::append_pane_event(const std::string& pane_id,
                                         const std::string& kind,
                                         const std::string& text,
                                         const std::string& ask_id) {
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return 0;
    const uint64_t seq = append_event_locked(*p, kind, text, ask_id);
    ++revision_;
    return seq;
}

uint64_t SpaceManager::upsert_pane_item(const std::string& pane_id,
                                        const std::string& item_id,
                                        const std::string& kind,
                                        const std::string& text,
                                        bool partial,
                                        const std::string& request_id,
                                        const std::string& lang,
                                        const std::string& href,
                                        const std::string& label) {
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return 0;
    // M3: Compact previous partial: true entry for the same item_id during streaming
    // so long streaming turns never evict conversation history from the 2000-event ring.
    if (partial && !item_id.empty()) {
        for (auto it = p->events.rbegin(); it != p->events.rend(); ++it) {
            if (it->item_id == item_id && it->partial) {
                p->events.erase(std::next(it).base());
                break;
            }
        }
    }
    PaneEvent ev;
    ev.kind       = kind.empty() ? "reply" : kind;
    ev.item_id    = item_id;
    ev.text       = text;
    ev.partial    = partial;
    ev.request_id = request_id;
    ev.lang       = lang;
    ev.href       = href;
    ev.label      = label;
    const uint64_t seq = append_event_struct_locked(*p, std::move(ev));
    ++revision_;
    return seq;
}

uint64_t SpaceManager::upsert_pane_tool_item(const std::string& pane_id,
                                             const std::string& item_id,
                                             const std::string& tool_name,
                                             const std::string& summary,
                                             const std::string& status,
                                             const std::string& output) {
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return 0;
    PaneEvent ev;
    ev.kind         = "tool";
    ev.item_id      = item_id;
    ev.tool_name    = tool_name.empty() ? "tool" : tool_name;
    ev.tool_summary = summary;
    ev.tool_output  = output;
    ev.tool_status  = (status == "running" || status == "done" || status == "failed" || status == "denied")
                          ? status
                          : "running";
    ev.text         = ev.tool_summary;
    const uint64_t seq = append_event_struct_locked(*p, std::move(ev));
    ++revision_;
    return seq;
}

std::string SpaceManager::open_pane_ask(const std::string& pane_id,
                                        const std::string& kind,
                                        const std::string& title,
                                        const std::string& body,
                                        const std::vector<std::string>& options) {
    PaneAsk ask;
    ask.kind    = kind.empty() ? "choice" : kind;
    ask.title   = title;
    ask.body    = body;
    ask.options = options;
    return open_pane_ask_structured(pane_id, std::move(ask));
}

std::string SpaceManager::open_pane_ask_structured(const std::string& pane_id, PaneAsk ask) {
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return "";

    if (ask.kind.empty()) ask.kind = "choice";
    if (ask.tool_call_id.empty()) {
        ask.tool_call_id = next_tool_call_id_locked();
    }
    if (ask.id.empty()) {
        ask.id = Sha256::hash_hex(pane_id + "\n" + ask.tool_call_id, 32);
    }
    if (ask.item_id.empty()) {
        ask.item_id = "item-" + ask.id;
    }
    if (ask.revision == 0) ask.revision = 1;
    if (ask.structured_options.empty() && (ask.kind == "permission" || ask.kind == "choice" || ask.kind == "diff")) {
        ask.structured_options = build_structured_options(ask.kind, ask.options);
    }
    if (ask.options.empty() && !ask.structured_options.empty()) {
        for (const auto& opt : ask.structured_options) {
            ask.options.push_back(opt.label);
        }
    }
    if (ask.max_length == 0 || ask.max_length > 2000) {
        ask.max_length = 500;
    }
    // H8: Mark permission ask cleaned whenever title/reason/tool.summary requires cleaning or truncation.
    if (ask.kind == "permission" && !ask.cleaned) {
        if (needs_wire_cleaning(ask.title, 256u, /*allow_multiline=*/false) ||
            (!ask.body.empty() && needs_wire_cleaning(ask.body, 2048u, /*allow_multiline=*/true)) ||
            (!ask.tool_name.empty() && needs_wire_cleaning(ask.tool_summary, 1024u, /*allow_multiline=*/true))) {
            ask.cleaned = true;
        }
    }
    ask.created_at_ms = spaces_now_ms();
    ask.resolved      = false;

    const std::string ask_id = ask.id;
    const std::string ev_text = ask.title.empty() ? ask.body : ask.title;
    p->open_asks.push_back(std::move(ask));

    if (p->state != PaneState::Waiting) {
        pre_ask_state_[pane_id] = p->state;
        p->state = PaneState::Waiting;
    }

    append_event_locked(*p, "ask", ev_text, ask_id);
    ++revision_;
    return ask_id;
}

bool SpaceManager::answer_pane_ask(const std::string& pane_id,
                                   const std::string& ask_id,
                                   const std::string& answer) {
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return false;

    PaneAsk* target = nullptr;
    for (auto& a : p->open_asks) {
        if (a.id == ask_id) {
            target = &a;
            break;
        }
    }
    if (!target || target->resolved) return false;

    const int64_t now_ms = spaces_now_ms();
    const int64_t created_ms = target->created_at_ms;
    target->resolved = true;
    target->answer   = answer;
    ++target->revision;

    AskOutcome outcome;
    outcome.ask_id        = ask_id;
    outcome.decided_by    = "program";
    outcome.decided_at_ms = now_ms;
    record_decided_ask_locked(*p, outcome);
    prune_resolved_asks_locked(*p);

    if (!has_any_unresolved_ask(*p) && p->state == PaneState::Waiting) {
        auto st_it = pre_ask_state_.find(pane_id);
        if (st_it != pre_ask_state_.end()) {
            p->state = st_it->second;
            pre_ask_state_.erase(st_it);
        } else {
            p->state = PaneState::Working;
        }
    }

    PaneEvent ev;
    ev.kind          = "ask-closed";
    ev.text          = answer;
    ev.ask_id        = ask_id;
    ev.closed_by     = "stopped";
    ev.decided_by    = "program";
    ev.decided_at_ms = now_ms;
    ev.waited_ms     = (created_ms > 0 && now_ms >= created_ms)
                           ? (now_ms - created_ms)
                           : 0;
    append_event_struct_locked(*p, std::move(ev));
    ++revision_;
    return true;
}

AskResolveResult SpaceManager::resolve_pane_ask_wire(const std::string& pane_id,
                                                     const std::string& ask_id,
                                                     uint32_t revision,
                                                     const Json& answer_json,
                                                     bool allow_always_enabled,
                                                     const std::string& decided_by) {
    AskResolveResult res;
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) {
        res.status = AskResolveStatus::NoSuchPane;
        return res;
    }

    const int64_t now_ms = spaces_now_ms();
    if (expire_overdue_asks_pane_locked(*p, now_ms)) {
        ++revision_;
    }

    // 1. Check decided-ask ring first (409 decided regardless of revision, per WIRE.md §7.3)
    for (auto it = p->decided_asks.rbegin(); it != p->decided_asks.rend(); ++it) {
        if (it->ask_id == ask_id) {
            res.status  = AskResolveStatus::Decided;
            res.outcome = *it;
            return res;
        }
    }

    // 2. Find open unresolved ask
    PaneAsk* target = nullptr;
    for (auto& a : p->open_asks) {
        if (a.id == ask_id && !a.resolved) {
            target = &a;
            break;
        }
    }
    if (!target) {
        res.status = AskResolveStatus::TooLate;
        return res;
    }

    // 3. Check revision
    if (revision != target->revision) {
        res.status      = AskResolveStatus::StaleRevision;
        res.current_ask = *target;
        return res;
    }

    // 4. Validate answer shape according to ask.kind (WIRE.md §7.14)
    const std::string eff_kind = (target->kind == "diff") ? "choice" : target->kind;
    std::string chosen_option_id;
    std::string chosen_effect;
    std::string resolved_text;

    if (eff_kind == "permission") {
        if (!answer_json.is_object() || !answer_json.has("optionId") || !answer_json.get("optionId").is_string()) {
            res.status = AskResolveStatus::BadBody;
            return res;
        }
        if (answer_json.has("note") && !answer_json.get("note").is_null()) {
            if (!answer_json.get("note").is_string() || answer_json.get("note").as_str().size() > 2048u) {
                res.status = AskResolveStatus::BadBody;
                return res;
            }
        }
        const std::string opt_id = answer_json.get("optionId").as_str();
        const bool eff_allow_always = allow_always_enabled && !target->cleaned;
        const PaneAskOption* matched = nullptr;
        for (const auto& o : target->structured_options) {
            if (!eff_allow_always && o.effect == "allow-always") continue;
            if (o.id == opt_id) {
                matched = &o;
                break;
            }
        }
        if (!matched) {
            res.status = AskResolveStatus::BadOption;
            return res;
        }
        chosen_option_id = matched->id;
        chosen_effect    = matched->effect;
        resolved_text    = matched->label.empty() ? matched->id : matched->label;
    } else if (eff_kind == "choice") {
        if (!answer_json.is_object() || !answer_json.has("optionIds") || !answer_json.get("optionIds").is_array()) {
            res.status = AskResolveStatus::BadBody;
            return res;
        }
        const auto& ids = answer_json.get("optionIds").as_arr();
        if (ids.empty() || ids.size() > 8u || (!target->multiple && ids.size() != 1u)) {
            res.status = AskResolveStatus::BadBody;
            return res;
        }
        std::set<std::string> seen;
        for (const auto& item : ids) {
            if (!item.is_string()) {
                res.status = AskResolveStatus::BadBody;
                return res;
            }
            const std::string oid = item.as_str();
            if (!seen.insert(oid).second) {
                res.status = AskResolveStatus::BadBody;
                return res;
            }
            const PaneAskOption* matched = nullptr;
            for (const auto& o : target->structured_options) {
                if (o.id == oid) {
                    matched = &o;
                    break;
                }
            }
            if (!matched) {
                res.status = AskResolveStatus::BadOption;
                return res;
            }
            if (!resolved_text.empty()) resolved_text += ", ";
            resolved_text += matched->label.empty() ? matched->id : matched->label;
        }
    } else if (eff_kind == "text") {
        if (!answer_json.is_object() || !answer_json.has("text") || !answer_json.get("text").is_string()) {
            res.status = AskResolveStatus::BadBody;
            return res;
        }
        const std::string txt = answer_json.get("text").as_str();
        const size_t max_len = (target->max_length >= 1 && target->max_length <= 2000) ? target->max_length : 500u;
        const size_t cp = utf8_codepoint_count(txt);
        if (cp < 1 || cp > max_len) {
            res.status = AskResolveStatus::BadBody;
            return res;
        }
        resolved_text = txt;
    } else if (eff_kind == "form") {
        if (!answer_json.is_object() || !answer_json.has("values") || !answer_json.get("values").is_object()) {
            res.status = AskResolveStatus::BadBody;
            return res;
        }
        const auto& vals = answer_json.get("values").as_obj();
        std::map<std::string, const PaneAskField*> field_map;
        for (const auto& f : target->fields) {
            field_map[f.id] = &f;
        }
        for (const auto& [k, v] : vals) {
            auto fit = field_map.find(k);
            if (fit == field_map.end()) {
                res.status = AskResolveStatus::BadBody;
                return res;
            }
            const PaneAskField& f = *fit->second;
            if (f.kind == "text") {
                if (!v.is_string()) {
                    res.status = AskResolveStatus::BadBody;
                    return res;
                }
                const size_t max_len = (f.max_length >= 1 && f.max_length <= 2000) ? f.max_length : 500u;
                if (utf8_codepoint_count(v.as_str()) > max_len) {
                    res.status = AskResolveStatus::BadBody;
                    return res;
                }
            } else if (f.kind == "toggle") {
                if (!v.is_bool()) {
                    res.status = AskResolveStatus::BadBody;
                    return res;
                }
            } else if (f.kind == "choice") {
                auto check_opt = [&](const std::string& oid) -> bool {
                    for (const auto& o : f.options) {
                        if (o.id == oid) return true;
                    }
                    return false;
                };
                if (v.is_string()) {
                    if (!check_opt(v.as_str())) {
                        res.status = AskResolveStatus::BadOption;
                        return res;
                    }
                } else if (v.is_array()) {
                    for (const auto& el : v.as_arr()) {
                        if (!el.is_string()) {
                            res.status = AskResolveStatus::BadBody;
                            return res;
                        }
                        if (!check_opt(el.as_str())) {
                            res.status = AskResolveStatus::BadOption;
                            return res;
                        }
                    }
                } else {
                    res.status = AskResolveStatus::BadBody;
                    return res;
                }
            }
        }
        for (const auto& f : target->fields) {
            if (!f.required) continue;
            auto vit = vals.find(f.id);
            if (vit == vals.end() || vit->second.is_null() ||
                (f.kind == "text" && vit->second.is_string() && vit->second.as_str().empty())) {
                res.status = AskResolveStatus::BadBody;
                return res;
            }
        }
        resolved_text = answer_json.get("values").dump();
    } else {
        res.status = AskResolveStatus::BadBody;
        return res;
    }

    // 5. Commit resolution
    const int64_t created_ms = target->created_at_ms;
    target->resolved = true;
    target->answer   = resolved_text;
    ++target->revision;

    AskOutcome outcome;
    outcome.ask_id        = ask_id;
    outcome.decided_by    = decided_by;
    outcome.decided_at_ms = now_ms;
    outcome.option_id     = chosen_option_id;
    outcome.effect        = chosen_effect;
    record_decided_ask_locked(*p, outcome);
    prune_resolved_asks_locked(*p);

    PaneEvent ev;
    ev.kind          = "ask-closed";
    ev.text          = resolved_text;
    ev.ask_id        = ask_id;
    ev.closed_by     = (decided_by == "phone") ? "phone" : "stopped";
    ev.decided_by    = decided_by;
    ev.decided_at_ms = now_ms;
    ev.waited_ms     = (created_ms > 0 && now_ms >= created_ms)
                           ? (now_ms - created_ms)
                           : 0;
    append_event_struct_locked(*p, std::move(ev));

    if (!has_any_unresolved_ask(*p) && p->state == PaneState::Waiting) {
        auto st_it = pre_ask_state_.find(pane_id);
        PaneState next_st = PaneState::Working;
        if (st_it != pre_ask_state_.end()) {
            next_st = st_it->second;
            pre_ask_state_.erase(st_it);
        }
        p->state = next_st;
        append_event_locked(*p, "state", pane_state_name(next_st), "");
    }

    ++revision_;
    res.status        = AskResolveStatus::Taken;
    res.outcome       = std::move(outcome);
    res.resolved_text = std::move(resolved_text);
    res.option_id     = std::move(chosen_option_id);
    res.effect        = std::move(chosen_effect);
    return res;
}

bool SpaceManager::start_pane_turn(const std::string& pane_id,
                                   const std::string& text,
                                   const std::string& request_id,
                                   bool steer,
                                   uint64_t& out_seq,
                                   std::string* out_input_id,
                                   std::string* out_turn_id,
                                   const std::string& explicit_item_id) {
    out_seq = 0;
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return false;

    const bool already_running =
        (p->state == PaneState::Working || p->state == PaneState::Waiting || !p->active_input_id.empty());

    std::string allocated_turn_id = p->turn_id;
    if (!already_running) {
        ++p->turn_seq;
        p->turn_id        = "turn-" + std::to_string(p->turn_seq);
        allocated_turn_id = p->turn_id;
    } else if (!steer) {
        // Allocate a future turnId for the queued turn without overwriting the running turn's turn_id!
        ++p->turn_seq;
        allocated_turn_id = "turn-" + std::to_string(p->turn_seq);
    }

    PaneEvent ev;
    ev.kind       = "user";
    ev.item_id    = explicit_item_id;
    ev.text       = text;
    ev.request_id = request_id;
    out_seq = append_event_struct_locked(*p, std::move(ev));
    const std::string user_input_id = p->events.back().item_id;

    if (!already_running) {
        p->active_input_id   = user_input_id;
        p->active_request_id = request_id;
        if (p->state != PaneState::Working && !has_any_unresolved_ask(*p)) {
            p->state = PaneState::Working;
            append_event_locked(*p, "state", pane_state_name(PaneState::Working), "");
        }
    }

    if (out_input_id) *out_input_id = user_input_id;
    if (out_turn_id)  *out_turn_id  = allocated_turn_id;
    ++revision_;
    return true;
}

bool SpaceManager::activate_pane_turn(const std::string& pane_id,
                                      const std::string& input_id,
                                      const std::string& request_id,
                                      const std::string& turn_id) {
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return false;

    bool changed = false;
    if (!input_id.empty() && p->active_input_id != input_id) {
        p->active_input_id   = input_id;
        p->active_request_id = request_id;
        changed = true;
    }
    if (!turn_id.empty() && p->turn_id != turn_id) {
        p->turn_id = turn_id;
        changed = true;
    }
    if (p->state != PaneState::Working && !has_any_unresolved_ask(*p)) {
        p->state = PaneState::Working;
        append_event_locked(*p, "state", pane_state_name(PaneState::Working), "");
        changed = true;
    }
    if (changed) {
        ++revision_;
    }
    return true;
}

bool SpaceManager::emit_pane_settled(const std::string& pane_id,
                                     const std::string& status,
                                     const std::string& reason,
                                     bool transition_to_idle,
                                     const std::string& explicit_input_id,
                                     const std::string& explicit_request_id) {
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return false;

    finalize_open_partials_locked(*p);

    bool changed = false;
    const std::string target_input =
        !explicit_input_id.empty() ? explicit_input_id : p->active_input_id;
    if (!target_input.empty() && !is_input_settled_locked(*p, target_input)) {
        PaneEvent sev;
        sev.kind           = "settled";
        sev.input_id       = target_input;
        sev.request_id     = !explicit_request_id.empty()
                                 ? explicit_request_id
                                 : ((p->active_input_id == target_input) ? p->active_request_id : "");
        sev.settled_status = (status == "answered") ? "answered" : "unanswered";
        sev.settled_reason = reason;
        append_event_struct_locked(*p, std::move(sev));
        record_settled_input_locked(*p, target_input);
        if (p->active_input_id == target_input) {
            p->active_input_id.clear();
            p->active_request_id.clear();
        }
        changed = true;
    }

    if (transition_to_idle && p->state != PaneState::Idle) {
        pre_ask_state_.erase(pane_id);
        p->state = PaneState::Idle;
        append_event_locked(*p, "state", pane_state_name(PaneState::Idle), "");
        changed = true;
    }

    if (changed) {
        ++revision_;
    }
    return true;
}

bool SpaceManager::abort_pane_turn(const std::string& pane_id) {
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return false;

    const bool had_work = (p->state == PaneState::Working || p->state == PaneState::Waiting ||
                           has_any_unresolved_ask(*p) || !p->active_input_id.empty());

    // 1. Finalize any open partial streaming items (WIRE.md §7.5 & §7.15)
    finalize_open_partials_locked(*p);

    // 2. Close every open ask with by: "stopped", decidedBy: "program"
    close_open_asks_stopped_locked(*p, "program");

    // 3. Emit settled(unanswered, aborted) if a turn/input was running — NO synthetic "Aborted" notice item!
    if (had_work) {
        const std::string settled_id = !p->active_input_id.empty() ? p->active_input_id : p->turn_id;
        if (!settled_id.empty() && !is_input_settled_locked(*p, settled_id)) {
            PaneEvent sev;
            sev.kind           = "settled";
            sev.input_id       = settled_id;
            sev.request_id     = p->active_request_id;
            sev.settled_status = "unanswered";
            sev.settled_reason = "aborted";
            append_event_struct_locked(*p, std::move(sev));
            record_settled_input_locked(*p, settled_id);
        }
    }
    p->active_input_id.clear();
    p->active_request_id.clear();

    // 4. Transition state to idle
    pre_ask_state_.erase(pane_id);
    if (p->state != PaneState::Idle) {
        p->state = PaneState::Idle;
        append_event_locked(*p, "state", pane_state_name(PaneState::Idle), "");
    }

    if (had_work) {
        ++revision_;
    }
    return true;
}

bool SpaceManager::rename_tab(const std::string& tab_id, const std::string& new_title) {
    if (new_title.empty()) return false;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& sp : spaces_) {
        if (sp.tab_closed) continue;
        if ((sp.id + "-main") == tab_id) {
            if (sp.tab_title != new_title) {
                sp.tab_title = new_title;
                ++revision_;
            }
            return true;
        }
    }
    return false;
}

bool SpaceManager::close_tab(const std::string& tab_id) {
    std::lock_guard<std::mutex> lk(mu_);
    const int64_t now_ms = spaces_now_ms();
    for (auto& sp : spaces_) {
        if (sp.tab_closed) continue;
        if ((sp.id + "-main") != tab_id) continue;

        bool active_removed = false;
        bool secondary_removed = false;
        for (auto& p : sp.panes) {
            if (p.id == active_pane_id_) active_removed = true;
            if (p.id == secondary_pane_id_) secondary_removed = true;
            finalize_open_partials_locked(p);
            close_open_asks_stopped_locked(p, "program");
            archive_closed_pane_locked(sp, p, now_ms);
            pre_ask_state_.erase(p.id);
        }
        sp.panes.clear();
        sp.tab_closed = true;

        if (secondary_removed) secondary_pane_id_.clear();
        if (active_removed) {
            active_pane_id_ = first_pane_id_locked();
            if (!active_pane_id_.empty() && active_pane_id_ == secondary_pane_id_) {
                secondary_pane_id_.clear();
            }
        }
        ++revision_;
        return true;
    }
    return false;
}

void SpaceManager::expire_overdue_asks() {
    std::lock_guard<std::mutex> lk(mu_);
    const int64_t now_ms = spaces_now_ms();
    bool any_changed = false;
    for (auto& sp : spaces_) {
        for (auto& p : sp.panes) {
            if (expire_overdue_asks_pane_locked(p, now_ms)) {
                any_changed = true;
            }
        }
    }
    if (any_changed) ++revision_;
}

std::vector<ClosedConversation> SpaceManager::snapshot_closed_conversations() const {
    std::lock_guard<std::mutex> lk(mu_);
    return closed_conversations_;
}

ReopenStatus SpaceManager::reopen_conversation(const std::string& conv_id) {
    std::lock_guard<std::mutex> lk(mu_);
    // Already open? (WIRE.md §7.16: answers { "ok": true } and changes nothing)
    for (const auto& sp : spaces_) {
        for (const auto& p : sp.panes) {
            if (p.id == conv_id || p.session_id == conv_id) {
                return ReopenStatus::AlreadyOpen;
            }
        }
    }

    for (auto it = closed_conversations_.begin(); it != closed_conversations_.end(); ++it) {
        if (it->pane.id != conv_id && it->pane.session_id != conv_id) continue;

        auto sp_it = find_space_locked(it->space_id);
        if (sp_it == spaces_.end()) {
            Space restored;
            restored.id        = it->space_id;
            restored.name      = it->space_name;
            restored.repo_path = it->space_repo_path;
            restored.branch    = it->space_branch;
            restored.expanded  = true;
            spaces_.push_back(std::move(restored));
            sp_it = std::prev(spaces_.end());
        }
        sp_it->tab_closed = false;

        PaneSession restored_pane = std::move(it->pane);
        restored_pane.state = PaneState::Idle;
        restored_pane.last_active_ms = spaces_now_ms();
        const std::string pid = restored_pane.id;
        sp_it->panes.push_back(std::move(restored_pane));
        if (active_pane_id_.empty()) {
            active_pane_id_ = pid;
        }

        closed_conversations_.erase(it);
        ++revision_;
        return ReopenStatus::Ok;
    }

    return ReopenStatus::NotFound;
}

bool SpaceManager::get_pane_events_after(const std::string& pane_id,
                                         uint64_t after_seq,
                                         std::vector<PaneEvent>& out,
                                         uint64_t& latest_seq,
                                         bool& full_resync) const {
    out.clear();
    latest_seq  = 0;
    full_resync = false;

    std::lock_guard<std::mutex> lk(mu_);
    const PaneSession* p = find_pane_locked(pane_id);
    if (!p) return false;

    latest_seq = (p->next_event_seq > 1) ? (p->next_event_seq - 1) : 0;
    if (p->events.empty()) {
        if (after_seq > latest_seq) {
            full_resync = true;
        }
        return true;
    }

    const uint64_t oldest_seq = p->events.front().seq;
    const uint64_t newest_seq = p->events.back().seq;
    if (newest_seq > latest_seq) latest_seq = newest_seq;

    if (after_seq > newest_seq || (oldest_seq > 1 && after_seq < oldest_seq - 1)) {
        full_resync = true;
        out         = p->events;
        return true;
    }

    auto it = std::upper_bound(
        p->events.begin(),
        p->events.end(),
        after_seq,
        [](uint64_t seq, const PaneEvent& ev) { return seq < ev.seq; });
    out.assign(it, p->events.end());
    return true;
}

std::vector<Space> SpaceManager::snapshot_spaces() const {
    std::lock_guard<std::mutex> lk(mu_);
    return spaces_;
}

std::vector<Space> SpaceManager::snapshot_spaces_with_rev(uint64_t& out_rev,
                                                          std::string* out_active_pane_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    out_rev = revision_;
    if (out_active_pane_id) *out_active_pane_id = active_pane_id_;
    return spaces_;
}

bool SpaceManager::get_space(const std::string& space_id, Space& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& sp : spaces_) {
        if (sp.id == space_id) {
            out = sp;
            return true;
        }
    }
    return false;
}

bool SpaceManager::get_pane(const std::string& pane_id, PaneSession& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    const PaneSession* p = find_pane_locked(pane_id);
    if (!p) return false;
    out = *p;
    return true;
}

bool SpaceManager::mutate_pane(const std::string& pane_id, const std::function<void(PaneSession&)>& fn) {
    std::lock_guard<std::mutex> lk(mu_);
    PaneSession* p = find_pane_locked(pane_id);
    if (!p) return false;
    if (fn) {
        fn(*p);
    }
    trim_events_locked(*p);
    ++revision_;
    return true;
}

SpacesSummary SpaceManager::summarize() const {
    std::lock_guard<std::mutex> lk(mu_);
    SpacesSummary sum;
    sum.total_spaces = static_cast<uint32_t>(spaces_.size());
    for (const auto& sp : spaces_) {
        for (const auto& p : sp.panes) {
            ++sum.total_panes;
            if (p.state == PaneState::Working) ++sum.working_panes;
            if (p.state == PaneState::Waiting) ++sum.waiting_panes;
            sum.total_spend_30m += p.cockpit.spend_30m_weighted;
            sum.panes_by_spend_desc.emplace_back(p.id, p.cockpit.spend_30m_weighted);
        }
    }
    std::sort(sum.panes_by_spend_desc.begin(),
              sum.panes_by_spend_desc.end(),
              [](const auto& a, const auto& b) {
                  if (a.second != b.second) return a.second > b.second;
                  return a.first < b.first;
              });
    return sum;
}

std::string SpaceManager::serialize_spaces_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    Json root = Json::object();
    root["version"]           = 1;
    root["active_pane_id"]    = active_pane_id_;
    root["secondary_pane_id"] = secondary_pane_id_;

    Json spaces_arr = Json::array();
    for (const auto& sp : spaces_) {
        Json sj = Json::object();
        sj["id"]             = sp.id;
        sj["name"]           = sp.name;
        sj["repo_path"]      = sp.repo_path;
        sj["branch"]         = sp.branch;
        sj["expanded"]       = sp.expanded;
        sj["modified_count"] = sp.modified_count;
        sj["added_count"]    = sp.added_count;

        Json panes_arr = Json::array();
        for (const auto& p : sp.panes) {
            Json pj = Json::object();
            pj["id"]             = p.id;
            pj["space_id"]       = p.space_id;
            pj["name"]           = p.name;
            pj["title"]          = p.title;
            pj["agent_kind"]     = p.agent_kind;
            pj["model_name"]     = p.model_name;
            pj["branch"]         = p.branch;
            pj["state"]          = std::string(pane_state_name(p.state));
            pj["unread_count"]   = p.unread_count;
            pj["last_active_ms"] = p.last_active_ms;
            pj["next_event_seq"] = p.next_event_seq;

            Json cj = Json::object();
            cj["ctx_used_tokens"]     = p.cockpit.ctx_used_tokens;
            cj["ctx_hard_limit"]      = p.cockpit.ctx_hard_limit;
            cj["ctx_effective_limit"] = p.cockpit.ctx_effective_limit;
            cj["ctx_pct"]             = static_cast<double>(p.cockpit.ctx_pct);
            cj["effective_ctx_pct"]   = static_cast<double>(p.cockpit.effective_ctx_pct);
            cj["total_input_tokens"]  = p.cockpit.total_input_tokens;
            cj["total_reread_tokens"] = p.cockpit.total_reread_tokens;
            cj["total_cached_tokens"] = p.cockpit.total_cached_tokens;
            cj["total_output_tokens"] = p.cockpit.total_output_tokens;
            cj["cache_hit_pct"]       = static_cast<double>(p.cockpit.cache_hit_pct);
            cj["burn_tok_per_min"]    = static_cast<double>(p.cockpit.burn_tok_per_min);
            cj["warpgrid_connected"]  = p.cockpit.warpgrid_connected;
            cj["backend_name"]        = p.cockpit.backend_name;
            cj["model_name"]          = p.cockpit.model_name;
            cj["decode_tok_s"]        = static_cast<double>(p.cockpit.decode_tok_s);
            cj["prefill_tok_s"]       = static_cast<double>(p.cockpit.prefill_tok_s);
            cj["zone"]                = std::string(zone_name(p.cockpit.zone));
            cj["weighted_burn"]       = p.cockpit.weighted_burn;
            cj["spend_30m_weighted"]  = p.cockpit.spend_30m_weighted;
            cj["reread_share_pct"]    = static_cast<double>(p.cockpit.reread_share_pct);
            cj["payback_turns"]       = static_cast<double>(p.cockpit.payback_turns);
            cj["verdict"]             = std::string(verdict_name(p.cockpit.verdict));
            pj["cockpit"]             = std::move(cj);

            Json steps_arr = Json::array();
            for (const auto& st : p.steps) {
                Json stj = Json::object();
                stj["id"]     = st.id;
                stj["title"]  = st.title;
                stj["status"] = std::string(step_status_str(st.status));
                steps_arr.push(std::move(stj));
            }
            pj["steps"] = std::move(steps_arr);

            Json logs_arr = Json::array();
            for (const auto& line : p.terminal_logs) {
                logs_arr.push(Json(line));
            }
            pj["terminal_logs"] = std::move(logs_arr);

            Json asks_arr = Json::array();
            for (const auto& a : p.open_asks) {
                Json aj = Json::object();
                aj["id"]           = a.id;
                aj["revision"]     = a.revision;
                aj["kind"]         = a.kind;
                aj["tool_call_id"] = a.tool_call_id;
                aj["item_id"]      = a.item_id;
                aj["title"]        = a.title;
                aj["body"]         = a.body;
                aj["resolved"]     = a.resolved;
                aj["answer"]       = a.answer;
                Json opts = Json::array();
                for (const auto& opt : a.options) opts.push(Json(opt));
                aj["options"] = std::move(opts);
                asks_arr.push(std::move(aj));
            }
            pj["open_asks"] = std::move(asks_arr);

            Json evs_arr = Json::array();
            for (const auto& ev : p.events) {
                Json ej = Json::object();
                ej["seq"]          = ev.seq;
                ej["kind"]         = ev.kind;
                ej["text"]         = ev.text;
                ej["timestamp_ms"] = ev.timestamp_ms;
                ej["ask_id"]       = ev.ask_id;
                evs_arr.push(std::move(ej));
            }
            pj["events"] = std::move(evs_arr);

            panes_arr.push(std::move(pj));
        }
        sj["panes"] = std::move(panes_arr);
        spaces_arr.push(std::move(sj));
    }
    root["spaces"] = std::move(spaces_arr);
    return root.dump();
}

bool SpaceManager::load_spaces_json(const std::string& json_str) {
    Json root;
    if (!Json::try_parse(json_str, root) || !root.is_object()) return false;
    const Json& spaces_j = root.get("spaces");
    if (!spaces_j.is_array()) return false;

    std::vector<Space>              loaded_spaces;
    std::map<std::string, uint64_t> loaded_pane_seqs;
    uint64_t                        max_space_num = 0;
    uint64_t                        max_ask_num   = 0;

    for (const auto& sj : spaces_j.as_arr()) {
        if (!sj.is_object()) return false;
        Space sp;
        sp.id             = sj.get("id").as_str();
        sp.name           = sj.get("name").as_str();
        sp.repo_path      = sj.get("repo_path").as_str();
        sp.branch         = sj.get("branch").as_str("main");
        sp.expanded       = sj.get("expanded").as_bool(true);
        sp.modified_count = static_cast<int>(sj.get("modified_count").as_int(0));
        sp.added_count    = static_cast<int>(sj.get("added_count").as_int(0));

        if (!is_safe_collie_id(sp.id)) return false;
        max_space_num = std::max(max_space_num, parse_suffix_number(sp.id, "sp"));

        uint64_t max_pane_num = 0;
        const Json& panes_j   = sj.get("panes");
        if (panes_j.is_array()) {
            for (const auto& pj : panes_j.as_arr()) {
                if (!pj.is_object()) return false;
                PaneSession p;
                p.id             = pj.get("id").as_str();
                p.space_id       = pj.get("space_id").as_str(sp.id);
                p.name           = pj.get("name").as_str();
                p.title          = pj.get("title").as_str();
                p.agent_kind     = pj.get("agent_kind").as_str("warpgrid");
                p.model_name     = pj.get("model_name").as_str();
                p.branch         = pj.get("branch").as_str(sp.branch);
                p.state          = parse_pane_state(pj.get("state").as_str("idle"));
                p.unread_count   = static_cast<uint32_t>(std::max<int64_t>(0, pj.get("unread_count").as_int(0)));
                p.last_active_ms = pj.get("last_active_ms").as_int(0);
                if (p.last_active_ms <= 0) p.last_active_ms = spaces_now_ms();
                p.created_at_ms  = pj.get("created_at_ms").as_int(p.last_active_ms);
                p.turn_seq       = static_cast<uint64_t>(std::max<int64_t>(1, pj.get("turn_seq").as_int(1)));
                p.turn_id        = pj.get("turn_id").as_str("turn-" + std::to_string(p.turn_seq));
                p.session_id     = pj.get("session_id").as_str(p.id);
                p.next_event_seq = static_cast<uint64_t>(std::max<int64_t>(1, pj.get("next_event_seq").as_int(1)));

                if (!is_safe_collie_id(p.id)) return false;
                p.space_id = sp.id;
                max_pane_num = std::max(max_pane_num, parse_suffix_number(p.id, sp.id + ":p"));

                const Json& cj = pj.get("cockpit");
                if (cj.is_object()) {
                    p.cockpit.ctx_used_tokens     = static_cast<uint32_t>(std::max<int64_t>(0, cj.get("ctx_used_tokens").as_int(0)));
                    p.cockpit.ctx_hard_limit      = static_cast<uint32_t>(std::max<int64_t>(1, cj.get("ctx_hard_limit").as_int(65536)));
                    p.cockpit.ctx_effective_limit = static_cast<uint32_t>(std::max<int64_t>(1, cj.get("ctx_effective_limit").as_int(32768)));
                    p.cockpit.ctx_pct             = static_cast<float>(cj.get("ctx_pct").as_num(0.0));
                    p.cockpit.effective_ctx_pct   = static_cast<float>(cj.get("effective_ctx_pct").as_num(0.0));
                    p.cockpit.total_input_tokens  = static_cast<uint64_t>(std::max<int64_t>(0, cj.get("total_input_tokens").as_int(0)));
                    p.cockpit.total_reread_tokens = static_cast<uint64_t>(std::max<int64_t>(0, cj.get("total_reread_tokens").as_int(0)));
                    p.cockpit.total_cached_tokens = static_cast<uint64_t>(std::max<int64_t>(0, cj.get("total_cached_tokens").as_int(0)));
                    p.cockpit.total_output_tokens = static_cast<uint64_t>(std::max<int64_t>(0, cj.get("total_output_tokens").as_int(0)));
                    p.cockpit.cache_hit_pct       = static_cast<float>(cj.get("cache_hit_pct").as_num(100.0));
                    p.cockpit.burn_tok_per_min    = static_cast<float>(cj.get("burn_tok_per_min").as_num(0.0));
                    p.cockpit.warpgrid_connected  = cj.get("warpgrid_connected").as_bool(false);
                    p.cockpit.backend_name        = cj.get("backend_name").as_str();
                    p.cockpit.model_name          = cj.get("model_name").as_str(p.model_name);
                    p.cockpit.decode_tok_s        = static_cast<float>(cj.get("decode_tok_s").as_num(0.0));
                    p.cockpit.prefill_tok_s       = static_cast<float>(cj.get("prefill_tok_s").as_num(0.0));
                    p.cockpit.zone                = parse_zone_name(cj.get("zone").as_str("GREEN"));
                    p.cockpit.weighted_burn       = static_cast<uint64_t>(std::max<int64_t>(0, cj.get("weighted_burn").as_int(0)));
                    p.cockpit.spend_30m_weighted  = static_cast<uint64_t>(std::max<int64_t>(0, cj.get("spend_30m_weighted").as_int(0)));
                    p.cockpit.reread_share_pct    = static_cast<float>(cj.get("reread_share_pct").as_num(0.0));
                    p.cockpit.payback_turns       = static_cast<float>(cj.get("payback_turns").as_num(-1.0));
                    p.cockpit.verdict             = parse_verdict_name(cj.get("verdict").as_str("OK"));
                }

                const Json& steps_j = pj.get("steps");
                if (steps_j.is_array()) {
                    for (const auto& stj : steps_j.as_arr()) {
                        if (!stj.is_object()) continue;
                        PlanStep st;
                        st.id     = stj.get("id").as_str();
                        st.title  = stj.get("title").as_str();
                        st.status = parse_step_status(stj.get("status").as_str("pending"));
                        p.steps.push_back(std::move(st));
                    }
                }

                const Json& logs_j = pj.get("terminal_logs");
                if (logs_j.is_array()) {
                    for (const auto& lj : logs_j.as_arr()) {
                        if (lj.is_string()) p.terminal_logs.push_back(lj.as_str());
                    }
                }

                const Json& asks_j = pj.get("open_asks");
                if (asks_j.is_array()) {
                    for (const auto& aj : asks_j.as_arr()) {
                        if (!aj.is_object()) continue;
                        PaneAsk a;
                        a.id           = aj.get("id").as_str();
                        a.revision     = static_cast<uint32_t>(std::max<int64_t>(1, aj.get("revision").as_int(1)));
                        a.kind         = aj.get("kind").as_str("choice");
                        a.tool_call_id = aj.get("tool_call_id").as_str(a.id);
                        a.item_id      = aj.get("item_id").as_str("item-" + a.id);
                        a.title        = aj.get("title").as_str();
                        a.body         = aj.get("body").as_str();
                        a.resolved     = aj.get("resolved").as_bool(false);
                        a.answer       = aj.get("answer").as_str();
                        const Json& opts_j = aj.get("options");
                        if (opts_j.is_array()) {
                            for (const auto& oj : opts_j.as_arr()) {
                                if (oj.is_string()) a.options.push_back(oj.as_str());
                            }
                        }
                        a.structured_options = build_structured_options(a.kind, a.options);
                        max_ask_num = std::max(max_ask_num, parse_suffix_number(a.id, "ask-"));
                        max_ask_num = std::max(max_ask_num, parse_suffix_number(a.tool_call_id, "tc-"));
                        p.open_asks.push_back(std::move(a));
                    }
                }

                const Json& evs_j = pj.get("events");
                if (evs_j.is_array()) {
                    for (const auto& ej : evs_j.as_arr()) {
                        if (!ej.is_object()) continue;
                        PaneEvent ev;
                        ev.seq          = static_cast<uint64_t>(std::max<int64_t>(0, ej.get("seq").as_int(0)));
                        ev.kind         = ej.get("kind").as_str();
                        ev.text         = ej.get("text").as_str();
                        ev.timestamp_ms = ej.get("timestamp_ms").as_int(0);
                        ev.ask_id       = ej.get("ask_id").as_str();
                        p.events.push_back(std::move(ev));
                    }
                }
                trim_events_locked(p);
                if (!p.events.empty() && p.next_event_seq <= p.events.back().seq) {
                    p.next_event_seq = p.events.back().seq + 1;
                }

                sp.panes.push_back(std::move(p));
            }
        }

        loaded_pane_seqs[sp.id] = max_pane_num + 1;
        loaded_spaces.push_back(std::move(sp));
    }

    const std::string req_active    = root.get("active_pane_id").as_str();
    const std::string req_secondary = root.get("secondary_pane_id").as_str();

    std::lock_guard<std::mutex> lk(mu_);
    spaces_                 = std::move(loaded_spaces);
    next_pane_seq_by_space_ = std::move(loaded_pane_seqs);
    next_space_num_         = std::max<uint64_t>(next_space_num_, max_space_num + 1);
    next_ask_num_           = std::max<uint64_t>(next_ask_num_, max_ask_num + 1);
    pre_ask_state_.clear();

    if (!req_active.empty() && find_pane_locked(req_active)) {
        active_pane_id_ = req_active;
    } else {
        active_pane_id_ = first_pane_id_locked();
    }

    if (!req_secondary.empty() && req_secondary != active_pane_id_ &&
        find_pane_locked(req_secondary)) {
        secondary_pane_id_ = req_secondary;
    } else {
        secondary_pane_id_.clear();
    }

    ++revision_;
    return true;
}

void SpaceManager::populate_demo_spaces() {
    std::lock_guard<std::mutex> lk(mu_);
    spaces_.clear();
    next_pane_seq_by_space_.clear();
    pre_ask_state_.clear();
    active_pane_id_.clear();
    secondary_pane_id_.clear();
    next_space_num_ = 1;
    next_ask_num_   = 1;

    const int64_t now = spaces_now_ms();

    {
        Space sp;
        sp.id             = next_space_id_locked();
        sp.name           = "warpgrid";
        sp.repo_path      = "/home/pin/projects/warpgrid";
        sp.branch         = "main";
        sp.expanded       = true;
        sp.modified_count = 4;
        sp.added_count    = 1;

        PaneSession p1;
        p1.id                     = next_pane_id_locked(sp.id);
        p1.space_id               = sp.id;
        p1.name                   = "Q5_K Vulkan";
        p1.title                  = "Optimize Q5_K Vulkan matvec subgroup tiling";
        p1.agent_kind             = "warpgrid";
        p1.model_name             = "qwen2.5-coder-14b-q5_k_m";
        p1.branch                 = "feat/q5k-vulkan";
        p1.state                  = PaneState::Working;
        p1.last_active_ms         = now;
        p1.cockpit.ctx_used_tokens     = 18432;
        p1.cockpit.ctx_hard_limit      = 65536;
        p1.cockpit.ctx_effective_limit = 32768;
        p1.cockpit.ctx_pct             = 28.1f;
        p1.cockpit.effective_ctx_pct   = 56.2f;
        p1.cockpit.cache_hit_pct       = 94.2f;
        p1.cockpit.warpgrid_connected  = true;
        p1.cockpit.backend_name        = "vulkan";
        p1.cockpit.model_name          = p1.model_name;
        p1.cockpit.decode_tok_s        = 68.4f;
        p1.cockpit.prefill_tok_s       = 840.0f;
        p1.cockpit.zone                = Zone::Green;
        p1.cockpit.weighted_burn       = 42500;
        p1.cockpit.spend_30m_weighted  = 42500;
        p1.steps = {
            {"s1", "Profile Q5_K matvec subgroup occupancy", StepStatus::Done},
            {"s2", "Unroll 4x k-block dequant in GLSL", StepStatus::InProgress},
            {"s3", "Benchmark tok/s parity vs CUDA", StepStatus::Pending},
        };
        append_event_locked(p1, "user", "Optimize Q5_K Vulkan matvec kernel for 14B decode", "");
        append_event_locked(p1, "thinking", "Analyzing shared memory bank conflicts on RDNA3...", "");
        append_event_locked(p1, "reply", "Subgroup ballot tiling reduced register spill by 22%.", "");

        PaneSession p2;
        p2.id                     = next_pane_id_locked(sp.id);
        p2.space_id               = sp.id;
        p2.name                   = "MLA DeepSeek";
        p2.title                  = "Verify MLA KV latent compression parity";
        p2.agent_kind             = "claude";
        p2.model_name             = "deepseek-v3-mla";
        p2.branch                 = "feat/mla-cache";
        p2.state                  = PaneState::Done;
        p2.last_active_ms         = now - 120000;
        p2.cockpit.ctx_used_tokens     = 9216;
        p2.cockpit.ctx_hard_limit      = 65536;
        p2.cockpit.ctx_effective_limit = 32768;
        p2.cockpit.ctx_pct             = 14.1f;
        p2.cockpit.effective_ctx_pct   = 28.1f;
        p2.cockpit.cache_hit_pct       = 98.5f;
        p2.cockpit.model_name          = p2.model_name;
        p2.cockpit.zone                = Zone::Green;
        p2.cockpit.weighted_burn       = 19200;
        p2.cockpit.spend_30m_weighted  = 19200;
        append_event_locked(p2, "reply", "All 42 MLA parity assertions passed (max abs diff 1.2e-4).", "");

        active_pane_id_ = p1.id;
        sp.panes.push_back(std::move(p1));
        sp.panes.push_back(std::move(p2));
        spaces_.push_back(std::move(sp));
    }

    {
        Space sp;
        sp.id             = next_space_id_locked();
        sp.name           = "warp-harness";
        sp.repo_path      = "/home/pin/projects/warp-harness";
        sp.branch         = "main";
        sp.expanded       = true;
        sp.modified_count = 6;
        sp.added_count    = 3;

        PaneSession p1;
        p1.id                     = next_pane_id_locked(sp.id);
        p1.space_id               = sp.id;
        p1.name                   = "Visual Studio TUI";
        p1.title                  = "Render Herdr spaces drill-down & split panes";
        p1.agent_kind             = "warpgrid";
        p1.model_name             = "qwen3-coder-30b";
        p1.branch                 = "feat/herdr-tui";
        p1.state                  = PaneState::Working;
        p1.last_active_ms         = now;
        p1.cockpit.ctx_used_tokens     = 22100;
        p1.cockpit.ctx_hard_limit      = 65536;
        p1.cockpit.ctx_effective_limit = 32768;
        p1.cockpit.ctx_pct             = 33.7f;
        p1.cockpit.effective_ctx_pct   = 67.4f;
        p1.cockpit.cache_hit_pct       = 97.1f;
        p1.cockpit.warpgrid_connected  = true;
        p1.cockpit.backend_name        = "vulkan";
        p1.cockpit.model_name          = p1.model_name;
        p1.cockpit.decode_tok_s        = 82.1f;
        p1.cockpit.zone                = Zone::Yellow;
        p1.cockpit.weighted_burn       = 51800;
        p1.cockpit.spend_30m_weighted  = 51800;
        append_event_locked(p1, "user", "Implement Herdr-style multi-space sidebar and split view", "");
        append_event_locked(p1, "reply", "Wired SpaceManager snapshot into left sidebar tree.", "");

        PaneSession p2;
        p2.id                     = next_pane_id_locked(sp.id);
        p2.space_id               = sp.id;
        p2.name                   = "Collie Bridge";
        p2.title                  = "Durable-wire UDS bridge & ETag sync";
        p2.agent_kind             = "codex";
        p2.model_name             = "gpt-5-codex";
        p2.branch                 = "feat/collie-wire";
        p2.state                  = PaneState::Idle;
        p2.last_active_ms         = now - 60000;
        p2.cockpit.ctx_used_tokens     = 6400;
        p2.cockpit.ctx_hard_limit      = 65536;
        p2.cockpit.ctx_effective_limit = 32768;
        p2.cockpit.ctx_pct             = 9.8f;
        p2.cockpit.effective_ctx_pct   = 19.5f;
        p2.cockpit.cache_hit_pct       = 99.0f;
        p2.cockpit.model_name          = p2.model_name;
        p2.cockpit.zone                = Zone::Green;
        p2.cockpit.weighted_burn       = 11400;
        p2.cockpit.spend_30m_weighted  = 11400;
        p2.cockpit.collie_listening    = true;
        append_event_locked(p2, "notice", "Collie UDS listener ready for phone attach.", "");

        sp.panes.push_back(std::move(p1));
        sp.panes.push_back(std::move(p2));
        spaces_.push_back(std::move(sp));
    }

    {
        Space sp;
        sp.id             = next_space_id_locked();
        sp.name           = "letsappmeet";
        sp.repo_path      = "/home/pin/projects/letsappmeet";
        sp.branch         = "fix/db-tls-01";
        sp.expanded       = false;
        sp.modified_count = 2;
        sp.added_count    = 0;

        PaneSession p1;
        p1.id                     = next_pane_id_locked(sp.id);
        p1.space_id               = sp.id;
        p1.name                   = "DB-TLS-01";
        p1.title                  = "Enforce TLS 1.3 cert rotation on Postgres pool";
        p1.agent_kind             = "pi";
        p1.model_name             = "claude-sonnet-4";
        p1.branch                 = "fix/db-tls-01";
        p1.state                  = PaneState::Waiting;
        p1.unread_count           = 1;
        p1.last_active_ms         = now - 15000;
        p1.cockpit.ctx_used_tokens     = 14800;
        p1.cockpit.ctx_hard_limit      = 65536;
        p1.cockpit.ctx_effective_limit = 32768;
        p1.cockpit.ctx_pct             = 22.6f;
        p1.cockpit.effective_ctx_pct   = 45.2f;
        p1.cockpit.cache_hit_pct       = 91.5f;
        p1.cockpit.model_name          = p1.model_name;
        p1.cockpit.zone                = Zone::Green;
        p1.cockpit.weighted_burn       = 27600;
        p1.cockpit.spend_30m_weighted  = 27600;

        PaneAsk ask;
        ask.tool_call_id       = next_tool_call_id_locked();
        ask.id                 = Sha256::hash_hex(p1.id + "\n" + ask.tool_call_id, 32);
        ask.item_id            = "item-" + ask.id;
        ask.revision           = 1;
        ask.kind               = "permission";
        ask.title              = "Apply Postgres TLS 1.3 pool config";
        ask.body               = "Rotate root CA bundle and enforce sslmode=verify-full on staging pool?";
        ask.options            = {"Permitir 1x", "Permitir na sessao", "Negar"};
        ask.structured_options = build_structured_options(ask.kind, ask.options);
        ask.created_at_ms      = now;
        ask.resolved           = false;

        const std::string ask_id = ask.id;
        p1.open_asks.push_back(std::move(ask));
        pre_ask_state_[p1.id] = PaneState::Working;
        append_event_locked(p1, "ask", "Apply Postgres TLS 1.3 pool config", ask_id);
        p1.unread_count = 1;

        sp.panes.push_back(std::move(p1));
        spaces_.push_back(std::move(sp));
    }

    for (auto& sp : spaces_) {
        for (auto& p : sp.panes) {
            if (p.created_at_ms <= 0) p.created_at_ms = p.last_active_ms > 0 ? p.last_active_ms : now;
            if (p.last_active_ms <= 0) p.last_active_ms = now;
            if (p.session_id.empty()) p.session_id = p.id;
            if (p.turn_id.empty()) {
                p.turn_seq = 1;
                p.turn_id = "turn-1";
            }
        }
    }

    ++revision_;
}

uint64_t SpaceManager::parse_suffix_number(const std::string& id, const std::string& prefix) {
    if (id.size() <= prefix.size() || id.compare(0, prefix.size(), prefix) != 0) return 0;
    uint64_t val = 0;
    for (size_t i = prefix.size(); i < id.size(); ++i) {
        if (id[i] < '0' || id[i] > '9') return 0;
        val = val * 10 + static_cast<uint64_t>(id[i] - '0');
    }
    return val;
}

void SpaceManager::trim_events_locked(PaneSession& p) {
    if (p.events.size() > kMaxPaneEvents) {
        const size_t excess = p.events.size() - kMaxPaneEvents;
        p.events.erase(p.events.begin(),
                       p.events.begin() + static_cast<std::ptrdiff_t>(excess));
    }
}

void SpaceManager::record_decided_ask_locked(PaneSession& p, AskOutcome outcome) {
    p.decided_asks.push_back(std::move(outcome));
    if (p.decided_asks.size() > kMaxDecidedAsks) {
        const size_t excess = p.decided_asks.size() - kMaxDecidedAsks;
        p.decided_asks.erase(p.decided_asks.begin(),
                             p.decided_asks.begin() + static_cast<std::ptrdiff_t>(excess));
    }
}

void SpaceManager::prune_resolved_asks_locked(PaneSession& p) {
    p.open_asks.erase(
        std::remove_if(p.open_asks.begin(), p.open_asks.end(),
                       [](const PaneAsk& a) { return a.resolved; }),
        p.open_asks.end());
}

bool SpaceManager::is_input_settled_locked(const PaneSession& p, const std::string& input_id) {
    return std::find(p.settled_input_ids.begin(), p.settled_input_ids.end(), input_id) !=
           p.settled_input_ids.end();
}

void SpaceManager::record_settled_input_locked(PaneSession& p, const std::string& input_id) {
    if (input_id.empty()) return;
    p.settled_input_ids.push_back(input_id);
    static constexpr size_t kMaxSettledIds = 64u;
    if (p.settled_input_ids.size() > kMaxSettledIds) {
        const size_t excess = p.settled_input_ids.size() - kMaxSettledIds;
        p.settled_input_ids.erase(p.settled_input_ids.begin(),
                                  p.settled_input_ids.begin() + static_cast<std::ptrdiff_t>(excess));
    }
}

std::vector<PaneAskOption> SpaceManager::build_structured_options(const std::string& kind,
                                                                  const std::vector<std::string>& options) {
    std::vector<PaneAskOption> out;
    if (kind == "permission") {
        if (options.empty()) {
            out.push_back({"allow", "Permitir 1x", "allow"});
            out.push_back({"allow_always", "Permitir na sessao", "allow-always"});
            out.push_back({"deny", "Negar", "deny"});
            return out;
        }
        std::set<std::string> used_ids;
        for (size_t i = 0; i < options.size() && out.size() < 6u; ++i) {
            const std::string& label = options[i];
            const std::string low    = to_lower_ascii(label);
            std::string oid;
            std::string eff;
            if (low == "allow_always" || low == "allow-always" || low == "allow_session" ||
                low == "allow-session" || low.find("sess") != std::string::npos ||
                low.find("always") != std::string::npos) {
                oid = "allow_always";
                eff = "allow-always";
            } else if (low == "allow" || low == "approve" || low == "accept" || low == "yes" ||
                       low == "permitir 1x" || low == "permitir" || low.rfind("permitir 1", 0) == 0) {
                oid = "allow";
                eff = "allow";
            } else if (low == "cancel" || low == "cancelar") {
                oid = "cancel";
                eff = "cancel";
            } else if (low == "deny" || low == "reject" || low == "discard" || low == "no" ||
                       low == "negar" || low == "recusar") {
                oid = "deny";
                eff = "deny";
            } else {
                oid = "opt-" + std::to_string(i + 1);
                eff = (i == 0) ? "allow" : "deny";
            }
            if (!used_ids.insert(oid).second) {
                oid = "opt-" + std::to_string(i + 1);
                used_ids.insert(oid);
            }
            out.push_back({oid, label, eff});
        }
        return out;
    }

    if (kind == "choice" || kind == "diff") {
        for (size_t i = 0; i < options.size() && out.size() < 8u; ++i) {
            out.push_back({"opt-" + std::to_string(i + 1), options[i], ""});
        }
    }
    return out;
}

std::string SpaceManager::next_space_id_locked() {
    return "sp" + std::to_string(next_space_num_++);
}

std::string SpaceManager::next_pane_id_locked(const std::string& space_id) {
    auto it = next_pane_seq_by_space_.find(space_id);
    uint64_t seq = 1;
    if (it == next_pane_seq_by_space_.end()) {
        next_pane_seq_by_space_[space_id] = 2;
    } else {
        seq = it->second++;
    }
    return space_id + ":p" + std::to_string(seq);
}

std::string SpaceManager::next_ask_id_locked() {
    return "ask-" + std::to_string(next_ask_num_++);
}

std::string SpaceManager::next_tool_call_id_locked() {
    if (!runtime_nonce_.empty()) {
        return "tc-" + runtime_nonce_ + "-" + std::to_string(next_ask_num_++);
    }
    return "tc-" + std::to_string(next_ask_num_++);
}

std::vector<Space>::iterator SpaceManager::find_space_locked(const std::string& space_id) {
    for (auto it = spaces_.begin(); it != spaces_.end(); ++it) {
        if (it->id == space_id) return it;
    }
    return spaces_.end();
}

PaneSession* SpaceManager::find_pane_locked(const std::string& pane_id) {
    for (auto& sp : spaces_) {
        for (auto& p : sp.panes) {
            if (p.id == pane_id) return &p;
        }
    }
    return nullptr;
}

const PaneSession* SpaceManager::find_pane_locked(const std::string& pane_id) const {
    for (const auto& sp : spaces_) {
        for (const auto& p : sp.panes) {
            if (p.id == pane_id) return &p;
        }
    }
    return nullptr;
}

std::string SpaceManager::first_pane_id_locked() const {
    for (const auto& sp : spaces_) {
        if (!sp.panes.empty()) return sp.panes.front().id;
    }
    return "";
}

uint64_t SpaceManager::append_event_locked(PaneSession& p,
                                           const std::string& kind,
                                           const std::string& text,
                                           const std::string& ask_id) {
    PaneEvent ev;
    ev.kind   = kind;
    ev.text   = text;
    ev.ask_id = ask_id;
    return append_event_struct_locked(p, std::move(ev));
}

uint64_t SpaceManager::append_event_struct_locked(PaneSession& p, PaneEvent ev) {
    ev.seq = p.next_event_seq++;
    if (ev.timestamp_ms <= 0) ev.timestamp_ms = spaces_now_ms();
    if (ev.item_id.empty()) {
        ev.item_id = runtime_nonce_.empty()
                         ? ("ev-" + std::to_string(ev.seq))
                         : ("ev-" + runtime_nonce_ + "-" + std::to_string(ev.seq));
    }

    const std::string kind = ev.kind;
    p.events.push_back(std::move(ev));
    trim_events_locked(p);
    p.last_active_ms = p.events.back().timestamp_ms;

    if (!active_pane_id_.empty() && p.id != active_pane_id_ &&
        (kind == "reply" || kind == "markdown" || kind == "ask" || kind == "notice")) {
        ++p.unread_count;
    }
    return p.events.back().seq;
}

void SpaceManager::finalize_open_partials_locked(PaneSession& p) {
    // Find every item_id whose most recent event has partial == true (WIRE.md §7.5 & §7.15)
    std::vector<std::string> order;
    std::map<std::string, PaneEvent> latest;
    for (const auto& ev : p.events) {
        if (ev.kind == "reply" || ev.kind == "markdown" || ev.kind == "thinking" || ev.kind == "notice") {
            const std::string iid = ev.item_id.empty() ? ("ev-" + std::to_string(ev.seq)) : ev.item_id;
            if (latest.find(iid) == latest.end()) {
                order.push_back(iid);
            }
            latest[iid] = ev;
        }
    }
    for (const auto& iid : order) {
        const auto& ev = latest[iid];
        if (!ev.partial) continue;
        PaneEvent fin;
        fin.kind    = ev.kind;
        fin.item_id = iid;
        fin.text    = ev.text;
        fin.partial = false;
        append_event_struct_locked(p, std::move(fin));
    }
}

void SpaceManager::close_open_asks_stopped_locked(PaneSession& p, const std::string& decided_by) {
    const int64_t now_ms = spaces_now_ms();
    for (auto& a : p.open_asks) {
        if (a.resolved) continue;
        a.resolved = true;
        ++a.revision;

        AskOutcome outcome;
        outcome.ask_id        = a.id;
        outcome.decided_by    = decided_by;
        outcome.decided_at_ms = now_ms;
        record_decided_ask_locked(p, outcome);

        PaneEvent ev;
        ev.kind          = "ask-closed";
        ev.ask_id        = a.id;
        ev.closed_by     = "stopped";
        ev.decided_by    = decided_by;
        ev.decided_at_ms = now_ms;
        ev.waited_ms     = (a.created_at_ms > 0 && now_ms >= a.created_at_ms)
                               ? (now_ms - a.created_at_ms)
                               : 0;
        append_event_struct_locked(p, std::move(ev));
    }
    prune_resolved_asks_locked(p);
}

bool SpaceManager::expire_overdue_asks_pane_locked(PaneSession& p, int64_t now_ms) {
    bool expired_any = false;
    for (auto& a : p.open_asks) {
        if (a.resolved) continue;
        if (a.expires_at_ms > 0 && now_ms >= a.expires_at_ms) {
            a.resolved = true;
            ++a.revision;
            expired_any = true;

            AskOutcome outcome;
            outcome.ask_id        = a.id;
            outcome.decided_by    = "timeout";
            outcome.decided_at_ms = now_ms;
            record_decided_ask_locked(p, outcome);

            PaneEvent ev;
            ev.kind          = "ask-closed";
            ev.ask_id        = a.id;
            ev.closed_by     = "stopped";
            ev.decided_by    = "timeout";
            ev.decided_at_ms = now_ms;
            ev.waited_ms     = (a.created_at_ms > 0 && now_ms >= a.created_at_ms)
                                   ? (now_ms - a.created_at_ms)
                                   : 0;
            append_event_struct_locked(p, std::move(ev));
        }
    }
    if (expired_any) {
        prune_resolved_asks_locked(p);
    }
    if (expired_any && !has_any_unresolved_ask(p) && p.state == PaneState::Waiting) {
        auto st_it = pre_ask_state_.find(p.id);
        PaneState next_st = PaneState::Working;
        if (st_it != pre_ask_state_.end()) {
            next_st = st_it->second;
            pre_ask_state_.erase(st_it);
        }
        p.state = next_st;
        append_event_locked(p, "state", pane_state_name(next_st), "");
    }
    return expired_any;
}

void SpaceManager::archive_closed_pane_locked(const Space& sp, const PaneSession& p, int64_t now_ms) {
    // Replace any previous archived copy of the same conversation id
    const std::string cid = p.session_id.empty() ? p.id : p.session_id;
    closed_conversations_.erase(
        std::remove_if(closed_conversations_.begin(), closed_conversations_.end(),
                       [&](const ClosedConversation& c) {
                           const std::string existing_cid = c.pane.session_id.empty() ? c.pane.id : c.pane.session_id;
                           return existing_cid == cid || c.pane.id == p.id;
                       }),
        closed_conversations_.end());

    ClosedConversation cc;
    cc.pane            = p;
    cc.space_id        = sp.id;
    cc.space_name      = sp.name;
    cc.space_repo_path = sp.repo_path;
    cc.space_branch    = sp.branch;
    cc.tab_id          = sp.id + "-main";
    cc.ended_at_ms     = now_ms;
    closed_conversations_.push_back(std::move(cc));
}

} // namespace wh
