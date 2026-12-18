// Comprehensive tests for Workstream W3: Native Collie durable-wire v1 Remote Server.
// Real AF_UNIX socket client + real loopback AF_INET TCP HTTP client tests covering:
//   - Collie privacy path walk (parent dir 0700, unix socket 0600, stale socket cleanup)
//   - Readiness gate (503 starting -> 200) & GET /session/v1/hello (epoch, protocol, plural caps)
//   - Version negotiation (409 incompatible + telling hello refusal) & 404 not-found
//   - Snapshot ETag + If-None-Match (strong & W/ weak -> 304) + revision bump -> 200
//   - Incremental pane events cursor + stale epoch reset + URL-encoded pane IDs + 400 bad-cursor
//   - Idempotent requestId deduplication (1024-entry ring, replayed:true, 409 request-id-reused)
//   - POST /send, /answer, /abort, /action, /rename, /close, /starter/<id>, /reopen
//   - GET /conversations, GET /conversation/:id/items, 409 not-supported when caps disabled
//   - 64 KiB body limit (413 too-large vs accepted <= 64 KiB) & 32 KiB SendRequest.text cap
//   - Loopback TCP HTTP transport with constant-time Bearer token auth checked BEFORE hello/version/ready
//   - is_phone_active() tracking & distinct cryptographic epoch per start()

#include "harness/collie_bridge.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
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
    std::map<std::string, std::string> headers; // lowercase keys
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

