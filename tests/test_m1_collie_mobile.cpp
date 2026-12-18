// Comprehensive tests for Workstream M1: Collie Mobile durable-wire v1 Full Contract.
// Exercises a real CollieDurableServer (AF_UNIX + loopback HTTP) with make_collie_space_adapter():
//   - GET /session/v1/hello (plural caps, terminal: false, host.name sanitization & <= 64B cap)
//   - GET /session/v1/snapshot:
//       * workspaces (absolute cwd), tabs, starters, panes with lastActiveAt (>0), turnId, sessionId
//       * state == "waiting" when openAsks non-empty; structured Ask with toolCallId/itemId/options
//       * allow-always included over Unix socket (1A) and OMITTED over HTTP/TLS (1B)
//       * Belt actions (<= 4 buttons, label <= 16 chars, official icons), badge, progress, subtitle
//   - GET /session/v1/pane/:id/events:
//       * WIRE.md EventsReply: epoch, events, next, reset: true + reset..items..asks..state..synced
//       * SessionEvent type: "item" with ISO 8601 UTC ts, partial: true streaming & finalization
//       * item kinds: user (with requestId), reply, markdown, thinking, notice, code, link, tool
//       * Control char & bidi stripping, >32 KiB markdown & >64 KiB plain truncation
//   - POST /pane/:id/answer: object { optionId } -> { result: "taken" }, 409 stale, 400 bad-option,
//     409 decided (with outcome), 200 too-late
//   - POST /pane/:id/send & /abort: turnId increment & 409 stale, settled (unanswered/aborted),
//     partial item finalization, NO synthetic "Aborted" notice item, replayed:true & request-id-reused
//   - POST /pane/:id/action, POST /rename (workspace & tab), POST /close, GET /conversations,
//     GET /conversation/:id/items, POST /reopen

