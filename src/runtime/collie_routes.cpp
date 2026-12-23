#include "harness/collie_bridge.hpp"

#ifndef _WIN32
#include "harness/sha256.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace wh {

CollieDurableServer::HttpResponseData CollieDurableServer::route_request(const HttpRequest& req) {
    // Check order per WIRE.md §2: (Bearer token already checked) -> version (409) -> hello -> ready (503) -> route (404)
    auto ver_it = req.headers.find("x-collie-session");

    if (req.method == "GET" && req.path == "/session/v1/hello") {
        if (ver_it != req.headers.end() && trim(ver_it->second) != "1") {
            return make_incompatible(ver_it->second);
        }
        return handle_hello();
    }

    if (ver_it == req.headers.end() || trim(ver_it->second) != "1") {
        return make_incompatible(ver_it == req.headers.end() ? "" : ver_it->second);
    }

    if (!ready_.load(std::memory_order_acquire)) {
        return make_error(503, "starting");
    }

    static constexpr const char* kPrefix = "/session/v1/";
    static constexpr size_t kPrefixLen   = 12;
    if (req.path.size() <= kPrefixLen || req.path.compare(0, kPrefixLen, kPrefix) != 0) {
        return make_error(404, "not-found");
    }
    std::string sub = req.path.substr(kPrefixLen);

    if (req.method == "GET" && sub == "snapshot") {
        return handle_snapshot(req);
    }

    if (req.method == "GET" && sub == "conversations") {
        return handle_conversations(req);
    }

    if (req.method == "GET" && sub.compare(0, 13, "conversation/") == 0) {
        std::string rest = sub.substr(13);
        size_t slash = rest.find('/');
        if (slash != std::string::npos && slash > 0) {
            std::string raw_id = rest.substr(0, slash);
            std::string tail   = rest.substr(slash + 1);
            if (tail == "items") {
                std::string conv_id;
                if (!url_decode(raw_id, conv_id, false) || !is_valid_id(conv_id)) {
                    return make_error(400, "bad-id");
                }
                return handle_conversation_items(conv_id, req);
            }
        }
        return make_error(404, "not-found");
    }

    if (sub.compare(0, 5, "pane/") == 0) {
        std::string rest = sub.substr(5);
        size_t slash = rest.find('/');
        if (slash != std::string::npos && slash > 0) {
            std::string raw_id = rest.substr(0, slash);
            std::string tail   = rest.substr(slash + 1);
            if (tail.find('/') == std::string::npos) {
                std::string pane_id;
                if (!url_decode(raw_id, pane_id, false) || !is_valid_id(pane_id)) {
                    return make_error(400, "bad-id");
                }
                if (req.method == "GET" && tail == "events") {
                    return handle_pane_events(pane_id, req);
                }
                if (req.method == "POST" && tail == "send") {
                    return handle_pane_send(pane_id, req);
                }
                if (req.method == "POST" && tail == "answer") {
                    return handle_pane_answer(pane_id, req);
                }
                if (req.method == "POST" && tail == "abort") {
                    return handle_pane_abort(pane_id, req);
                }
                if (req.method == "POST" && tail == "action") {
                    return handle_pane_action(pane_id, req);
                }
            }
        }
        return make_error(404, "not-found");
    }

    if (req.method == "POST" && sub == "rename") {
        return handle_rename(req);
    }

    if (req.method == "POST" && sub == "close") {
        return handle_close(req);
    }

    if (req.method == "POST" && sub == "reopen") {
        return handle_reopen(req);
    }

    if (req.method == "POST" && sub.compare(0, 8, "starter/") == 0) {
        std::string raw_id = sub.substr(8);
        if (!raw_id.empty() && raw_id.find('/') == std::string::npos) {
            std::string starter_id;
            if (!url_decode(raw_id, starter_id, false) || !is_valid_id(starter_id)) {
                return make_error(400, "bad-id");
            }
            return handle_starter(starter_id, req);
        }
        return make_error(404, "not-found");
    }

    return make_error(404, "not-found");
}