ClientResp do_http_on_fd(int fd,
                         const std::string& method,
                         const std::string& target,
                         const std::vector<std::pair<std::string, std::string>>& headers,
                         const std::string& body) {
    ClientResp res;
    std::string req;
    req.reserve(256 + body.size());
    req += method + " " + target + " HTTP/1.1\r\n";
    req += "Host: localhost\r\n";
    bool has_cl = false;
    for (const auto& [k, v] : headers) {
        if (to_lower(k) == "content-length") has_cl = true;
        req += k + ": " + v + "\r\n";
    }
    if (!body.empty() && !has_cl) {
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "Connection: close\r\n\r\n";
    req += body;

    (void)send_all_client(fd, req);

    std::string raw;
    char buf[4096];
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
    return do_http_on_fd(fd, method, target, headers, body);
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
    return do_http_on_fd(fd, method, target, headers, body);
}

bool is_hex_lower(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

struct MockHarnessState {
    std::mutex mu;
    uint64_t rev = 1;
    int send_calls    = 0;
    int answer_calls  = 0;
    int abort_calls   = 0;
    int action_calls  = 0;
    int rename_calls  = 0;
    int close_calls   = 0;
    int starter_calls = 0;
    int reopen_calls  = 0;

    std::string last_send_pane;
    std::string last_send_text;
    bool        last_send_steer = false;
    std::string last_send_req_id;
    std::string last_ask_id;
    std::string last_answer_option_id;
    std::string last_action_id;
    std::string last_rename_kind;
    std::string last_rename_id;
    std::string last_rename_title;
    std::string last_close_kind;
    std::string last_close_id;
    std::string last_starter_id;
    std::string last_reopen_id;

    struct Event {
        uint64_t seq;
        std::string kind;
        std::string text;
    };
    std::vector<Event> sp1_p1_events = {
        {1, "user",  "booting agent"},
        {2, "reply", "read_file src/main.cpp"},
        {3, "reply", "Approve diff +1/-1?"}
    };

    wh::CollieAdapter make_adapter(bool enable_steer = false, bool enable_history = true) {
        wh::CollieAdapter a;
        a.host_name      = "warp-test-box";
        a.supports_steer = enable_steer;

        a.get_revision = [this]() -> uint64_t {
            std::lock_guard<std::mutex> lk(mu);
            return rev;
        };

        a.build_snapshot_json = [this]() -> wh::Json {
            std::lock_guard<std::mutex> lk(mu);
            wh::Json snap = wh::Json::object();
            wh::Json panes = wh::Json::array();
            wh::Json p1 = wh::Json::object();
            p1["id"]           = "sp1:p1";
            p1["workspaceId"]  = "sp1";
            p1["tabId"]        = "sp1-main";
            p1["title"]        = "Main Agent";
            p1["harness"]      = "mako";
            p1["state"]        = "waiting";
            p1["lastActiveAt"] = int64_t(1700000000000LL);
            p1["turnId"]       = "turn-1";
            p1["openAsks"]     = wh::Json::array();
            panes.push(std::move(p1));
            snap["workspaces"] = wh::Json::array();
            snap["tabs"]       = wh::Json::array();
            snap["panes"]      = std::move(panes);
            snap["rev"]        = rev;
            return snap;
        };

        a.get_pane_events = [this](const std::string& pane_id,
                                   uint64_t after,
                                   const std::string& req_epoch,
                                   const std::string& server_epoch,
                                   wh::Json& out,
                                   int& err_status,
                                   wh::Json& err_body) -> bool {
            std::lock_guard<std::mutex> lk(mu);
            if (pane_id != "sp1:p1") {
                err_status = 404;
                err_body = wh::Json::object();
                err_body["code"] = "no-such-pane";
                return false;
            }
            out = wh::Json::object();
            wh::Json arr = wh::Json::array();
            const bool stale_epoch = (req_epoch != server_epoch);
            uint64_t effective_after = stale_epoch ? 0 : after;
            uint64_t next_cursor = effective_after;
            if (stale_epoch) {
                wh::Json r = wh::Json::object();
                r["type"] = "reset";
                arr.push(std::move(r));
            }
            for (const auto& ev : sp1_p1_events) {
                if (ev.seq > effective_after) {
                    wh::Json item = wh::Json::object();
                    item["id"]   = "ev-" + std::to_string(ev.seq);
                    item["ts"]   = "2026-12-14T05:00:00.000Z";
                    item["kind"] = ev.kind;
                    item["text"] = ev.text;
                    wh::Json je = wh::Json::object();
                    je["type"] = "item";
                    je["item"] = std::move(item);
                    arr.push(std::move(je));
                    next_cursor = ev.seq;
                }
            }
            if (stale_epoch) {
                wh::Json s = wh::Json::object();
                s["type"] = "synced";
                arr.push(std::move(s));
                out["reset"] = true;
            }
            out["epoch"]  = server_epoch;
            out["events"] = std::move(arr);
            out["next"]   = next_cursor;
            return true;
        };

        a.on_send = [this](const std::string& pane_id,
                           const std::string& text,
                           bool steer,
                           const std::string& request_id,
                           const std::string& turn_id,
                           const std::string& /*ask_id*/,
                           wh::Json& out,
                           int& err_status,
                           wh::Json& err_body) -> bool {
            std::lock_guard<std::mutex> lk(mu);
            if (pane_id != "sp1:p1") {
                err_status = 404;
                err_body = wh::Json::object();
                err_body["code"] = "no-such-pane";
                return false;
            }
            if (!turn_id.empty() && turn_id != "turn-1") {
                err_status = 409;
                err_body = wh::Json::object();
                err_body["code"]   = "stale";
                err_body["turnId"] = "turn-1";
                err_body["askIds"] = wh::Json::array();
                return false;
            }
            ++send_calls;
            last_send_pane   = pane_id;
            last_send_text   = text;
            last_send_steer  = steer;
            last_send_req_id = request_id;
            ++rev;
            out = wh::Json::object();
            out["ok"] = true;
            return true;
        };

        a.on_answer = [this](const std::string& pane_id,
                             const std::string& ask_id,
                             uint32_t /*revision*/,
                             const wh::Json& answer_obj,
                             wh::Json& out,
                             int& err_status,
                             wh::Json& err_body) -> bool {
            std::lock_guard<std::mutex> lk(mu);
            if (pane_id != "sp1:p1") {
                err_status = 404;
                err_body = wh::Json::object();
                err_body["code"] = "no-such-pane";
                return false;
            }
            ++answer_calls;
            last_ask_id = ask_id;
            last_answer_option_id = answer_obj.get("optionId").as_str();
            ++rev;
            out = wh::Json::object();
            out["result"] = "taken";
            return true;
        };

        a.on_abort = [this](const std::string& pane_id,
                            const std::string& /*turn_id*/,
                            const std::string& /*ask_id*/,
                            int& err_status,
                            wh::Json& err_body) -> bool {
            std::lock_guard<std::mutex> lk(mu);
            if (pane_id != "sp1:p1") {
                err_status = 404;
                err_body = wh::Json::object();
                err_body["code"] = "no-such-pane";
                return false;
            }
            ++abort_calls;
            return true;
        };

        a.on_action = [this](const std::string& pane_id,
                             const std::string& action_id,
                             const std::string& /*turn_id*/,
                             wh::Json& out,
                             int& err_status,
                             wh::Json& err_body) -> bool {
            std::lock_guard<std::mutex> lk(mu);
            if (pane_id != "sp1:p1") {
                err_status = 404;
                err_body = wh::Json::object();
                err_body["code"] = "no-such-pane";
                return false;
            }
            ++action_calls;
            last_action_id = action_id;
            out = wh::Json::object();
            out["ok"] = true;
            return true;
        };

        a.on_rename = [this](const std::string& kind,
                             const std::string& target_id,
                             const std::string& new_title,
                             int& err_status,
                             wh::Json& err_body) -> bool {
            std::lock_guard<std::mutex> lk(mu);
            if (target_id != "sp1" && target_id != "sp1-main") {
                err_status = 404;
                err_body = wh::Json::object();
                err_body["code"] = "no-such-target";
                return false;
            }
            ++rename_calls;
            last_rename_kind  = kind;
            last_rename_id    = target_id;
            last_rename_title = new_title;
            return true;
        };

        a.on_close = [this](const std::string& kind,
                            const std::string& target_id,
                            int& err_status,
                            wh::Json& err_body) -> bool {
            std::lock_guard<std::mutex> lk(mu);
            if (target_id != "sp1:p2" && target_id != "sp1:p1") {
                err_status = 404;
                err_body = wh::Json::object();
                err_body["code"] = "no-such-target";
                return false;
            }
            ++close_calls;
            last_close_kind = kind;
            last_close_id   = target_id;
            return true;
        };

        a.on_starter = [this](const std::string& starter_id,
                              wh::Json& out,
                              int& err_status,
                              wh::Json& err_body) -> bool {
            std::lock_guard<std::mutex> lk(mu);
            if (starter_id != "new-agent") {
                err_status = 404;
                err_body = wh::Json::object();
                err_body["code"] = "no-such-starter";
                return false;
            }
            ++starter_calls;
            last_starter_id = starter_id;
            out = wh::Json::object();
            out["paneId"] = "sp1:p3";
            return true;
        };

        if (enable_history) {
            a.list_conversations = [](const std::string& /*after*/,
                                      uint32_t /*limit*/,
                                      wh::Json& out,
                                      int& /*err_status*/,
                                      wh::Json& /*err_body*/) -> bool {
                out = wh::Json::object();
                wh::Json arr = wh::Json::array();
                wh::Json row = wh::Json::object();
                row["id"]        = "sp1:p1";
                row["title"]     = "Main Agent";
                row["startedAt"] = "2026-12-14T05:00:00.000Z";
                row["state"]     = "open";
                row["items"]     = 3;
                arr.push(std::move(row));
                out["items"] = std::move(arr);
                return true;
            };

            a.get_conversation_items = [](const std::string& conv_id,
                                          const std::string& /*after*/,
                                          uint32_t /*limit*/,
                                          wh::Json& out,
                                          int& err_status,
                                          wh::Json& err_body) -> bool {
                if (conv_id != "sp1:p1") {
                    err_status = 404;
                    err_body = wh::Json::object();
                    err_body["code"] = "no-such-conversation";
                    return false;
                }
                out = wh::Json::object();
                wh::Json arr = wh::Json::array();
                wh::Json item = wh::Json::object();
                item["id"]   = "ev-1";
                item["ts"]   = "2026-12-14T05:00:00.000Z";
                item["kind"] = "user";
                item["text"] = "booting agent";
                arr.push(std::move(item));
                out["items"] = std::move(arr);
                out["more"]  = false;
                return true;
            };

            a.on_reopen = [this](const std::string& conv_id,
                                 int& err_status,
                                 wh::Json& err_body) -> bool {
                std::lock_guard<std::mutex> lk(mu);
                if (conv_id != "sp1:p2") {
                    err_status = 404;
                    err_body = wh::Json::object();
                    err_body["code"] = "no-such-target";
                    return false;
                }
                ++reopen_calls;
                last_reopen_id = conv_id;
                return true;
            };
        }

        return a;
    }
};

void test_unix_privacy_walk_and_lifecycle() {
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / ("wh_collie_w3_" + std::to_string(::getpid()));
    fs::path sock = dir / "collie.sock";
    std::error_code ec;
    fs::remove_all(dir, ec);

    fs::create_directories(dir, ec);
    ::chmod(dir.c_str(), 0755);
    // M5: start_unix MUST refuse to unlink a regular file!
    {
        std::ofstream reg_file(sock);
        reg_file << "do-not-delete";
    }
    {
        MockHarnessState st_chk;
        wh::CollieDurableServer srv_chk;
        std::string err_chk;
        CHECK(!srv_chk.start_unix(sock.string(), st_chk.make_adapter(), err_chk));
        CHECK(!err_chk.empty());
        CHECK(fs::exists(sock, ec));
    }
    fs::remove(sock, ec);

    // Create a REAL stale AF_UNIX socket file (bind + close) and verify start_unix unlinks it cleanly.
    {
        int sfd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(sfd >= 0);
        struct sockaddr_un saddr{};
        saddr.sun_family = AF_UNIX;
        std::strncpy(saddr.sun_path, sock.string().c_str(), sizeof(saddr.sun_path) - 1);
        CHECK(::bind(sfd, reinterpret_cast<struct sockaddr*>(&saddr), sizeof(saddr)) == 0);
        ::close(sfd);
    }

    MockHarnessState st;
    std::string epoch1;
    {
        wh::CollieDurableServer srv;
        std::string err;
        CHECK(srv.start_unix(sock.string(), st.make_adapter(), err));
        CHECK(err.empty());
        CHECK(srv.running());
        CHECK(srv.socket_path() == sock.string());
        CHECK(srv.bound_port() == 0);
        CHECK(!srv.is_phone_active());

        epoch1 = srv.epoch();
        CHECK(epoch1.size() >= 32);
        CHECK(is_hex_lower(epoch1));

        struct stat dst{};
        CHECK(::stat(dir.c_str(), &dst) == 0);
        CHECK(S_ISDIR(dst.st_mode));
        CHECK((dst.st_mode & 0777) == 0700);

        struct stat sst{};
        CHECK(::lstat(sock.c_str(), &sst) == 0);
        CHECK(S_ISSOCK(sst.st_mode));
        CHECK((sst.st_mode & 0777) == 0600);
    }

    CHECK(!fs::exists(sock, ec));

    {
        wh::CollieDurableServer srv2;
        std::string err;
        CHECK(srv2.start_unix(sock.string(), st.make_adapter(), err));
        CHECK(srv2.epoch().size() >= 32);
        CHECK(srv2.epoch() != epoch1);
        srv2.stop();
        CHECK(!srv2.running());
        CHECK(!fs::exists(sock, ec));
    }

    fs::remove_all(dir, ec);
}

void test_unix_hello_readiness_version_and_snapshot_etag() {
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / ("wh_collie_w3_snap_" + std::to_string(::getpid()));
    fs::path sock = dir / "collie.sock";
    std::error_code ec;
    fs::remove_all(dir, ec);

    MockHarnessState st;
    wh::CollieDurableServer srv;
    std::string err;
    CHECK(srv.start_unix(sock.string(), st.make_adapter(/*enable_steer=*/true, /*enable_history=*/true), err));
    CHECK(!srv.is_phone_active());

    // 1. While !ready, GET /session/v1/hello succeeds with ready=false and exact WIRE.md plural caps.
    {
        auto r = unix_request(sock.string(), "GET", "/session/v1/hello");
        CHECK(r.ok && r.status == 200);
        CHECK(srv.is_phone_active());
        wh::Json j;
        CHECK(wh::Json::try_parse(r.body, j));
        CHECK(j.get("service").as_str() == "collie-durable");
        CHECK(j.get("protocol").get("min").as_int() == 1);
        CHECK(j.get("protocol").get("max").as_int() == 1);
        CHECK(j.get("host").get("name").as_str() == "warp-test-box");
        CHECK(j.get("epoch").as_str() == srv.epoch());
        CHECK(j.get("epoch").as_str().size() >= 32);
        CHECK(j.get("ready").as_bool(true) == false);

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
        // Must NOT emit old singular keys
        CHECK(!caps.has("ask") && !caps.has("action") && !caps.has("starter"));
    }

    // 1b. Telling hello with X-Collie-Session: 2 -> 409 incompatible with range & refusal!
    {
        auto r = unix_request(sock.string(), "GET", "/session/v1/hello",
                              {{"X-Collie-Session", "2"}});
        CHECK(r.ok && r.status == 409);
        wh::Json j;
        CHECK(wh::Json::try_parse(r.body, j));
        CHECK(j.get("code").as_str() == "incompatible");
        CHECK(j.get("range").get("min").as_int() == 1);
        CHECK(j.get("range").get("max").as_int() == 1);
        CHECK(j.has("refusal") && j.get("refusal").is_object());
        CHECK(j.get("refusal").get("client").as_int() == 2);
        CHECK(j.get("refusal").get("range").get("min").as_int() == 1);
        CHECK(j.get("refusal").get("range").get("max").as_int() == 1);
        CHECK(j.get("refusal").get("code").as_str() == "version");
    }

    // 2. While !ready, snapshot & mutations with valid version return 503 {"code":"starting"}.
    //    Missing or out-of-range version returns 409 incompatible BEFORE ready check (WIRE.md §2)!
    {
        auto r_miss_early = unix_request(sock.string(), "GET", "/session/v1/snapshot");
        CHECK(r_miss_early.ok && r_miss_early.status == 409);
        wh::Json jme;
        CHECK(wh::Json::try_parse(r_miss_early.body, jme));
        CHECK(jme.get("code").as_str() == "incompatible");

        auto r = unix_request(sock.string(), "GET", "/session/v1/snapshot",
                              {{"X-Collie-Session", "1"}});
        CHECK(r.ok && r.status == 503);
        wh::Json j;
        CHECK(wh::Json::try_parse(r.body, j));
        CHECK(j.get("code").as_str() == "starting");

        auto r2 = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send",
                               {{"X-Collie-Session", "1"}},
                               R"({"requestId":"r-start","text":"hi","turnId":"turn-1"})");
        CHECK(r2.ok && r2.status == 503);
        wh::Json j2;
        CHECK(wh::Json::try_parse(r2.body, j2));
        CHECK(j2.get("code").as_str() == "starting");
    }

    // 3. Flip ready = true.
    srv.set_ready(true);
    {
        auto r = unix_request(sock.string(), "GET", "/session/v1/hello",
                              {{"X-Collie-Session", "1"}});
        CHECK(r.ok && r.status == 200);
        wh::Json j;
        CHECK(wh::Json::try_parse(r.body, j));
        CHECK(j.get("ready").as_bool(false) == true);
    }

    // 4. X-Collie-Session version checks (missing, non-integer, and out-of-range -> 409 incompatible).
    {
        auto r_miss = unix_request(sock.string(), "GET", "/session/v1/snapshot");
        CHECK(r_miss.ok && r_miss.status == 409);
        wh::Json jm;
        CHECK(wh::Json::try_parse(r_miss.body, jm));
        CHECK(jm.get("code").as_str() == "incompatible");
        CHECK(!jm.has("refusal"));

        auto r_nan = unix_request(sock.string(), "GET", "/session/v1/snapshot",
                                  {{"X-Collie-Session", "abc"}});
        CHECK(r_nan.ok && r_nan.status == 409);
        wh::Json jn;
        CHECK(wh::Json::try_parse(r_nan.body, jn));
        CHECK(jn.get("code").as_str() == "incompatible");
        CHECK(!jn.has("refusal"));

        auto r_bad = unix_request(sock.string(), "GET", "/session/v1/snapshot",
                                  {{"X-Collie-Session", "3"}});
        CHECK(r_bad.ok && r_bad.status == 409);
        wh::Json jb;
        CHECK(wh::Json::try_parse(r_bad.body, jb));
        CHECK(jb.get("code").as_str() == "incompatible");
        CHECK(jb.get("refusal").get("client").as_int() == 3);
    }

    // 5. Unknown route -> 404 {"code":"not-found"}.
    {
        auto r = unix_request(sock.string(), "GET", "/session/v1/does-not-exist",
                              {{"X-Collie-Session", "1"}});
        CHECK(r.ok && r.status == 404);
        wh::Json j;
        CHECK(wh::Json::try_parse(r.body, j));
        CHECK(j.get("code").as_str() == "not-found");
    }

    // 6. Snapshot ETag + If-None-Match (strong & W/ weak -> 304) + revision bump -> 200.
    std::string expected_etag1 = "\"" + srv.epoch() + "-1\"";
    {
        auto r = unix_request(sock.string(), "GET", "/session/v1/snapshot",
                              {{"X-Collie-Session", "1"}});
        CHECK(r.ok && r.status == 200);
        CHECK(r.headers["etag"] == expected_etag1);
        wh::Json j;
        CHECK(wh::Json::try_parse(r.body, j));
        CHECK(j.get("rev").as_int() == 1);
        CHECK(j.get("panes").is_array() && j.get("panes").as_arr().size() == 1);
    }
    {
        auto r = unix_request(sock.string(), "GET", "/session/v1/snapshot",
                              {{"X-Collie-Session", "1"}, {"If-None-Match", expected_etag1}});
        CHECK(r.ok && r.status == 304);
        CHECK(r.headers["etag"] == expected_etag1);
        CHECK(r.body.empty());
    }
    {
        auto r = unix_request(sock.string(), "GET", "/session/v1/snapshot",
                              {{"X-Collie-Session", "1"}, {"If-None-Match", "W/" + expected_etag1}});
        CHECK(r.ok && r.status == 304);
        CHECK(r.headers["etag"] == expected_etag1);
        CHECK(r.body.empty());
    }
    {
        std::lock_guard<std::mutex> lk(st.mu);
        st.rev = 2;
    }
    std::string expected_etag2 = "\"" + srv.epoch() + "-2\"";
    {
        auto r = unix_request(sock.string(), "GET", "/session/v1/snapshot",
                              {{"X-Collie-Session", "1"}, {"If-None-Match", expected_etag1}});
        CHECK(r.ok && r.status == 200);
        CHECK(r.headers["etag"] == expected_etag2);
        wh::Json j;
        CHECK(wh::Json::try_parse(r.body, j));
        CHECK(j.get("rev").as_int() == 2);
    }

    srv.stop();

    // 7. Disabled caps reflect false in /hello and return 409 not-supported on routes!
    {
        wh::CollieAdapter minimal;
        minimal.host_name = "readonly-box";
        minimal.get_revision = []() { return uint64_t(1); };
        minimal.build_snapshot_json = []() { return wh::Json::object(); };
        wh::CollieDurableServer srv_min;
        CHECK(srv_min.start_unix(sock.string(), std::move(minimal), err));
        srv_min.set_ready(true);

        auto rh = unix_request(sock.string(), "GET", "/session/v1/hello");
        CHECK(rh.ok && rh.status == 200);
        wh::Json jh;
        CHECK(wh::Json::try_parse(rh.body, jh));
        const auto& caps = jh.get("caps");
        CHECK(!caps.get("asks").as_bool(true));
        CHECK(!caps.get("starters").as_bool(true));
        CHECK(!caps.get("send").as_bool(true));
        CHECK(!caps.get("steer").as_bool(true));
        CHECK(!caps.get("abort").as_bool(true));
        CHECK(!caps.get("rename").as_bool(true));
        CHECK(!caps.get("close").as_bool(true));
        CHECK(!caps.get("actions").as_bool(true));
        CHECK(!caps.get("history").as_bool(true));
        CHECK(!caps.get("reopen").as_bool(true));
        CHECK(!caps.get("terminal").as_bool(true));

        const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};
        auto rc = unix_request(sock.string(), "GET", "/session/v1/conversations", v1);
        CHECK(rc.ok && rc.status == 409);
        wh::Json jc;
        CHECK(wh::Json::try_parse(rc.body, jc) && jc.get("code").as_str() == "not-supported");

        auto ri = unix_request(sock.string(), "GET", "/session/v1/conversation/c1/items", v1);
        CHECK(ri.ok && ri.status == 409);

        auto rr = unix_request(sock.string(), "POST", "/session/v1/reopen", v1,
                               R"({"requestId":"r1","id":"c1"})");
        CHECK(rr.ok && rr.status == 409);

        auto rs = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1,
                               R"({"requestId":"r2","text":"hi","turnId":"t1"})");
        CHECK(rs.ok && rs.status == 409);

        srv_min.stop();
    }

    fs::remove_all(dir, ec);
}