#include "harness/collie_bridge.hpp"
#include "harness/collie_spaces_adapter.hpp"
#include "harness/spaces.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_tests_run    = 0;
int g_tests_passed = 0;
int g_tests_failed = 0;

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        ++g_tests_run;                                                                        \
        if (cond) {                                                                           \
            ++g_tests_passed;                                                                 \
        } else {                                                                              \
            ++g_tests_failed;                                                                 \
            std::fprintf(stderr, "[FAIL] %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__,      \
                         #cond);                                                              \
        }                                                                                     \
    } while (0)

struct ClientResp {
    int status = 0;
    std::map<std::string, std::string> headers;
    std::string body;
    bool ok = false;
};

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool send_all_client(int fd, const std::string& data) {
    size_t off = 0;
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    while (off < data.size()) {
        ssize_t n = ::send(fd, data.data() + off, data.size() - off, flags);
        if (n > 0) {
            off += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

ClientResp do_http(int fd,
                   const std::string& method,
                   const std::string& target,
                   const std::vector<std::pair<std::string, std::string>>& headers,
                   const std::string& body) {
    ClientResp res;
    std::string req;
    req.reserve(256 + body.size());
    req += method + " " + target + " HTTP/1.1\r\n";
    req += "Host: localhost\r\n";
    for (const auto& [k, v] : headers) {
        req += k + ": " + v + "\r\n";
    }
    if (!body.empty()) {
        req += "Content-Type: application/json\r\n";
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "Connection: close\r\n\r\n";
    req += body;

    (void)send_all_client(fd, req);

    std::string raw;
    char buf[8192];
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            raw.append(buf, static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    ::close(fd);

    size_t hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string::npos) return res;
    size_t line_end = raw.find("\r\n");
    if (line_end == std::string::npos) return res;
    std::string status_line = raw.substr(0, line_end);
    size_t sp1 = status_line.find(' ');
    if (sp1 == std::string::npos) return res;
    res.status = std::atoi(status_line.c_str() + sp1 + 1);

    size_t pos = line_end + 2;
    while (pos < hdr_end) {
        size_t next = raw.find("\r\n", pos);
        if (next == std::string::npos || next > hdr_end) break;
        std::string hline = raw.substr(pos, next - pos);
        size_t colon = hline.find(':');
        if (colon != std::string::npos) {
            res.headers[to_lower(trim(hline.substr(0, colon)))] = trim(hline.substr(colon + 1));
        }
        pos = next + 2;
    }

    res.body = raw.substr(hdr_end + 4);
    res.ok = true;
    return res;
}

ClientResp unix_request(const std::string& sock_path,
                        const std::string& method,
                        const std::string& target,
                        const std::vector<std::pair<std::string, std::string>>& headers = {},
                        const std::string& body = "") {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return {};
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return {};
    }
    return do_http(fd, method, target, headers, body);
}

ClientResp tcp_request(const std::string& host,
                       int port,
                       const std::string& method,
                       const std::string& target,
                       const std::vector<std::pair<std::string, std::string>>& headers = {},
                       const std::string& body = "") {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return {};
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(static_cast<uint16_t>(port));
    ::inet_pton(AF_INET, host.c_str(), &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return {};
    }
    return do_http(fd, method, target, headers, body);
}

bool is_valid_utf8(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80u) {
            ++i;
        } else if ((c & 0xE0u) == 0xC0u) {
            if (i + 1 >= s.size()) return false;
            if ((static_cast<unsigned char>(s[i + 1]) & 0xC0u) != 0x80u) return false;
            i += 2;
        } else if ((c & 0xF0u) == 0xE0u) {
            if (i + 2 >= s.size()) return false;
            if ((static_cast<unsigned char>(s[i + 1]) & 0xC0u) != 0x80u) return false;
            if ((static_cast<unsigned char>(s[i + 2]) & 0xC0u) != 0x80u) return false;
            i += 3;
        } else if ((c & 0xF8u) == 0xF0u) {
            if (i + 3 >= s.size()) return false;
            if ((static_cast<unsigned char>(s[i + 1]) & 0xC0u) != 0x80u) return false;
            if ((static_cast<unsigned char>(s[i + 2]) & 0xC0u) != 0x80u) return false;
            if ((static_cast<unsigned char>(s[i + 3]) & 0xC0u) != 0x80u) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

size_t utf8_codepoints(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0u) != 0x80u) ++n;
    }
    return n;
}

bool is_iso8601_utc(const std::string& ts) {
    // YYYY-MM-DDTHH:MM:SS.mmmZ (24 chars)
    return ts.size() == 24 && ts[4] == '-' && ts[7] == '-' && ts[10] == 'T' &&
           ts[13] == ':' && ts[16] == ':' && ts[19] == '.' && ts[23] == 'Z';
}

const wh::Json* find_pane_by_id(const wh::Json& snap, const std::string& id) {
    if (!snap.has("panes") || !snap.get("panes").is_array()) return nullptr;
    for (const auto& pj : snap.get("panes").as_arr()) {
        if (pj.get("id").as_str() == id) return &pj;
    }
    return nullptr;
}

void test_mobile_snapshot_events_and_actions() {
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / ("wh_m1_collie_" + std::to_string(::getpid()));
    fs::path sock = dir / "collie.sock";
    std::error_code ec;
    fs::remove_all(dir, ec);

    wh::SpaceManager mgr;
    std::string sp1 = mgr.add_space("warpgrid", "/tmp/warpgrid", "main", true);
    std::string sp2 = mgr.add_space(
        "super-long-workspace-name-for-collie-mobile-starter-label-truncation-check-0123456789",
        "/tmp/longspace", "feat/mobile", true);

    std::string p_normal  = mgr.add_pane(sp1, "p1", "claude-cli", "claude-sonnet-4", "main");
    std::string p_loop    = mgr.add_pane(sp1, "p2", "codex-cli", "gpt-5", "fix/loop");
    std::string p_handoff = mgr.add_pane(sp1, "p3", "warpgrid", "Qwen3-8B", "feat/kv");
    std::string p_due     = mgr.add_pane(sp2, "p1", std::string(90, 'h'), "DeepSeek-V3", "feat/mobile");

    // 1. Normal pane: CTX 62%, Hit 96%, Claude Pessoal profile + permission ask
    std::string open_ask_id;
    {
        wh::CockpitSnapshot ck;
        ck.effective_ctx_pct    = 62.0f;
        ck.cache_hit_pct        = 96.0f;
        ck.verdict              = wh::CockpitVerdict::Ok;
        ck.zone                 = wh::Zone::Yellow;
        ck.active_profile_label = "Claude Pessoal";
        mgr.update_pane_cockpit(p_normal, ck);
        open_ask_id = mgr.open_pane_ask(p_normal, "permission", "Apply diff?", "Allow editing src/main.cpp?",
                                        {"Permitir 1x", "Permitir na sessao", "Negar"});
        CHECK(open_ask_id.size() == 32u); // SHA-256 first 32 hex chars
    }

    // 2. Loop pane: LOOP! badge + over-100 progress clamping + long UTF-8 title
    {
        wh::CockpitSnapshot ck;
        ck.effective_ctx_pct    = 135.0f;
        ck.cache_hit_pct        = 42.0f;
        ck.verdict              = wh::CockpitVerdict::Loop;
        ck.zone                 = wh::Zone::Red;
        ck.active_profile_label = "Codex Trabalho";
        mgr.update_pane_cockpit(p_loop, ck);
        mgr.mutate_pane(p_loop, [](wh::PaneSession& ps) {
            ps.title = "Correção crítica de sincronização de sessão com múltiplos caracteres UTF-8 "
                       "acentuação ação coração programação revisão validação finalização";
        });
    }

    // 3. Handoff verdict pane: HANDOFF badge + negative ctx clamping
    {
        wh::CockpitSnapshot ck;
        ck.effective_ctx_pct = -5.0f;
        ck.cache_hit_pct     = 88.0f;
        ck.verdict           = wh::CockpitVerdict::Handoff;
        ck.zone              = wh::Zone::Orange;
        mgr.update_pane_cockpit(p_handoff, ck);
    }

    // 4. handoff_due == true even when verdict == Ok -> HANDOFF badge
    {
        wh::CockpitSnapshot ck;
        ck.effective_ctx_pct = 48.0f;
        ck.cache_hit_pct     = 99.0f;
        ck.verdict           = wh::CockpitVerdict::Ok;
        ck.handoff_due       = true;
        mgr.update_pane_cockpit(p_due, ck);
    }

    // Populate pane events on p_normal for rich WIRE.md v1 verification
    uint64_t seq_user   = mgr.append_pane_event(p_normal, "user", "Explain the cache hit rate");
    uint64_t seq_md     = mgr.append_pane_event(p_normal, "reply", "## Result\n```cpp\nint x=1;\n```");
    uint64_t seq_plain  = mgr.append_pane_event(p_normal, "reply", "All 42 tests passed cleanly.");
    uint64_t seq_bullet = mgr.append_pane_event(p_normal, "reply", "- item one\n- item two");
    uint64_t seq_bold   = mgr.append_pane_event(p_normal, "reply", "Fixed **critical** bug.");
    uint64_t seq_linkmd = mgr.append_pane_event(p_normal, "reply", "See [adapter](include/harness/collie_spaces_adapter.hpp)");
    uint64_t seq_think  = mgr.append_pane_event(p_normal, "thinking", "Checking \x07\x1b[31mtokens\r\n\tline2\x7f");
    uint64_t seq_notice = mgr.append_pane_event(p_normal, "notice", "Checkpoint\x01 saved\n\tok");

    // Rich WIRE.md items: code, link (valid https & invalid http dropped), tool
    uint64_t seq_code = mgr.upsert_pane_item(p_normal, "code-1", "code", "int main() { return 0; }", false, "", "cpp");
    uint64_t seq_link_ok = mgr.upsert_pane_item(p_normal, "link-ok", "link", "", false, "", "",
                                                "https://example.com/docs", "Docs");
    uint64_t seq_link_bad = mgr.upsert_pane_item(p_normal, "link-bad", "link", "", false, "", "",
                                                 "http://insecure.local/x", "Bad");
    uint64_t seq_tool = mgr.upsert_pane_tool_item(p_normal, "tool-1", "read_file",
                                                  "src/main.cpp", "done", "42 lines read");

    // Oversized > 32 KiB markdown reply & > 64 KiB plain reply
    std::string big_md = "## Report\n```cpp\n";
    while (big_md.size() < 40000u) big_md += "ação_";
    big_md += "\n```";
    uint64_t seq_big_md = mgr.append_pane_event(p_normal, "reply", big_md);
    std::string big_plain(70000u, 'z');
    uint64_t seq_big_plain = mgr.append_pane_event(p_normal, "reply", big_plain);
    CHECK(seq_user > 0 && seq_md > seq_user && seq_code > seq_notice &&
          seq_link_ok > seq_code && seq_link_bad > seq_link_ok && seq_tool > seq_link_bad &&
          seq_big_plain > seq_big_md);

    // Track remote action invocations
    std::mutex act_mu;
    std::map<std::string, int> act_counts;
    wh::CollieSpaceHooks hooks;
    hooks.supports_steer = true;
    hooks.on_remote_action = [&](const std::string& pid, const std::string& action_id, std::string& note) -> bool {
        std::lock_guard<std::mutex> lk(act_mu);
        if (pid != p_normal) {
            note = "action refused on non-primary pane";
            return false;
        }
        ++act_counts[action_id];
        note = "Mobile action ok: " + action_id;
        return true;
    };

    wh::CollieDurableServer srv;
    std::string err;
    CHECK(srv.start_unix(sock.string(), wh::make_collie_space_adapter(mgr, "cg-har", hooks), err));
    CHECK(err.empty());
    srv.set_ready(true);

    const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};

    // --- 1. GET /session/v1/hello ---
    {
        auto r = unix_request(sock.string(), "GET", "/session/v1/hello");
        CHECK(r.ok && r.status == 200);
        wh::Json j;
        CHECK(wh::Json::try_parse(r.body, j));
        CHECK(j.get("service").as_str() == "collie-durable");
        CHECK(j.get("host").get("name").as_str() == "cg-har");
        CHECK(j.get("ready").as_bool(false) == true);
        const auto& caps = j.get("caps");
        CHECK(caps.get("asks").as_bool(false) == true);
        CHECK(caps.get("starters").as_bool(false) == true);
        CHECK(caps.get("send").as_bool(false) == true);
        CHECK(caps.get("steer").as_bool(false) == true);
        CHECK(caps.get("abort").as_bool(false) == true);
        CHECK(caps.get("rename").as_bool(false) == true);
        CHECK(caps.get("close").as_bool(false) == true);
        CHECK(caps.get("actions").as_bool(false) == true);
        CHECK(caps.get("history").as_bool(false) == true);
        CHECK(caps.get("reopen").as_bool(false) == true);
        CHECK(caps.get("terminal").as_bool(true) == false);
    }

    // --- 2. GET /session/v1/snapshot ---
    std::string p_normal_turn_id;
    {
        auto r = unix_request(sock.string(), "GET", "/session/v1/snapshot", v1);
        CHECK(r.ok && r.status == 200);
        wh::Json snap;
        CHECK(wh::Json::try_parse(r.body, snap));

        const std::set<std::string> official_icons = {
            "play", "pause", "check", "x", "refresh", "archive",
            "flag", "star", "send", "note", "search", "more"
        };

        CHECK(snap.get("workspaces").is_array() && snap.get("workspaces").as_arr().size() == 2u);
        CHECK(snap.get("workspaces").as_arr()[0].get("cwd").as_str() == "/tmp/warpgrid");

        CHECK(snap.get("starters").is_array() && snap.get("starters").as_arr().size() == 2u);
        for (const auto& st : snap.get("starters").as_arr()) {
            std::string lbl = st.get("label").as_str();
            CHECK(!lbl.empty() && lbl.size() <= 64u && is_valid_utf8(lbl));
        }

        CHECK(snap.get("panes").is_array() && snap.get("panes").as_arr().size() == 4u);
        for (const auto& pj : snap.get("panes").as_arr()) {
            std::string title   = pj.get("title").as_str();
            std::string harness = pj.get("harness").as_str();
            std::string sub     = pj.get("subtitle").as_str();
            CHECK(!title.empty() && title.size() <= 256u && is_valid_utf8(title));
            CHECK(!harness.empty() && harness.size() <= 64u && is_valid_utf8(harness));
            CHECK(!sub.empty() && utf8_codepoints(sub) <= 120u && is_valid_utf8(sub));
            // WIRE.md required Pane fields: lastActiveAt (>0), turnId, openAsks
            CHECK(pj.get("lastActiveAt").as_int(0) > 1000000000000LL);
            CHECK(!pj.get("turnId").as_str().empty());
            CHECK(!pj.get("sessionId").as_str().empty());
            CHECK(pj.has("openAsks") && pj.get("openAsks").is_array());

            CHECK(pj.has("badge") && pj.get("badge").is_object());
            std::string btxt = pj.get("badge").get("text").as_str();
            CHECK(!btxt.empty() && utf8_codepoints(btxt) <= 12u);

            CHECK(pj.has("progress") && pj.get("progress").is_object());
            const auto& prog = pj.get("progress");
            CHECK(prog.get("kind").as_str() == "percent");
            int64_t pval = prog.get("value").as_int(-1);
            CHECK(pval >= 0 && pval <= 100);
            std::string plbl = prog.get("label").as_str();
            CHECK(!plbl.empty() && utf8_codepoints(plbl) <= 60u && is_valid_utf8(plbl));

            CHECK(pj.has("actions") && pj.get("actions").is_array());
            const auto& acts = pj.get("actions").as_arr();
            CHECK(acts.size() == 4u);
            for (const auto& a : acts) {
                std::string aid   = a.get("id").as_str();
                std::string albl  = a.get("label").as_str();
                std::string aicon = a.get("icon").as_str();
                CHECK(!aid.empty());
                CHECK(!albl.empty() && utf8_codepoints(albl) <= 16u);
                CHECK(official_icons.count(aicon) == 1u);
            }
        }

        const wh::Json* jn = find_pane_by_id(snap, p_normal);
        CHECK(jn != nullptr);
        if (jn) {
            p_normal_turn_id = jn->get("turnId").as_str();
            CHECK(p_normal_turn_id == "turn-1");
            CHECK(jn->get("state").as_str() == "waiting"); // openAsks non-empty forces waiting!
            CHECK(jn->get("title").as_str() == "warpgrid / p1");
            CHECK(jn->get("harness").as_str() == "claude-cli");
            CHECK(jn->get("subtitle").as_str() == "Claude Pessoal · main · OK · Hit 96%");
            CHECK(jn->get("badge").get("text").as_str() == "CTX 62%");
            CHECK(jn->get("progress").get("value").as_int() == 62);
            CHECK(jn->get("progress").get("label").as_str() == "CTX 62% · Hit 96%");

            // Structured WIRE.md Ask on openAsks (with allow-always on Unix socket!)
            CHECK(jn->get("openAsks").as_arr().size() == 1u);
            const auto& ask = jn->get("openAsks").as_arr()[0];
            CHECK(ask.get("id").as_str() == open_ask_id);
            CHECK(ask.get("kind").as_str() == "permission");
            CHECK(!ask.get("toolCallId").as_str().empty());
            CHECK(!ask.get("itemId").as_str().empty());
            CHECK(ask.get("revision").as_int() == 1);
            CHECK(ask.get("title").as_str() == "Apply diff?");
            CHECK(ask.get("reason").as_str() == "Allow editing src/main.cpp?");
            const auto& opts = ask.get("options").as_arr();
            CHECK(opts.size() == 3u);
            CHECK(opts[0].get("id").as_str() == "allow"        && opts[0].get("effect").as_str() == "allow");
            CHECK(opts[1].get("id").as_str() == "allow_always" && opts[1].get("effect").as_str() == "allow-always");
            CHECK(opts[2].get("id").as_str() == "deny"         && opts[2].get("effect").as_str() == "deny");
        }

        const wh::Json* jl = find_pane_by_id(snap, p_loop);
        CHECK(jl != nullptr);
        if (jl) {
            CHECK(jl->get("badge").get("text").as_str() == "LOOP!");
            CHECK(jl->get("progress").get("value").as_int() == 100);
            std::string lsub = jl->get("subtitle").as_str();
            CHECK(utf8_codepoints(lsub) <= 120u && is_valid_utf8(lsub));
            CHECK(lsub.size() >= 3u && lsub.substr(lsub.size() - 3u) == "\xE2\x80\xA6");
        }

        const wh::Json* jh = find_pane_by_id(snap, p_handoff);
        CHECK(jh != nullptr);
        if (jh) {
            CHECK(jh->get("badge").get("text").as_str() == "HANDOFF");
            CHECK(jh->get("progress").get("value").as_int() == 0);
        }

        const wh::Json* jd = find_pane_by_id(snap, p_due);
        CHECK(jd != nullptr);
        if (jd) {
            CHECK(jd->get("badge").get("text").as_str() == "HANDOFF");
            CHECK(jd->get("harness").as_str().size() <= 64u);
        }
    }

    // --- 2b. Verify allow-always is OMITTED over HTTP/TLS (WIRE.md §1B / §7.3)! ---
    {
        wh::CollieDurableServer http_srv;
        std::string herr;
        const std::string tok = "http-transport-secret-token-0123456789";
        CHECK(http_srv.start_http("127.0.0.1", 0, tok, wh::make_collie_space_adapter(mgr, "http-host"), herr));
        http_srv.set_ready(true);

        auto rh = tcp_request("127.0.0.1", http_srv.bound_port(), "GET", "/session/v1/snapshot",
                              {{"Authorization", "Bearer " + tok}, {"X-Collie-Session", "1"}});
        CHECK(rh.ok && rh.status == 200);
        wh::Json hsnap;
        CHECK(wh::Json::try_parse(rh.body, hsnap));
        const wh::Json* hjn = find_pane_by_id(hsnap, p_normal);
        CHECK(hjn != nullptr);
        if (hjn) {
            const auto& hopts = hjn->get("openAsks").as_arr()[0].get("options").as_arr();
            CHECK(hopts.size() == 2u); // allow + deny ONLY; allow-always omitted!
            for (const auto& o : hopts) {
                CHECK(o.get("effect").as_str() != "allow-always");
            }
        }
        // Attempting to answer allow_always over HTTP must be rejected with 400 bad-option!
        auto rbad = tcp_request("127.0.0.1", http_srv.bound_port(), "POST",
                                "/session/v1/pane/" + p_normal + "/answer",
                                {{"Authorization", "Bearer " + tok}, {"X-Collie-Session", "1"}},
                                R"({"requestId":"http-aa-1","askId":")" + open_ask_id +
                                R"(","revision":1,"answer":{"optionId":"allow_always"}})");
        CHECK(rbad.ok && rbad.status == 400);
        wh::Json jbad;
        CHECK(wh::Json::try_parse(rbad.body, jbad) && jbad.get("code").as_str() == "bad-option");

        http_srv.stop();
    }

    // --- 3. GET /session/v1/pane/:id/events (WIRE.md reset view + item kinds + ISO-8601 ts) ---
    uint64_t cursor_after_reset = 0;
    {
        auto r = unix_request(sock.string(), "GET",
                              "/session/v1/pane/" + p_normal + "/events?after=0&epoch=" + srv.epoch(),
                              v1);
        CHECK(r.ok && r.status == 200);
        wh::Json ej;
        CHECK(wh::Json::try_parse(r.body, ej));
        CHECK(ej.get("epoch").as_str() == srv.epoch());
        CHECK(ej.get("reset").as_bool(false) == true);
        cursor_after_reset = static_cast<uint64_t>(ej.get("next").as_int(0));
        CHECK(cursor_after_reset >= seq_big_plain);

        const auto& evs = ej.get("events").as_arr();
        CHECK(evs.size() >= 10u);
        CHECK(evs.front().get("type").as_str() == "reset");
        CHECK(evs.back().get("type").as_str() == "synced");
        CHECK(evs[evs.size() - 2].get("type").as_str() == "state");
        CHECK(evs[evs.size() - 2].get("state").as_str() == "waiting");
        CHECK(evs[evs.size() - 3].get("type").as_str() == "ask");
        CHECK(evs[evs.size() - 3].get("ask").get("id").as_str() == open_ask_id);

        std::map<std::string, wh::Json> items_by_id;
        for (const auto& ev : evs) {
            if (ev.get("type").as_str() == "item") {
                const auto& item = ev.get("item");
                CHECK(is_iso8601_utc(item.get("ts").as_str()));
                items_by_id[item.get("id").as_str()] = item;
            }
        }

        CHECK(items_by_id["ev-" + std::to_string(seq_user)].get("kind").as_str() == "user");
        CHECK(items_by_id["ev-" + std::to_string(seq_md)].get("kind").as_str() == "markdown");
        CHECK(items_by_id["ev-" + std::to_string(seq_plain)].get("kind").as_str() == "reply");
        CHECK(items_by_id["ev-" + std::to_string(seq_bullet)].get("kind").as_str() == "markdown");
        CHECK(items_by_id["ev-" + std::to_string(seq_bold)].get("kind").as_str() == "markdown");
        CHECK(items_by_id["ev-" + std::to_string(seq_linkmd)].get("kind").as_str() == "markdown");
        CHECK(items_by_id["ev-" + std::to_string(seq_think)].get("kind").as_str() == "thinking");
        CHECK(items_by_id["ev-" + std::to_string(seq_notice)].get("kind").as_str() == "notice");

        // Code, link (valid https kept, invalid http dropped), and tool items!
        CHECK(items_by_id["code-1"].get("kind").as_str() == "code");
        CHECK(items_by_id["code-1"].get("lang").as_str() == "cpp");
        CHECK(items_by_id["link-ok"].get("kind").as_str() == "link");
        CHECK(items_by_id["link-ok"].get("href").as_str() == "https://example.com/docs");
        CHECK(items_by_id["link-ok"].get("label").as_str() == "Docs");
        CHECK(items_by_id.find("link-bad") == items_by_id.end()); // non-https link dropped!
        CHECK(items_by_id["tool-1"].get("kind").as_str() == "tool");
        CHECK(items_by_id["tool-1"].get("status").as_str() == "done");
        CHECK(items_by_id["tool-1"].get("tool").get("kind").as_str() == "other");
        CHECK(items_by_id["tool-1"].get("tool").get("name").as_str() == "read_file");
        CHECK(items_by_id["tool-1"].get("tool").get("output").as_str() == "42 lines read");

        // Control chars stripped while '\n' and '\t' preserved
        std::string think_txt = items_by_id["ev-" + std::to_string(seq_think)].get("text").as_str();
        CHECK(think_txt == "Checking [31mtokens\n\tline2");
        std::string notice_txt = items_by_id["ev-" + std::to_string(seq_notice)].get("text").as_str();
        CHECK(notice_txt == "Checkpoint saved\n\tok");

        // > 32 KiB markdown truncated <= 32768B, valid UTF-8, ending with '…'
        std::string big_md_out = items_by_id["ev-" + std::to_string(seq_big_md)].get("text").as_str();
        CHECK(big_md_out.size() <= 32768u && big_md_out.size() > 32000u && is_valid_utf8(big_md_out));
        CHECK(big_md_out.substr(big_md_out.size() - 3u) == "\xE2\x80\xA6");

        // > 64 KiB plain reply truncated == 65536B, valid UTF-8, ending with '…'
        std::string big_plain_out = items_by_id["ev-" + std::to_string(seq_big_plain)].get("text").as_str();
        CHECK(big_plain_out.size() == 65536u && is_valid_utf8(big_plain_out));
        CHECK(big_plain_out.substr(big_plain_out.size() - 3u) == "\xE2\x80\xA6");
    }

    // --- 3b. Partial streaming reply upsert & finalization ---
    {
        uint64_t s1 = mgr.upsert_pane_item(p_normal, "stream-1", "reply", "Hello", true);
        uint64_t s2 = mgr.upsert_pane_item(p_normal, "stream-1", "reply", "Hello world!", false);
        CHECK(s2 > s1);

        // Incremental poll from cursor_after_reset sees partial: true, then finalized (NO partial field!)
        auto ri = unix_request(sock.string(), "GET",
                               "/session/v1/pane/" + p_normal + "/events?after=" +
                                   std::to_string(cursor_after_reset) + "&epoch=" + srv.epoch(),
                               v1);
        CHECK(ri.ok && ri.status == 200);
        wh::Json ji;
        CHECK(wh::Json::try_parse(ri.body, ji));
        CHECK(!ji.has("reset"));
        const auto& ievs = ji.get("events").as_arr();
        CHECK(ievs.size() == 2u);
        CHECK(ievs[0].get("item").get("id").as_str() == "stream-1");
        CHECK(ievs[0].get("item").get("partial").as_bool(false) == true);
        CHECK(ievs[1].get("item").get("id").as_str() == "stream-1");
        CHECK(!ievs[1].get("item").has("partial")); // final version has NO partial field!
        CHECK(ievs[1].get("item").get("text").as_str() == "Hello world!");
        cursor_after_reset = static_cast<uint64_t>(ji.get("next").as_int(0));
    }

    // --- 4. POST /pane/:id/answer: stale rev, bad-option, taken, decided, too-late ---
    {
        // Stale revision -> 409 stale with current ask
        auto r_stale = unix_request(sock.string(), "POST", "/session/v1/pane/" + p_normal + "/answer", v1,
                                    R"({"requestId":"ans-stale","askId":")" + open_ask_id +
                                    R"(","revision":99,"answer":{"optionId":"allow"}})");
        CHECK(r_stale.ok && r_stale.status == 409);
        wh::Json js;
        CHECK(wh::Json::try_parse(r_stale.body, js) && js.get("code").as_str() == "stale" &&
              js.get("ask").get("revision").as_int() == 1);

        // Invalid option -> 400 bad-option
        auto r_opt = unix_request(sock.string(), "POST", "/session/v1/pane/" + p_normal + "/answer", v1,
                                  R"({"requestId":"ans-badopt","askId":")" + open_ask_id +
                                  R"(","revision":1,"answer":{"optionId":"bogus"}})");
        CHECK(r_opt.ok && r_opt.status == 400);
        wh::Json jo;
        CHECK(wh::Json::try_parse(r_opt.body, jo) && jo.get("code").as_str() == "bad-option");

        // Valid answer -> 200 { "result": "taken" } + replay returns replayed: true
        std::string good_ans = R"({"requestId":"ans-ok-1","askId":")" + open_ask_id +
                               R"(","revision":1,"answer":{"optionId":"allow"}})";
        auto r_ok = unix_request(sock.string(), "POST", "/session/v1/pane/" + p_normal + "/answer", v1, good_ans);
        CHECK(r_ok.ok && r_ok.status == 200);
        wh::Json jok;
        CHECK(wh::Json::try_parse(r_ok.body, jok) && jok.get("result").as_str() == "taken");

        auto r_rep = unix_request(sock.string(), "POST", "/session/v1/pane/" + p_normal + "/answer", v1, good_ans);
        CHECK(r_rep.ok && r_rep.status == 200);
        wh::Json jrep;
        CHECK(wh::Json::try_parse(r_rep.body, jrep) && jrep.get("result").as_str() == "taken" &&
              jrep.get("replayed").as_bool(false) == true);

        // Second phone / new requestId -> 409 decided with outcome!
        auto r_dec = unix_request(sock.string(), "POST", "/session/v1/pane/" + p_normal + "/answer", v1,
                                  R"({"requestId":"ans-ok-2","askId":")" + open_ask_id +
                                  R"(","revision":1,"answer":{"optionId":"deny"}})");
        CHECK(r_dec.ok && r_dec.status == 409);
        wh::Json jdec;
        CHECK(wh::Json::try_parse(r_dec.body, jdec) && jdec.get("code").as_str() == "decided" &&
              jdec.get("outcome").get("decidedBy").as_str() == "phone" &&
              jdec.get("outcome").get("optionId").as_str() == "allow" &&
              jdec.get("outcome").get("effect").as_str() == "allow" &&
              is_iso8601_utc(jdec.get("outcome").get("decidedAt").as_str()));

        // Unknown ask -> 200 { "result": "too-late" }
        auto r_late = unix_request(sock.string(), "POST", "/session/v1/pane/" + p_normal + "/answer", v1,
                                   R"({"requestId":"ans-late","askId":"unknown-ask-id","revision":1,"answer":{"optionId":"allow"}})");
        CHECK(r_late.ok && r_late.status == 200);
        wh::Json jl;
        CHECK(wh::Json::try_parse(r_late.body, jl) && jl.get("result").as_str() == "too-late");

        // Verify incremental events recorded ask-closed with by: "phone", decidedBy: "phone", decidedAt
        auto rev = unix_request(sock.string(), "GET",
                                "/session/v1/pane/" + p_normal + "/events?after=" +
                                    std::to_string(cursor_after_reset) + "&epoch=" + srv.epoch(),
                                v1);
        CHECK(rev.ok && rev.status == 200);
        wh::Json jev;
        CHECK(wh::Json::try_parse(rev.body, jev));
        bool found_closed = false;
        for (const auto& ev : jev.get("events").as_arr()) {
            if (ev.get("type").as_str() == "ask-closed" && ev.get("askId").as_str() == open_ask_id) {
                CHECK(ev.get("by").as_str() == "phone");
                CHECK(ev.get("decidedBy").as_str() == "phone");
                CHECK(is_iso8601_utc(ev.get("decidedAt").as_str()));
                found_closed = true;
            }
        }
        CHECK(found_closed);
        cursor_after_reset = static_cast<uint64_t>(jev.get("next").as_int(0));
    }

    // --- 5. POST /send + turnId + partial stream + POST /abort (settled, NO Aborted notice!) ---
    {
        // Stale turnId -> 409 stale
        auto rs_bad = unix_request(sock.string(), "POST", "/session/v1/pane/" + p_normal + "/send", v1,
                                   R"({"requestId":"snd-bad","text":"nope","turnId":"turn-999"})");
        CHECK(rs_bad.ok && rs_bad.status == 409);

        // Valid send advances turnId to turn-2 and attaches requestId to user item
        auto rs_ok = unix_request(sock.string(), "POST", "/session/v1/pane/" + p_normal + "/send", v1,
                                  R"({"requestId":"snd-ok-1","text":"start work","turnId":")" + p_normal_turn_id + R"("})");
        CHECK(rs_ok.ok && rs_ok.status == 200);

        // Start a partial streaming reply and an open ask during the running turn
        (void)mgr.upsert_pane_item(p_normal, "stream-abort", "reply", "Working on it...", true);
        std::string abort_ask = mgr.open_pane_ask(p_normal, "permission", "Run cmd?", "echo hi",
                                                  {"Permitir 1x", "Negar"});

        // Fetch current turnId from snapshot
        auto rsnap = unix_request(sock.string(), "GET", "/session/v1/snapshot", v1);
        wh::Json snap;
        CHECK(wh::Json::try_parse(rsnap.body, snap));
        std::string cur_turn = find_pane_by_id(snap, p_normal)->get("turnId").as_str();
        CHECK(cur_turn == "turn-2");

        // Abort the running turn!
        auto rab = unix_request(sock.string(), "POST", "/session/v1/pane/" + p_normal + "/abort", v1,
                                R"({"requestId":"ab-m1-1","turnId":")" + cur_turn + R"("})");
        CHECK(rab.ok && rab.status == 200);

        // Verify incremental events: user item with requestId, partial finalized, ask-closed(stopped/program),
        // settled(unanswered/aborted), state(idle), and NO synthetic "Aborted" notice item!
        auto rev = unix_request(sock.string(), "GET",
                                "/session/v1/pane/" + p_normal + "/events?after=" +
                                    std::to_string(cursor_after_reset) + "&epoch=" + srv.epoch(),
                                v1);
        CHECK(rev.ok && rev.status == 200);
        wh::Json jev;
        CHECK(wh::Json::try_parse(rev.body, jev));
        bool saw_user_req = false, saw_fin_partial = false, saw_ask_stopped = false,
             saw_settled = false, saw_idle = false, saw_aborted_notice = false;
        for (const auto& ev : jev.get("events").as_arr()) {
            std::string t = ev.get("type").as_str();
            if (t == "item") {
                const auto& item = ev.get("item");
                if (item.get("kind").as_str() == "user" && item.get("requestId").as_str() == "snd-ok-1") {
                    saw_user_req = true;
                }
                if (item.get("id").as_str() == "stream-abort" && !item.has("partial")) {
                    saw_fin_partial = true;
                }
                if (item.get("kind").as_str() == "notice" &&
                    item.get("text").as_str().find("Aborted") != std::string::npos) {
                    saw_aborted_notice = true;
                }
            } else if (t == "ask-closed" && ev.get("askId").as_str() == abort_ask) {
                CHECK(ev.get("by").as_str() == "stopped" && ev.get("decidedBy").as_str() == "program");
                saw_ask_stopped = true;
            } else if (t == "settled") {
                CHECK(ev.get("status").as_str() == "unanswered");
                CHECK(ev.get("reason").as_str() == "aborted");
                CHECK(ev.get("requestId").as_str() == "snd-ok-1");
                saw_settled = true;
            } else if (t == "state" && ev.get("state").as_str() == "idle") {
                saw_idle = true;
            }
        }
        CHECK(saw_user_req);
        CHECK(saw_fin_partial);
        CHECK(saw_ask_stopped);
        CHECK(saw_settled);
        CHECK(saw_idle);
        CHECK(!saw_aborted_notice);
    }

    // --- 6. POST /pane/:id/action (4 mobile actions + replay + no-such-action + 422 action-refused) ---
    {
        const std::vector<std::string> action_ids = {
            "handoff", "checkpoint", "repo_map", "switch_profile"
        };
        for (size_t i = 0; i < action_ids.size(); ++i) {
            const std::string& aid = action_ids[i];
            std::string body = std::string(R"({"actionId":")") + aid +
                               R"(","requestId":"m1-act-)" + std::to_string(i) + R"("})";
            auto r1 = unix_request(sock.string(), "POST", "/session/v1/pane/" + p_normal + "/action", v1, body);
            auto r2 = unix_request(sock.string(), "POST", "/session/v1/pane/" + p_normal + "/action", v1, body);
            CHECK(r1.ok && r1.status == 200);
            CHECK(r2.ok && r2.status == 200);
            wh::Json j1, j2;
            CHECK(wh::Json::try_parse(r1.body, j1) && j1.get("ok").as_bool() && !j1.has("replayed"));
            CHECK(wh::Json::try_parse(r2.body, j2) && j2.get("ok").as_bool() && j2.get("replayed").as_bool(false));
            CHECK(j1.get("note").as_str() == ("Mobile action ok: " + aid));
        }

        // Unknown action -> 404 no-such-action
        auto r404 = unix_request(sock.string(), "POST", "/session/v1/pane/" + p_normal + "/action", v1,
                                 R"({"actionId":"does_not_exist","requestId":"m1-act-404"})");
        CHECK(r404.ok && r404.status == 404);
        wh::Json j404;
        CHECK(wh::Json::try_parse(r404.body, j404) && j404.get("code").as_str() == "no-such-action");

        // Refused action on p_loop -> 422 action-refused (NOT cached in dedup!)
        auto r422 = unix_request(sock.string(), "POST", "/session/v1/pane/" + p_loop + "/action", v1,
                                 R"({"actionId":"handoff","requestId":"m1-act-422"})");
        CHECK(r422.ok && r422.status == 422);
        wh::Json j422;
        CHECK(wh::Json::try_parse(r422.body, j422) && j422.get("code").as_str() == "action-refused");

        std::lock_guard<std::mutex> lk(act_mu);
        for (const auto& aid : action_ids) {
            CHECK(act_counts[aid] == 1);
        }
    }

    // --- 7. Rename (workspace & tab), Close (pane), History (/conversations & /items), Reopen ---
    {
        auto rren_ws = unix_request(sock.string(), "POST", "/session/v1/rename", v1,
                                    R"({"requestId":"m1-ren-ws","kind":"workspace","id":")" + sp1 + R"(","title":"WarpGrid Core"})");
        CHECK(rren_ws.ok && rren_ws.status == 200);

        auto rren_tb = unix_request(sock.string(), "POST", "/session/v1/rename", v1,
                                    R"({"requestId":"m1-ren-tb","kind":"tab","id":")" + sp1 + R"(-main","title":"Main Tab"})");
        CHECK(rren_tb.ok && rren_tb.status == 200);

        // Close p_handoff -> disappears from snapshot, appears as closed in /conversations!
        auto rcls = unix_request(sock.string(), "POST", "/session/v1/close", v1,
                                 R"({"requestId":"m1-cls-1","kind":"pane","id":")" + p_handoff + R"("})");
        CHECK(rcls.ok && rcls.status == 200);

        auto rconv = unix_request(sock.string(), "GET", "/session/v1/conversations?limit=10", v1);
        CHECK(rconv.ok && rconv.status == 200);
        wh::Json jconv;
        CHECK(wh::Json::try_parse(rconv.body, jconv));
        bool saw_closed = false, saw_open = false;
        for (const auto& row : jconv.get("items").as_arr()) {
            if (row.get("id").as_str() == p_handoff && row.get("state").as_str() == "closed" &&
                is_iso8601_utc(row.get("endedAt").as_str())) {
                saw_closed = true;
            }
            if (row.get("id").as_str() == p_normal && row.get("state").as_str() == "open" &&
                !row.has("endedAt")) {
                saw_open = true;
            }
        }
        CHECK(saw_closed);
        CHECK(saw_open);

        // Read conversation items for p_normal (with pagination limit=2)
        auto rit1 = unix_request(sock.string(), "GET",
                                 "/session/v1/conversation/" + p_normal + "/items?limit=2", v1);
        CHECK(rit1.ok && rit1.status == 200);
        wh::Json jit1;
        CHECK(wh::Json::try_parse(rit1.body, jit1));
        CHECK(jit1.get("items").as_arr().size() == 2u);
        CHECK(jit1.get("more").as_bool(false) == true);
        std::string next_cur = jit1.get("next").as_str();
        CHECK(!next_cur.empty());

        auto rit2 = unix_request(sock.string(), "GET",
                                 "/session/v1/conversation/" + p_normal + "/items?after=" + next_cur + "&limit=100", v1);
        CHECK(rit2.ok && rit2.status == 200);
        wh::Json jit2;
        CHECK(wh::Json::try_parse(rit2.body, jit2));
        CHECK(jit2.get("more").as_bool(true) == false);

        // Reopen closed conversation p_handoff -> back in snapshot!
        auto rreop = unix_request(sock.string(), "POST", "/session/v1/reopen", v1,
                                  R"({"requestId":"m1-reop-1","id":")" + p_handoff + R"("})");
        CHECK(rreop.ok && rreop.status == 200);

        auto rsnap2 = unix_request(sock.string(), "GET", "/session/v1/snapshot", v1);
        wh::Json snap2;
        CHECK(wh::Json::try_parse(rsnap2.body, snap2));
        CHECK(find_pane_by_id(snap2, p_handoff) != nullptr);
    }

    srv.stop();

    // --- 8. Sanitize host_name (control chars & > 64 bytes) ---
    {
        std::string dirty_host = "  cg-har\x07\n" + std::string(80, 'x');
        wh::CollieDurableServer srv2;
        std::string err2;
        CHECK(srv2.start_unix(sock.string(), wh::make_collie_space_adapter(mgr, dirty_host), err2));
        auto r = unix_request(sock.string(), "GET", "/session/v1/hello");
        CHECK(r.ok && r.status == 200);
        wh::Json j;
        CHECK(wh::Json::try_parse(r.body, j));
        std::string hn = j.get("host").get("name").as_str();
        CHECK(!hn.empty() && hn.size() <= 64u);
        CHECK(hn.find('\x07') == std::string::npos);
        CHECK(hn.find('\n')   == std::string::npos);
        CHECK(is_valid_utf8(hn));
        srv2.stop();
    }

    fs::remove_all(dir, ec);
}

} // namespace

int main() {
    test_mobile_snapshot_events_and_actions();
    std::printf("[M1 Collie Mobile] %d/%d checks passed, %d failed\n",
                g_tests_passed, g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