CollieDurableServer::HttpResponseData CollieDurableServer::handle_hello() {
    Json j = Json::object();
    j["service"] = "collie-durable";

    Json proto = Json::object();
    proto["min"] = 1;
    proto["max"] = 1;
    j["protocol"] = std::move(proto);

    Json host = Json::object();
    host["name"] = adapter_.host_name;
    j["host"] = std::move(host);

    j["epoch"] = epoch_;
    j["ready"] = ready_.load(std::memory_order_acquire);

    const bool has_send = static_cast<bool>(adapter_.on_send);
    Json caps = Json::object();
    caps["asks"]     = static_cast<bool>(adapter_.on_answer);
    caps["starters"] = static_cast<bool>(adapter_.on_starter);
    caps["send"]     = has_send;
    caps["steer"]    = has_send && adapter_.supports_steer;
    caps["abort"]    = static_cast<bool>(adapter_.on_abort);
    caps["rename"]   = static_cast<bool>(adapter_.on_rename);
    caps["close"]    = static_cast<bool>(adapter_.on_close);
    caps["actions"]  = static_cast<bool>(adapter_.on_action);
    caps["history"]  = static_cast<bool>(adapter_.list_conversations && adapter_.get_conversation_items);
    caps["reopen"]   = static_cast<bool>(adapter_.on_reopen);
    caps["terminal"] = false;
    j["caps"] = std::move(caps);

    return make_json(200, j);
}

CollieDurableServer::HttpResponseData CollieDurableServer::handle_snapshot(const HttpRequest& req) {
    uint64_t rev = adapter_.get_revision ? adapter_.get_revision() : 0;
    std::string etag = "\"" + epoch_ + "-" + std::to_string(rev) + "\"";

    auto inm_it = req.headers.find("if-none-match");
    if (inm_it != req.headers.end() && etag_matches(inm_it->second, etag)) {
        HttpResponseData r;
        r.status   = 304;
        r.has_body = false;
        r.extra_headers.emplace_back("ETag", etag);
        return r;
    }

    Json snap = adapter_.build_snapshot_json ? adapter_.build_snapshot_json() : Json::object();
    if (snap.is_object()) {
        snap["epoch"] = epoch_;
        if (!snap.has("rev")) snap["rev"] = rev;
        if (!adapter_.on_starter && snap.has("starters")) {
            snap["starters"] = Json::array();
        }
    }
    // Re-read rev in case build_snapshot_json expired an overdue ask and bumped rev
    if (snap.is_object() && snap.has("rev") && snap.get("rev").is_number()) {
        uint64_t snap_rev = static_cast<uint64_t>(snap.get("rev").as_int(static_cast<int64_t>(rev)));
        etag = "\"" + epoch_ + "-" + std::to_string(snap_rev) + "\"";
    }
    HttpResponseData r = make_json(200, snap);
    r.extra_headers.emplace_back("ETag", etag);
    return r;
}

CollieDurableServer::HttpResponseData CollieDurableServer::handle_pane_events(
    const std::string& pane_id, const HttpRequest& req) {
    if (!adapter_.get_pane_events) {
        return make_error(409, "not-supported");
    }
    std::map<std::string, std::string> qp;
    if (!parse_query(req.query, qp)) {
        return make_error(400, "bad-cursor");
    }

    auto aft_it = qp.find("after");
    auto ep_it  = qp.find("epoch");
    if (aft_it == qp.end() || aft_it->second.empty() || ep_it == qp.end() || ep_it->second.empty()) {
        return make_error(400, "bad-cursor");
    }
    uint64_t after = 0;
    if (!parse_u64(aft_it->second, after)) {
        return make_error(400, "bad-cursor");
    }
    const std::string& req_epoch = ep_it->second;

    Json out = Json::object();
    int err_status = 500;
    Json err_body;
    if (!adapter_.get_pane_events(pane_id, after, req_epoch, epoch_, out, err_status, err_body)) {
        return make_problem(err_status, err_body, "internal");
    }

    if (out.is_object()) {
        out["epoch"] = epoch_;
        if (req_epoch != epoch_ && !out.has("reset")) {
            out["reset"] = true;
        }
    }
    return make_json(200, out);
}