void test_events_mutations_idempotency_and_limits() {
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / ("wh_collie_w3_ops_" + std::to_string(::getpid()));
    fs::path sock = dir / "collie.sock";
    std::error_code ec;
    fs::remove_all(dir, ec);

    MockHarnessState st;
    wh::CollieDurableServer srv;
    std::string err;
    CHECK(srv.start_unix(sock.string(), st.make_adapter(/*enable_steer=*/false, /*enable_history=*/true), err));
    srv.set_ready(true);

    const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};

    // 1. Incremental pane events + missing query params -> 400 bad-cursor + stale epoch -> reset: true
    {
        auto r_bad = unix_request(sock.string(), "GET", "/session/v1/pane/sp1:p1/events?after=0", v1);
        CHECK(r_bad.ok && r_bad.status == 400);
        wh::Json jb;
        CHECK(wh::Json::try_parse(r_bad.body, jb) && jb.get("code").as_str() == "bad-cursor");

        auto r0 = unix_request(sock.string(), "GET",
                               "/session/v1/pane/sp1:p1/events?after=0&epoch=" + srv.epoch(), v1);
        CHECK(r0.ok && r0.status == 200);
        wh::Json j0;
        CHECK(wh::Json::try_parse(r0.body, j0));
        CHECK(j0.get("events").as_arr().size() == 3);
        CHECK(j0.get("next").as_int() == 3);
        CHECK(!j0.has("reset"));
        CHECK(j0.get("epoch").as_str() == srv.epoch());
        CHECK(j0.get("events").as_arr()[0].get("type").as_str() == "item");

        auto r2 = unix_request(sock.string(), "GET",
                               "/session/v1/pane/sp1%3Ap1/events?after=2&epoch=" + srv.epoch(), v1);
        CHECK(r2.ok && r2.status == 200);
        wh::Json j2;
        CHECK(wh::Json::try_parse(r2.body, j2));
        CHECK(j2.get("events").as_arr().size() == 1);
        CHECK(j2.get("events").as_arr()[0].get("item").get("id").as_str() == "ev-3");

        auto rs = unix_request(sock.string(), "GET",
                               "/session/v1/pane/sp1:p1/events?after=2&epoch=00000000000000000000000000000000",
                               v1);
        CHECK(rs.ok && rs.status == 200);
        wh::Json js;
        CHECK(wh::Json::try_parse(rs.body, js));
        CHECK(js.get("reset").as_bool(false) == true);
        CHECK(js.get("epoch").as_str() == srv.epoch());
        CHECK(js.get("events").as_arr().front().get("type").as_str() == "reset");
        CHECK(js.get("events").as_arr().back().get("type").as_str() == "synced");
    }

    // 2. POST /send with duplicate requestId -> replayed: true; DIFFERENT payload/route -> 409 request-id-reused!
    {
        std::string body1 = R"({"text":"fix unit tests","requestId":"mob-req-42","turnId":"turn-1"})";
        auto a = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1, body1);
        auto b = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1, body1);
        CHECK(a.ok && a.status == 200);
        CHECK(b.ok && b.status == 200);
        wh::Json ja, jb;
        CHECK(wh::Json::try_parse(a.body, ja) && ja.get("ok").as_bool() && !ja.has("replayed"));
        CHECK(wh::Json::try_parse(b.body, jb) && jb.get("ok").as_bool() && jb.get("replayed").as_bool(false) == true);
        {
            std::lock_guard<std::mutex> lk(st.mu);
            CHECK(st.send_calls == 1);
            CHECK(st.last_send_pane == "sp1:p1");
            CHECK(st.last_send_text == "fix unit tests");
            CHECK(st.last_send_req_id == "mob-req-42");
        }

        // Same requestId with different text -> 409 request-id-reused!
        auto r_reused = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1,
                                     R"({"text":"different text","requestId":"mob-req-42","turnId":"turn-1"})");
        CHECK(r_reused.ok && r_reused.status == 409);
        wh::Json jr;
        CHECK(wh::Json::try_parse(r_reused.body, jr) && jr.get("code").as_str() == "request-id-reused");

        // Same requestId on different route (/abort) -> 409 request-id-reused!
        auto r_reused_rt = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/abort", v1,
                                        R"({"requestId":"mob-req-42","turnId":"turn-1"})");
        CHECK(r_reused_rt.ok && r_reused_rt.status == 409);
        wh::Json jrt;
        CHECK(wh::Json::try_parse(r_reused_rt.body, jrt) && jrt.get("code").as_str() == "request-id-reused");

        // steer: true when caps.steer == false -> 409 not-supported!
        auto r_steer = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1,
                                    R"({"text":"steer now","steer":true,"requestId":"mob-steer-1","turnId":"turn-1"})");
        CHECK(r_steer.ok && r_steer.status == 409);
        wh::Json jst;
        CHECK(wh::Json::try_parse(r_steer.body, jst) && jst.get("code").as_str() == "not-supported");

        // Both turnId and askId present -> 400 bad-body
        auto r_both = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1,
                                   R"({"text":"x","requestId":"mob-both","turnId":"turn-1","askId":"ask-1"})");
        CHECK(r_both.ok && r_both.status == 400);

        // Stale turnId -> 409 stale with turnId & askIds
        auto r_stale = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1,
                                    R"({"text":"x","requestId":"mob-stale","turnId":"turn-99"})");
        CHECK(r_stale.ok && r_stale.status == 409);
        wh::Json jsl;
        CHECK(wh::Json::try_parse(r_stale.body, jsl) && jsl.get("code").as_str() == "stale" &&
              jsl.get("turnId").as_str() == "turn-1");

        // New requestId executes once more.
        auto d = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1,
                              R"({"text":"second msg","requestId":"mob-req-43","turnId":"turn-1"})");
        CHECK(d.ok && d.status == 200);
        {
            std::lock_guard<std::mutex> lk(st.mu);
            CHECK(st.send_calls == 2);
        }
    }

    // 3. POST /answer (WIRE.md object shape) + idempotent replay
    {
        std::string abody = R"({"askId":"ask-diff-1","revision":1,"answer":{"optionId":"allow"},"requestId":"ans-1"})";
        auto r1 = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/answer", v1, abody);
        auto r2 = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/answer", v1, abody);
        CHECK(r1.ok && r1.status == 200);
        CHECK(r2.ok && r2.status == 200);
        wh::Json j1, j2;
        CHECK(wh::Json::try_parse(r1.body, j1) && j1.get("result").as_str() == "taken" && !j1.has("replayed"));
        CHECK(wh::Json::try_parse(r2.body, j2) && j2.get("result").as_str() == "taken" && j2.get("replayed").as_bool(false));
        {
            std::lock_guard<std::mutex> lk(st.mu);
            CHECK(st.answer_calls == 1);
            CHECK(st.last_ask_id == "ask-diff-1");
            CHECK(st.last_answer_option_id == "allow");
        }
    }

    // 4. POST /abort + POST /action + POST /rename + POST /close + POST /starter/<id> + history/reopen
    {
        auto rab = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/abort", v1,
                                R"({"requestId":"ab-1","turnId":"turn-1"})");
        auto rab2 = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/abort", v1,
                                 R"({"requestId":"ab-1","turnId":"turn-1"})");
        CHECK(rab.ok && rab.status == 200 && rab2.ok && rab2.status == 200);

        auto ract = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/action", v1,
                                 R"({"actionId":"handoff","requestId":"act-1"})");
        auto ract2 = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/action", v1,
                                  R"({"actionId":"handoff","requestId":"act-1"})");
        CHECK(ract.ok && ract.status == 200 && ract2.ok && ract2.status == 200);
        wh::Json jact2;
        CHECK(wh::Json::try_parse(ract2.body, jact2) && jact2.get("replayed").as_bool(false));

        // Rename workspace (pane kind rejected with 400 bad-body per WIRE.md §7.8)
        auto rren_bad = unix_request(sock.string(), "POST", "/session/v1/rename", v1,
                                     R"({"kind":"pane","id":"sp1:p1","title":"Nope","requestId":"ren-bad"})");
        CHECK(rren_bad.ok && rren_bad.status == 400);

        auto rren = unix_request(sock.string(), "POST", "/session/v1/rename", v1,
                                 R"({"kind":"workspace","id":"sp1","title":"Refactor Auth","requestId":"ren-1"})");
        auto rren2 = unix_request(sock.string(), "POST", "/session/v1/rename", v1,
                                  R"({"kind":"workspace","id":"sp1","title":"Refactor Auth","requestId":"ren-1"})");
        CHECK(rren.ok && rren.status == 200 && rren2.status == 200);

        auto rcls = unix_request(sock.string(), "POST", "/session/v1/close", v1,
                                 R"({"kind":"pane","id":"sp1:p2","requestId":"cls-1"})");
        auto rcls2 = unix_request(sock.string(), "POST", "/session/v1/close", v1,
                                  R"({"kind":"pane","id":"sp1:p2","requestId":"cls-1"})");
        CHECK(rcls.ok && rcls.status == 200 && rcls2.status == 200);

        auto rst = unix_request(sock.string(), "POST", "/session/v1/starter/new-agent", v1,
                                R"({"requestId":"st-1"})");
        CHECK(rst.ok && rst.status == 200);
        wh::Json jst;
        CHECK(wh::Json::try_parse(rst.body, jst));
        CHECK(jst.get("paneId").as_str() == "sp1:p3");

        // History & Reopen routes
        auto rconv = unix_request(sock.string(), "GET", "/session/v1/conversations?limit=50", v1);
        CHECK(rconv.ok && rconv.status == 200);
        wh::Json jconv;
        CHECK(wh::Json::try_parse(rconv.body, jconv) && jconv.get("items").as_arr().size() == 1);

        auto ritems = unix_request(sock.string(), "GET", "/session/v1/conversation/sp1%3Ap1/items?limit=10", v1);
        CHECK(ritems.ok && ritems.status == 200);
        wh::Json jitems;
        CHECK(wh::Json::try_parse(ritems.body, jitems) && jitems.get("items").as_arr().size() == 1 &&
              jitems.get("more").as_bool(true) == false);

        auto ritems404 = unix_request(sock.string(), "GET", "/session/v1/conversation/unknown/items", v1);
        CHECK(ritems404.ok && ritems404.status == 404);
        wh::Json j404;
        CHECK(wh::Json::try_parse(ritems404.body, j404) && j404.get("code").as_str() == "no-such-conversation");

        auto rreopen = unix_request(sock.string(), "POST", "/session/v1/reopen", v1,
                                    R"({"requestId":"reop-1","id":"sp1:p2"})");
        auto rreopen2 = unix_request(sock.string(), "POST", "/session/v1/reopen", v1,
                                     R"({"requestId":"reop-1","id":"sp1:p2"})");
        CHECK(rreopen.ok && rreopen.status == 200 && rreopen2.ok && rreopen2.status == 200);
        wh::Json jre2;
        CHECK(wh::Json::try_parse(rreopen2.body, jre2) && jre2.get("replayed").as_bool(false));

        std::lock_guard<std::mutex> lk(st.mu);
        CHECK(st.abort_calls == 1);
        CHECK(st.action_calls == 1 && st.last_action_id == "handoff");
        CHECK(st.rename_calls == 1 && st.last_rename_kind == "workspace" &&
              st.last_rename_id == "sp1" && st.last_rename_title == "Refactor Auth");
        CHECK(st.close_calls == 1 && st.last_close_kind == "pane" && st.last_close_id == "sp1:p2");
        CHECK(st.starter_calls == 1 && st.last_starter_id == "new-agent");
        CHECK(st.reopen_calls == 1 && st.last_reopen_id == "sp1:p2");
    }

    // 5. 404 no-such-pane error propagation
    {
        auto r1 = unix_request(sock.string(), "POST", "/session/v1/pane/sp9:nope/send", v1,
                               R"({"requestId":"r-404","text":"hello","turnId":"turn-1"})");
        CHECK(r1.ok && r1.status == 404);
        wh::Json j1;
        CHECK(wh::Json::try_parse(r1.body, j1) && j1.get("code").as_str() == "no-such-pane");

        auto r2 = unix_request(sock.string(), "GET",
                               "/session/v1/pane/sp9:nope/events?after=0&epoch=" + srv.epoch(), v1);
        CHECK(r2.ok && r2.status == 404);
        wh::Json j2;
        CHECK(wh::Json::try_parse(r2.body, j2) && j2.get("code").as_str() == "no-such-pane");
    }

    // 6. Strict 64 KiB body limit (413 too-large) & 32 KiB SendRequest.text cap (400 bad-body)
    {
        std::string huge_text(66000, 'A');
        std::string huge_body = R"({"requestId":"big-1","text":")" + huge_text + R"("})";
        CHECK(huge_body.size() > 65536u);
        auto r_big = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1, huge_body);
        CHECK(r_big.ok && r_big.status == 413);
        wh::Json jb;
        CHECK(wh::Json::try_parse(r_big.body, jb) && jb.get("code").as_str() == "too-large");

        // > 32768 bytes text inside <= 64 KiB JSON body -> 400 bad-body (WIRE.md §6)
        std::string over32k(32769u, 'C');
        std::string over32k_body = R"({"requestId":"big-32k","text":")" + over32k + R"("})";
        auto r_32k = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1, over32k_body);
        CHECK(r_32k.ok && r_32k.status == 400);
        wh::Json j32;
        CHECK(wh::Json::try_parse(r_32k.body, j32) && j32.get("code").as_str() == "bad-body");

        // Exact 32768 bytes text succeeds!
        std::string ok_text(32768u, 'B');
        std::string ok_body = R"({"requestId":"ok-32k","text":")" + ok_text + R"("})";
        auto r_ok = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1, ok_body);
        CHECK(r_ok.ok && r_ok.status == 200);
    }

    // 7. 1024-entry dedup ring eviction check
    {
        int calls_before = 0;
        {
            std::lock_guard<std::mutex> lk(st.mu);
            calls_before = st.send_calls;
        }
        const int cap = static_cast<int>(wh::CollieDurableServer::kDedupRingSize);
        CHECK(cap >= 1000);
        for (int i = 0; i < cap; ++i) {
            std::string body = R"({"text":"m","requestId":"ring_)" + std::to_string(i) + R"("})";
            auto r = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1, body);
            if (!r.ok || r.status != 200) {
                CHECK(false);
                break;
            }
        }
        {
            std::lock_guard<std::mutex> lk(st.mu);
            CHECK(st.send_calls == calls_before + cap);
        }
        // Retry ring_0 (still in ring) -> cached with replayed: true!
        {
            auto r = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1,
                                  R"({"text":"m","requestId":"ring_0"})");
            CHECK(r.ok && r.status == 200);
            wh::Json j;
            CHECK(wh::Json::try_parse(r.body, j) && j.get("replayed").as_bool(false));
            std::lock_guard<std::mutex> lk(st.mu);
            CHECK(st.send_calls == calls_before + cap);
        }
        // Insert ring_<cap> -> evicts ring_0!
        {
            auto r = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1,
                                  R"({"text":"m","requestId":"ring_)" + std::to_string(cap) + R"("})");
            CHECK(r.ok && r.status == 200);
            std::lock_guard<std::mutex> lk(st.mu);
            CHECK(st.send_calls == calls_before + cap + 1);
        }
        // Retrying evicted ring_0 executes again.
        {
            auto r0 = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1,
                                   R"({"text":"m","requestId":"ring_0"})");
            CHECK(r0.ok && r0.status == 200);
            std::lock_guard<std::mutex> lk(st.mu);
            CHECK(st.send_calls == calls_before + cap + 2);
        }
    }

    srv.stop();
    fs::remove_all(dir, ec);
}

void test_http_loopback_bearer_auth_and_end_to_end() {
    MockHarnessState st;
    wh::CollieDurableServer srv;
    std::string err;

    CHECK(!srv.start_http("127.0.0.1", 0, "", st.make_adapter(), err));
    CHECK(!err.empty());

    const std::string token = "collie-super-secret-token-9876543210";
    CHECK(srv.start_http("127.0.0.1", 0, token, st.make_adapter(), err));
    CHECK(err.empty());
    CHECK(srv.running());
    CHECK(srv.bound_port() > 0);
    CHECK(srv.socket_path().empty());
    CHECK(!srv.is_phone_active());

    int port = srv.bound_port();

    // 1. Auth checked BEFORE /hello, version, and ready_!
    {
        auto r1 = tcp_request("127.0.0.1", port, "GET", "/session/v1/hello");
        CHECK(r1.ok && r1.status == 401);
        wh::Json j1;
        CHECK(wh::Json::try_parse(r1.body, j1) && j1.get("code").as_str() == "unauthorized");

        auto r2 = tcp_request("127.0.0.1", port, "GET", "/session/v1/snapshot",
                              {{"Authorization", "Bearer wrong-token"},
                               {"X-Collie-Session", "999"}});
        CHECK(r2.ok && r2.status == 401);
        wh::Json j2;
        CHECK(wh::Json::try_parse(r2.body, j2) && j2.get("code").as_str() == "unauthorized");

        std::string near_tok = token;
        near_tok.back() = (near_tok.back() == '0') ? '1' : '0';
        auto r3 = tcp_request("127.0.0.1", port, "GET", "/session/v1/hello",
                              {{"Authorization", "Bearer " + near_tok}});
        CHECK(r3.ok && r3.status == 401);

        CHECK(!srv.is_phone_active());
    }

    // 2. Valid Bearer token: /hello succeeds (ready=false), /snapshot returns 503 starting.
    const std::pair<std::string, std::string> auth = {"Authorization", "Bearer " + token};
    {
        auto rh = tcp_request("127.0.0.1", port, "GET", "/session/v1/hello", {auth});
        CHECK(rh.ok && rh.status == 200);
        CHECK(srv.is_phone_active());
        wh::Json jh;
        CHECK(wh::Json::try_parse(rh.body, jh));
        CHECK(jh.get("service").as_str() == "collie-durable");
        CHECK(jh.get("ready").as_bool(true) == false);

        auto rs = tcp_request("127.0.0.1", port, "GET", "/session/v1/snapshot",
                              {auth, {"X-Collie-Session", "1"}});
        CHECK(rs.ok && rs.status == 503);
        wh::Json js;
        CHECK(wh::Json::try_parse(rs.body, js) && js.get("code").as_str() == "starting");
    }

    // 3. Ready -> snapshot + 304 + POST /send + 413 too-large over TCP HTTP!
    srv.set_ready(true);
    {
        auto rs = tcp_request("127.0.0.1", port, "GET", "/session/v1/snapshot",
                              {auth, {"X-Collie-Session", "1"}});
        CHECK(rs.ok && rs.status == 200);
        std::string etag = rs.headers["etag"];
        CHECK(etag == "\"" + srv.epoch() + "-1\"");

        auto r304 = tcp_request("127.0.0.1", port, "GET", "/session/v1/snapshot",
                                {auth, {"X-Collie-Session", "1"}, {"If-None-Match", etag}});
        CHECK(r304.ok && r304.status == 304);

        auto rsend = tcp_request("127.0.0.1", port, "POST", "/session/v1/pane/sp1:p1/send",
                                 {auth, {"X-Collie-Session", "1"}},
                                 R"({"text":"hello over tcp","requestId":"tcp-1","turnId":"turn-1"})");
        CHECK(rsend.ok && rsend.status == 200);

        std::string oversized(70000, 'X');
        auto r413 = tcp_request("127.0.0.1", port, "POST", "/session/v1/pane/sp1:p1/send",
                                {auth, {"X-Collie-Session", "1"}},
                                R"({"requestId":"tcp-big","text":")" + oversized + R"("})");
        CHECK(r413.ok && r413.status == 413);
        wh::Json j413;
        CHECK(wh::Json::try_parse(r413.body, j413) && j413.get("code").as_str() == "too-large");
    }

    srv.stop();
    CHECK(!srv.running());
    CHECK(srv.bound_port() == 0);
}