CollieDurableServer::HttpResponseData CollieDurableServer::run_idempotent(
    const std::string& request_id,
    const std::string& fingerprint,
    const std::function<HttpResponseData()>& fn) {
    if (request_id.empty()) {
        return fn();
    }

    std::shared_ptr<std::condition_variable> my_cv;
    {
        std::unique_lock<std::mutex> lk(dedup_mu_);
        for (;;) {
            auto it = dedup_map_.find(request_id);
            if (it != dedup_map_.end()) {
                if (it->second.fingerprint != fingerprint) {
                    return make_error(409, "request-id-reused");
                }
                if (it->second.in_flight) {
                    auto wait_cv = it->second.cv;
                    const bool done = wait_cv->wait_for(
                        lk,
                        std::chrono::milliseconds(kClientTimeoutMs),
                        [&]() {
                            if (stop_requested_.load(std::memory_order_acquire)) return true;
                            auto wit = dedup_map_.find(request_id);
                            return wit == dedup_map_.end() || !wit->second.in_flight;
                        });
                    if (stop_requested_.load(std::memory_order_acquire)) {
                        return make_error(503, "stopping");
                    }
                    if (!done) {
                        return make_error(503, "busy");
                    }
                    continue;
                }

                HttpResponseData cached;
                cached.status   = it->second.status;
                cached.has_body = true;
                Json parsed;
                if (Json::try_parse(it->second.response_json, parsed) && parsed.is_object()) {
                    parsed["replayed"] = true;
                    cached.body = parsed.dump();
                } else {
                    cached.body = it->second.response_json;
                }
                return cached;
            }

            // Reserve in_flight slot BEFORE executing fn() so concurrent duplicate requestIds coalesce!
            size_t attempts = dedup_order_.size();
            while (dedup_order_.size() >= kDedupRingSize && attempts-- > 0) {
                const std::string oldest = dedup_order_.front();
                dedup_order_.pop_front();
                auto oit = dedup_map_.find(oldest);
                if (oit == dedup_map_.end()) continue;
                if (oit->second.in_flight) {
                    dedup_order_.push_back(oldest);
                    continue;
                }
                dedup_map_.erase(oit);
            }

            my_cv = std::make_shared<std::condition_variable>();
            DedupEntry entry;
            entry.fingerprint = fingerprint;
            entry.in_flight   = true;
            entry.cv          = my_cv;
            dedup_map_[request_id] = std::move(entry);
            dedup_order_.push_back(request_id);
            break;
        }
    }

    bool committed = false;
    struct InFlightGuard {
        CollieDurableServer*                     self;
        const std::string&                       req_id;
        std::shared_ptr<std::condition_variable> cv;
        bool&                                    committed;
        ~InFlightGuard() {
            if (!committed) {
                std::lock_guard<std::mutex> lk(self->dedup_mu_);
                self->dedup_map_.erase(req_id);
                self->dedup_order_.erase(
                    std::remove(self->dedup_order_.begin(), self->dedup_order_.end(), req_id),
                    self->dedup_order_.end());
                if (cv) cv->notify_all();
            }
        }
    } guard{this, request_id, my_cv, committed};

    HttpResponseData fresh = fn();

    {
        std::lock_guard<std::mutex> lk(dedup_mu_);
        // WIRE.md §7.6: cache successful (2xx) responses; erase on 422 / >= 500 (and other non-2xx)
        // so clients can retry the same requestId cleanly!
        if (fresh.status >= 200 && fresh.status < 300) {
            auto it = dedup_map_.find(request_id);
            if (it != dedup_map_.end()) {
                it->second.status        = fresh.status;
                it->second.response_json = fresh.body;
                it->second.in_flight     = false;
            }
        } else {
            dedup_map_.erase(request_id);
            dedup_order_.erase(
                std::remove(dedup_order_.begin(), dedup_order_.end(), request_id),
                dedup_order_.end());
        }
        committed = true;
    }
    if (my_cv) my_cv->notify_all();
    return fresh;
}