void test_h3_concurrent_idempotent_dedup() {
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / ("wh_collie_w3_h3_" + std::to_string(::getpid()));
    fs::path sock = dir / "collie.sock";
    std::error_code ec;
    fs::remove_all(dir, ec);

    std::atomic<int> exec_count{0};
    std::atomic<bool> entered_fn{false};
    std::atomic<bool> fail_once{true};

    wh::CollieAdapter ad;
    ad.host_name = "h3-host";
    ad.get_revision = []() -> uint64_t { return 1; };
    ad.build_snapshot_json = []() -> wh::Json {
        wh::Json j = wh::Json::object();
        j["rev"] = 1;
        return j;
    };
    ad.on_send = [&](const std::string& /*pane_id*/,
                     const std::string& text,
                     bool /*steer*/,
                     const std::string& /*request_id*/,
                     const std::string& /*turn_id*/,
                     const std::string& /*ask_id*/,
                     wh::Json& out,
                     int& err_status,
                     wh::Json& err_body) -> bool {
        if (text == "retry-after-422" && fail_once.exchange(false)) {
            err_status = 422;
            err_body = wh::Json::object();
            err_body["code"] = "action-refused";
            return false;
        }
        exec_count.fetch_add(1, std::memory_order_relaxed);
        entered_fn.store(true, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        out = wh::Json::object();
        out["ok"] = true;
        out["seq"] = exec_count.load(std::memory_order_relaxed);
        return true;
    };

    wh::CollieDurableServer srv;
    std::string err;
    CHECK(srv.start_unix(sock.string(), std::move(ad), err));
    srv.set_ready(true);

    const std::vector<std::pair<std::string, std::string>> v1 = {{"X-Collie-Session", "1"}};
    const std::string body_same = R"({"requestId":"conc-req-1","text":"same payload"})";
    const std::string body_diff = R"({"requestId":"conc-req-1","text":"different payload"})";

    ClientResp resp1, resp2, resp_conflict;
    std::thread t1([&]() {
        resp1 = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1, body_same);
    });
    // Wait until t1 has entered fn() and holds the in_flight slot!
    for (int i = 0; i < 100 && !entered_fn.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(entered_fn.load(std::memory_order_acquire));

    // Concurrent duplicate request with SAME payload waits for t1 and receives replayed: true
    std::thread t2([&]() {
        resp2 = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1, body_same);
    });
    // Concurrent request with DIFFERENT payload immediately returns 409 request-id-reused
    std::thread t3([&]() {
        resp_conflict = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1, body_diff);
    });

    t1.join();
    t2.join();
    t3.join();

    CHECK(exec_count.load() == 1);
    CHECK(resp1.ok && resp1.status == 200);
    CHECK(resp2.ok && resp2.status == 200);
    wh::Json j1, j2;
    CHECK(wh::Json::try_parse(resp1.body, j1) && j1.get("ok").as_bool(false) && !j1.has("replayed"));
    CHECK(wh::Json::try_parse(resp2.body, j2) && j2.get("ok").as_bool(false) &&
          j2.get("replayed").as_bool(false) == true);

    CHECK(resp_conflict.ok && resp_conflict.status == 409);
    wh::Json jc;
    CHECK(wh::Json::try_parse(resp_conflict.body, jc) && jc.get("code").as_str() == "request-id-reused");

    // 422 response must NOT be cached: retrying the SAME requestId succeeds!
    const std::string body_retry = R"({"requestId":"retry-422-req","text":"retry-after-422"})";
    auto r422 = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1, body_retry);
    CHECK(r422.ok && r422.status == 422);
    auto r200 = unix_request(sock.string(), "POST", "/session/v1/pane/sp1:p1/send", v1, body_retry);
    CHECK(r200.ok && r200.status == 200);
    CHECK(exec_count.load() == 2);

    srv.stop();
    fs::remove_all(dir, ec);
}

void test_m4_m5_transport_hardening() {
    namespace fs = std::filesystem;
    MockHarnessState st;
    wh::CollieDurableServer srv;
    std::string err;

    const std::string good_tok = "collie-valid-token-32-bytes-0123456789";

    // M4: Reject non-loopback binds (0.0.0.0, LAN IP)
    CHECK(!srv.start_http("0.0.0.0", 0, good_tok, st.make_adapter(), err));
    CHECK(!err.empty());
    CHECK(!srv.start_http("192.168.1.10", 0, good_tok, st.make_adapter(), err));
    CHECK(!err.empty());

    // M4: Reject short tokens (< 32 bytes), whitespace-padded, or space-containing tokens
    CHECK(!srv.start_http("127.0.0.1", 0, "short-token-under-32", st.make_adapter(), err));
    CHECK(!err.empty());
    CHECK(!srv.start_http("127.0.0.1", 0, " " + good_tok, st.make_adapter(), err));
    CHECK(!err.empty());
    CHECK(!srv.start_http("127.0.0.1", 0, "token with spaces that is over thirty two bytes!", st.make_adapter(), err));
    CHECK(!err.empty());

    // M5 + L2: start_unix refuses regular file, symlink parent dir, and paths > 103 bytes
    fs::path dir = fs::temp_directory_path() / ("wh_collie_m5_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    fs::path reg = dir / "regular.file";
    {
        std::ofstream f(reg);
        f << "precious-data";
    }
    CHECK(!srv.start_unix(reg.string(), st.make_adapter(), err));
    CHECK(fs::exists(reg, ec)); // MUST NOT be unlinked!

    // Symlink parent directory must be refused
    fs::path real_dir = dir / "real_sub";
    fs::create_directories(real_dir, ec);
    fs::path link_dir = dir / "link_sub";
    fs::create_directory_symlink(real_dir, link_dir, ec);
    if (!ec) {
        CHECK(!srv.start_unix((link_dir / "c.sock").string(), st.make_adapter(), err));
        CHECK(!err.empty());
    }

    // Socket path > 103 bytes must be refused
    std::string over_103 = "/tmp/" + std::string(105, 'a') + ".sock";
    CHECK(over_103.size() > 103u);
    CHECK(!srv.start_unix(over_103, st.make_adapter(), err));
    CHECK(!err.empty());

    fs::remove_all(dir, ec);
}

} // namespace

int main() {
    test_unix_privacy_walk_and_lifecycle();
    test_unix_hello_readiness_version_and_snapshot_etag();
    test_events_mutations_idempotency_and_limits();
    test_http_loopback_bearer_auth_and_end_to_end();
    test_h3_concurrent_idempotent_dedup();
    test_m4_m5_transport_hardening();

    std::printf("[W3] %d/%d assertions passed (%d failed)\n",
                g_tests_passed, g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