int CollieDurableServer::parse_json_object_body(const std::string& body, Json& out, bool allow_empty) {
    std::string trimmed = trim(body);
    if (trimmed.empty()) {
        if (!allow_empty) return 2;
        out = Json::object();
        return 0;
    }
    if (!Json::try_parse(trimmed, out)) {
        return 1; // bad-json
    }
    if (!out.is_object()) {
        return 2; // bad-body
    }
    return 0;
}

CollieDurableServer::HttpResponseData CollieDurableServer::handle_pane_send(
    const std::string& pane_id, const HttpRequest& req) {
    if (!adapter_.on_send) return make_error(409, "not-supported");
    Json body;
    int prc = parse_json_object_body(req.body, body, true);
    if (prc == 1) return make_error(400, "bad-json");
    if (prc != 0) return make_error(400, "bad-body");

    if (!body.has("requestId") || !body.get("requestId").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string request_id = body.get("requestId").as_str();
    if (!is_valid_id(request_id)) return make_error(400, "bad-id");

    if (!body.has("text") || !body.get("text").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string text = body.get("text").as_str();
    if (text.empty() || text.size() > 32768u) {
        return make_error(400, "bad-body");
    }

    bool steer = false;
    if (body.has("steer") && !body.get("steer").is_null()) {
        if (!body.get("steer").is_bool()) return make_error(400, "bad-body");
        steer = body.get("steer").as_bool();
    }
    if (steer && !adapter_.supports_steer) {
        return make_error(409, "not-supported");
    }

    bool has_turn = body.has("turnId") && !body.get("turnId").is_null();
    bool has_ask  = body.has("askId")  && !body.get("askId").is_null();
    if (has_turn && has_ask) {
        return make_error(400, "bad-body");
    }
    std::string turn_id;
    std::string ask_id;
    if (has_turn) {
        if (!body.get("turnId").is_string()) return make_error(400, "bad-body");
        turn_id = body.get("turnId").as_str();
        if (!is_valid_id(turn_id)) return make_error(400, "bad-id");
    }
    if (has_ask) {
        if (!body.get("askId").is_string()) return make_error(400, "bad-body");
        ask_id = body.get("askId").as_str();
        if (!is_valid_id(ask_id)) return make_error(400, "bad-id");
    }

    std::string fp = Sha256::hash_hex(
        "send\n" + pane_id + "\n" + text + "\n" + (steer ? "1" : "0") + "\n" + turn_id + "\n" + ask_id);

    return run_idempotent(request_id, fp, [&]() -> HttpResponseData {
        Json out;
        int err_status = 400;
        Json err_body;
        if (!adapter_.on_send(pane_id, text, steer, request_id, turn_id, ask_id, out, err_status, err_body)) {
            return make_problem(err_status, err_body, "internal");
        }
        if (!out.is_object()) {
            out = Json::object();
            out["ok"] = true;
        }
        return make_json(200, out);
    });
}

CollieDurableServer::HttpResponseData CollieDurableServer::handle_pane_answer(
    const std::string& pane_id, const HttpRequest& req) {
    if (!adapter_.on_answer) return make_error(409, "not-supported");
    Json body;
    int prc = parse_json_object_body(req.body, body, true);
    if (prc == 1) return make_error(400, "bad-json");
    if (prc != 0) return make_error(400, "bad-body");

    if (!body.has("requestId") || !body.get("requestId").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string request_id = body.get("requestId").as_str();
    if (!is_valid_id(request_id)) return make_error(400, "bad-id");

    if (!body.has("askId") || !body.get("askId").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string ask_id = body.get("askId").as_str();
    if (!is_valid_id(ask_id)) return make_error(400, "bad-id");

    if (!body.has("revision") || !body.get("revision").is_number()) {
        return make_error(400, "bad-body");
    }
    double rev_d = body.get("revision").as_num(-1.0);
    if (rev_d < 1.0 || rev_d > 4294967295.0 || std::floor(rev_d) != rev_d) {
        return make_error(400, "bad-body");
    }
    uint32_t revision = static_cast<uint32_t>(rev_d);

    if (!body.has("answer") || !body.get("answer").is_object()) {
        return make_error(400, "bad-body");
    }
    const Json& ans = body.get("answer");
    // Validate IDs and basic structure inside answer per WIRE.md §4 & §7.14
    const bool has_opt_id  = ans.has("optionId")  && !ans.get("optionId").is_null();
    const bool has_opt_ids = ans.has("optionIds") && !ans.get("optionIds").is_null();
    const bool has_text    = ans.has("text")      && !ans.get("text").is_null();
    const bool has_values  = ans.has("values")    && !ans.get("values").is_null();
    const int shape_count  = (has_opt_id ? 1 : 0) + (has_opt_ids ? 1 : 0) + (has_text ? 1 : 0) + (has_values ? 1 : 0);
    if (shape_count != 1) {
        return make_error(400, "bad-body");
    }
    if (has_opt_id) {
        if (!ans.get("optionId").is_string()) return make_error(400, "bad-body");
        if (!is_valid_id(ans.get("optionId").as_str())) return make_error(400, "bad-id");
        if (ans.has("note") && !ans.get("note").is_null()) {
            if (!ans.get("note").is_string() || ans.get("note").as_str().size() > 2048u) {
                return make_error(400, "bad-body");
            }
        }
    } else if (has_opt_ids) {
        if (!ans.get("optionIds").is_array()) return make_error(400, "bad-body");
        const auto& arr = ans.get("optionIds").as_arr();
        if (arr.empty() || arr.size() > 8u) return make_error(400, "bad-body");
        for (const auto& el : arr) {
            if (!el.is_string()) return make_error(400, "bad-body");
            if (!is_valid_id(el.as_str())) return make_error(400, "bad-id");
        }
    } else if (has_text) {
        if (!ans.get("text").is_string()) return make_error(400, "bad-body");
        const std::string& t = ans.get("text").as_str();
        if (t.empty() || t.size() > 8000u) return make_error(400, "bad-body");
    } else if (has_values) {
        if (!ans.get("values").is_object()) return make_error(400, "bad-body");
        for (const auto& [k, v] : ans.get("values").as_obj()) {
            if (!is_valid_id(k)) return make_error(400, "bad-id");
            if (v.is_string() && v.as_str().size() > 8000u) return make_error(400, "bad-body");
        }
    }

    std::string fp = Sha256::hash_hex(
        "answer\n" + pane_id + "\n" + ask_id + "\n" + std::to_string(revision) + "\n" + ans.dump());

    return run_idempotent(request_id, fp, [&]() -> HttpResponseData {
        Json out;
        int err_status = 400;
        Json err_body;
        if (!adapter_.on_answer(pane_id, ask_id, revision, ans, out, err_status, err_body)) {
            return make_problem(err_status, err_body, "internal");
        }
        if (!out.is_object()) {
            out = Json::object();
            out["result"] = "taken";
        }
        return make_json(200, out);
    });
}

CollieDurableServer::HttpResponseData CollieDurableServer::handle_pane_abort(
    const std::string& pane_id, const HttpRequest& req) {
    if (!adapter_.on_abort) return make_error(409, "not-supported");
    Json body;
    int prc = parse_json_object_body(req.body, body, true);
    if (prc == 1) return make_error(400, "bad-json");
    if (prc != 0) return make_error(400, "bad-body");

    if (!body.has("requestId") || !body.get("requestId").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string request_id = body.get("requestId").as_str();
    if (!is_valid_id(request_id)) return make_error(400, "bad-id");

    bool has_turn = body.has("turnId") && !body.get("turnId").is_null();
    bool has_ask  = body.has("askId")  && !body.get("askId").is_null();
    if (has_turn && has_ask) {
        return make_error(400, "bad-body");
    }
    std::string turn_id;
    std::string ask_id;
    if (has_turn) {
        if (!body.get("turnId").is_string()) return make_error(400, "bad-body");
        turn_id = body.get("turnId").as_str();
        if (!is_valid_id(turn_id)) return make_error(400, "bad-id");
    }
    if (has_ask) {
        if (!body.get("askId").is_string()) return make_error(400, "bad-body");
        ask_id = body.get("askId").as_str();
        if (!is_valid_id(ask_id)) return make_error(400, "bad-id");
    }

    std::string fp = Sha256::hash_hex("abort\n" + pane_id + "\n" + turn_id + "\n" + ask_id);

    return run_idempotent(request_id, fp, [&]() -> HttpResponseData {
        int err_status = 400;
        Json err_body;
        if (!adapter_.on_abort(pane_id, turn_id, ask_id, err_status, err_body)) {
            return make_problem(err_status, err_body, "internal");
        }
        Json out = Json::object();
        out["ok"] = true;
        return make_json(200, out);
    });
}

CollieDurableServer::HttpResponseData CollieDurableServer::handle_pane_action(
    const std::string& pane_id, const HttpRequest& req) {
    if (!adapter_.on_action) return make_error(409, "not-supported");
    Json body;
    int prc = parse_json_object_body(req.body, body, true);
    if (prc == 1) return make_error(400, "bad-json");
    if (prc != 0) return make_error(400, "bad-body");

    if (!body.has("requestId") || !body.get("requestId").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string request_id = body.get("requestId").as_str();
    if (!is_valid_id(request_id)) return make_error(400, "bad-id");

    if (!body.has("actionId") || !body.get("actionId").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string action_id = body.get("actionId").as_str();
    if (!is_valid_id(action_id)) return make_error(400, "bad-id");

    std::string turn_id;
    if (body.has("turnId") && !body.get("turnId").is_null()) {
        if (!body.get("turnId").is_string()) return make_error(400, "bad-body");
        turn_id = body.get("turnId").as_str();
        if (!is_valid_id(turn_id)) return make_error(400, "bad-id");
    }

    std::string fp = Sha256::hash_hex("action\n" + pane_id + "\n" + action_id + "\n" + turn_id);

    return run_idempotent(request_id, fp, [&]() -> HttpResponseData {
        Json out;
        int err_status = 400;
        Json err_body;
        if (!adapter_.on_action(pane_id, action_id, turn_id, out, err_status, err_body)) {
            return make_problem(err_status, err_body, "internal");
        }
        if (!out.is_object()) {
            out = Json::object();
            out["ok"] = true;
        }
        return make_json(200, out);
    });
}

CollieDurableServer::HttpResponseData CollieDurableServer::handle_rename(const HttpRequest& req) {
    if (!adapter_.on_rename) return make_error(409, "not-supported");
    Json body;
    int prc = parse_json_object_body(req.body, body, true);
    if (prc == 1) return make_error(400, "bad-json");
    if (prc != 0) return make_error(400, "bad-body");

    if (!body.has("requestId") || !body.get("requestId").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string request_id = body.get("requestId").as_str();
    if (!is_valid_id(request_id)) return make_error(400, "bad-id");

    if (!body.has("kind") || !body.get("kind").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string kind = body.get("kind").as_str();
    if (kind != "workspace" && kind != "tab") {
        return make_error(400, "bad-body");
    }

    if (!body.has("id") || !body.get("id").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string target_id = body.get("id").as_str();
    if (!is_valid_id(target_id)) return make_error(400, "bad-id");

    if (!body.has("title") || !body.get("title").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string new_title = trim(body.get("title").as_str());
    size_t cp = utf8_codepoints(new_title);
    if (cp < 1 || cp > 120 || has_control_chars(new_title)) {
        return make_error(400, "bad-body");
    }

    std::string fp = Sha256::hash_hex("rename\n" + kind + "\n" + target_id + "\n" + new_title);

    return run_idempotent(request_id, fp, [&]() -> HttpResponseData {
        int err_status = 400;
        Json err_body;
        if (!adapter_.on_rename(kind, target_id, new_title, err_status, err_body)) {
            return make_problem(err_status, err_body, "internal");
        }
        Json out = Json::object();
        out["ok"] = true;
        return make_json(200, out);
    });
}

CollieDurableServer::HttpResponseData CollieDurableServer::handle_close(const HttpRequest& req) {
    if (!adapter_.on_close) return make_error(409, "not-supported");
    Json body;
    int prc = parse_json_object_body(req.body, body, true);
    if (prc == 1) return make_error(400, "bad-json");
    if (prc != 0) return make_error(400, "bad-body");

    if (!body.has("requestId") || !body.get("requestId").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string request_id = body.get("requestId").as_str();
    if (!is_valid_id(request_id)) return make_error(400, "bad-id");

    if (!body.has("kind") || !body.get("kind").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string kind = body.get("kind").as_str();
    if (kind != "pane" && kind != "tab" && kind != "workspace") {
        return make_error(400, "bad-body");
    }

    if (!body.has("id") || !body.get("id").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string target_id = body.get("id").as_str();
    if (!is_valid_id(target_id)) return make_error(400, "bad-id");

    std::string fp = Sha256::hash_hex("close\n" + kind + "\n" + target_id);

    return run_idempotent(request_id, fp, [&]() -> HttpResponseData {
        int err_status = 400;
        Json err_body;
        if (!adapter_.on_close(kind, target_id, err_status, err_body)) {
            return make_problem(err_status, err_body, "internal");
        }
        Json out = Json::object();
        out["ok"] = true;
        return make_json(200, out);
    });
}

CollieDurableServer::HttpResponseData CollieDurableServer::handle_starter(
    const std::string& starter_id, const HttpRequest& req) {
    if (!adapter_.on_starter) return make_error(409, "not-supported");
    Json body;
    int prc = parse_json_object_body(req.body, body, true);
    if (prc == 1) return make_error(400, "bad-json");
    if (prc != 0) return make_error(400, "bad-body");

    if (!body.has("requestId") || !body.get("requestId").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string request_id = body.get("requestId").as_str();
    if (!is_valid_id(request_id)) return make_error(400, "bad-id");

    std::string fp = Sha256::hash_hex("starter\n" + starter_id);

    return run_idempotent(request_id, fp, [&]() -> HttpResponseData {
        Json out;
        int err_status = 400;
        Json err_body;
        if (!adapter_.on_starter(starter_id, out, err_status, err_body)) {
            return make_problem(err_status, err_body, "internal");
        }
        if (!out.is_object()) {
            out = Json::object();
        }
        return make_json(200, out);
    });
}

CollieDurableServer::HttpResponseData CollieDurableServer::handle_conversations(const HttpRequest& req) {
    if (!adapter_.list_conversations || !adapter_.get_conversation_items) {
        return make_error(409, "not-supported");
    }
    std::map<std::string, std::string> qp;
    if (!parse_query(req.query, qp)) {
        return make_error(400, "bad-cursor");
    }

    std::string after_cursor;
    auto aft_it = qp.find("after");
    if (aft_it != qp.end() && !aft_it->second.empty()) {
        after_cursor = aft_it->second;
        if (!is_valid_history_cursor(after_cursor)) {
            return make_error(400, "bad-cursor");
        }
    }

    uint32_t limit = 100u;
    auto lim_it = qp.find("limit");
    if (lim_it != qp.end() && !lim_it->second.empty()) {
        uint64_t parsed_lim = 0;
        if (!parse_u64(lim_it->second, parsed_lim) || parsed_lim == 0) {
            return make_error(400, "bad-cursor");
        }
        limit = static_cast<uint32_t>(std::min<uint64_t>(parsed_lim, 100u));
    }

    Json out;
    int err_status = 500;
    Json err_body;
    if (!adapter_.list_conversations(after_cursor, limit, out, err_status, err_body)) {
        return make_problem(err_status, err_body, "internal");
    }
    if (!out.is_object()) {
        out = Json::object();
        out["items"] = Json::array();
    }
    return make_json(200, out);
}

CollieDurableServer::HttpResponseData CollieDurableServer::handle_conversation_items(
    const std::string& conv_id, const HttpRequest& req) {
    if (!adapter_.list_conversations || !adapter_.get_conversation_items) {
        return make_error(409, "not-supported");
    }
    std::map<std::string, std::string> qp;
    if (!parse_query(req.query, qp)) {
        return make_error(400, "bad-cursor");
    }

    std::string after_cursor;
    auto aft_it = qp.find("after");
    if (aft_it != qp.end() && !aft_it->second.empty()) {
        after_cursor = aft_it->second;
        if (!is_valid_history_cursor(after_cursor)) {
            return make_error(400, "bad-cursor");
        }
    }

    uint32_t limit = 1000u;
    auto lim_it = qp.find("limit");
    if (lim_it != qp.end() && !lim_it->second.empty()) {
        uint64_t parsed_lim = 0;
        if (!parse_u64(lim_it->second, parsed_lim) || parsed_lim == 0) {
            return make_error(400, "bad-cursor");
        }
        limit = static_cast<uint32_t>(std::min<uint64_t>(parsed_lim, 1000u));
    }

    Json out;
    int err_status = 500;
    Json err_body;
    if (!adapter_.get_conversation_items(conv_id, after_cursor, limit, out, err_status, err_body)) {
        return make_problem(err_status, err_body, "internal");
    }
    if (!out.is_object()) {
        out = Json::object();
        out["items"] = Json::array();
        out["more"]  = false;
    }
    return make_json(200, out);
}

CollieDurableServer::HttpResponseData CollieDurableServer::handle_reopen(const HttpRequest& req) {
    if (!adapter_.on_reopen) return make_error(409, "not-supported");
    Json body;
    int prc = parse_json_object_body(req.body, body, true);
    if (prc == 1) return make_error(400, "bad-json");
    if (prc != 0) return make_error(400, "bad-body");

    if (!body.has("requestId") || !body.get("requestId").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string request_id = body.get("requestId").as_str();
    if (!is_valid_id(request_id)) return make_error(400, "bad-id");

    if (!body.has("id") || !body.get("id").is_string()) {
        return make_error(400, "bad-body");
    }
    std::string conv_id = body.get("id").as_str();
    if (!is_valid_id(conv_id)) return make_error(400, "bad-id");

    std::string fp = Sha256::hash_hex("reopen\n" + conv_id);

    return run_idempotent(request_id, fp, [&]() -> HttpResponseData {
        int err_status = 400;
        Json err_body;
        if (!adapter_.on_reopen(conv_id, err_status, err_body)) {
            return make_problem(err_status, err_body, "internal");
        }
        Json out = Json::object();
        out["ok"] = true;
        return make_json(200, out);
    });
}

} // namespace wh
#endif // !_WIN32
