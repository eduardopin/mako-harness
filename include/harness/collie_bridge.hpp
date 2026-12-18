#pragma once
// Native Collie durable-wire v1 Remote Server (HTTP/1.1 over private AF_UNIX or loopback AF_INET).
// Pure C++20 + POSIX sockets + poll() + std::thread. Zero external dependencies, zero UI deps.

#include "harness/json.hpp"
#include "harness/types.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wh {

// Callback adapter decoupling CollieDurableServer from SpaceManager / AgentEngine.
struct CollieAdapter {
    std::string host_name = "warp-harness";
    bool        supports_steer = false;

    // Populated by CollieDurableServer on start: true for AF_UNIX (1A), false for HTTP/TLS (1B).
    std::shared_ptr<std::atomic<bool>> transport_is_unix;

    std::function<uint64_t()> get_revision;
    std::function<Json()>     build_snapshot_json;

    // GET /session/v1/pane/:id/events?after=N&epoch=E
    std::function<bool(const std::string& pane_id,
                       uint64_t after,
                       const std::string& req_epoch,
                       const std::string& server_epoch,
                       Json& out,
                       int& err_status,
                       Json& err_body)> get_pane_events;

    // POST /session/v1/pane/:id/send
    std::function<bool(const std::string& pane_id,
                       const std::string& text,
                       bool steer,
                       const std::string& request_id,
                       const std::string& turn_id,
                       const std::string& ask_id,
                       Json& out,
                       int& err_status,
                       Json& err_body)> on_send;

    // POST /session/v1/pane/:id/answer
    std::function<bool(const std::string& pane_id,
                       const std::string& ask_id,
                       uint32_t revision,
                       const Json& answer_obj,
                       Json& out,
                       int& err_status,
                       Json& err_body)> on_answer;

    // POST /session/v1/pane/:id/abort
    std::function<bool(const std::string& pane_id,
                       const std::string& turn_id,
                       const std::string& ask_id,
                       int& err_status,
                       Json& err_body)> on_abort;

    // POST /session/v1/pane/:id/action
    std::function<bool(const std::string& pane_id,
                       const std::string& action_id,
                       const std::string& turn_id,
                       Json& out,
                       int& err_status,
                       Json& err_body)> on_action;

    // POST /session/v1/rename
    std::function<bool(const std::string& kind, // "workspace" | "tab"
                       const std::string& target_id,
                       const std::string& new_title,
                       int& err_status,
                       Json& err_body)> on_rename;

    // POST /session/v1/close
    std::function<bool(const std::string& kind, // "pane" | "tab" | "workspace"
                       const std::string& target_id,
                       int& err_status,
                       Json& err_body)> on_close;

    // POST /session/v1/starter/:id
    std::function<bool(const std::string& starter_id,
                       Json& out,
                       int& err_status,
                       Json& err_body)> on_starter;

    // GET /session/v1/conversations?after=C&limit=N (WIRE.md §7.16)
    std::function<bool(const std::string& after_cursor,
                       uint32_t limit,
                       Json& out,
                       int& err_status,
                       Json& err_body)> list_conversations;

    // GET /session/v1/conversation/:id/items?after=C&limit=N (WIRE.md §7.16)
    std::function<bool(const std::string& conv_id,
                       const std::string& after_cursor,
                       uint32_t limit,
                       Json& out,
                       int& err_status,
                       Json& err_body)> get_conversation_items;

    // POST /session/v1/reopen (WIRE.md §7.16)
    std::function<bool(const std::string& conv_id,
                       int& err_status,
                       Json& err_body)> on_reopen;
};

class CollieDurableServer {
public:
    static constexpr size_t kMaxBodyBytes     = 64u * 1024u; // 64 KiB strict limit
    static constexpr size_t kMaxHeaderBytes   = 16u * 1024u; // 16 KiB header cap
    static constexpr size_t kDedupRingSize    = 1024u;
    static constexpr int64_t kPhoneActiveMs   = 5000;
    static constexpr int    kWorkerThreads    = 4;
    static constexpr int    kClientTimeoutMs  = 5000;

    CollieDurableServer() = default;
    ~CollieDurableServer() { stop(); }

    CollieDurableServer(const CollieDurableServer&) = delete;
    CollieDurableServer& operator=(const CollieDurableServer&) = delete;

    // Start private Unix domain socket server with Collie's strict privacy path walk:
    // parent dir chmod 0700, stale socket removed, socket chmod 0600 before listen().
    bool start_unix(const std::string& socket_path, CollieAdapter adapter, std::string& err);

    // Start loopback TCP HTTP server with mandatory constant-time Bearer token auth.
    bool start_http(const std::string& host,
                    int port,
                    const std::string& bearer_token,
                    CollieAdapter adapter,
                    std::string& err);

    void set_ready(bool r) {
        ready_.store(r, std::memory_order_release);
    }

    bool ready() const {
        return ready_.load(std::memory_order_acquire);
    }

    void stop();

    bool running() const {
        return running_.load(std::memory_order_acquire);
    }

    bool is_phone_active() const;

    const std::string& epoch() const { return epoch_; }
    const std::string& socket_path() const { return socket_path_; }
    int bound_port() const { return bound_port_; }

private:
    struct HttpRequest {
        std::string method;
        std::string target;
        std::string path;
        std::string query;
        std::map<std::string, std::string> headers; // lowercase keys
        std::string body;
    };

    struct HttpResponseData {
        int         status = 200;
        std::string body;
        bool        has_body = true;
        std::vector<std::pair<std::string, std::string>> extra_headers;
    };

    struct DedupEntry {
        std::string fingerprint;
        bool        in_flight = false;
        std::shared_ptr<std::condition_variable> cv;
        int         status = 200;
        std::string response_json;
    };

    int         listen_fd_      = -1;
    int         wakeup_pipe_[2] = {-1, -1};
    bool        is_unix_        = false;
    bool        require_auth_   = false;
    std::string socket_path_;
    int         bound_port_     = 0;
    std::string bearer_token_;
    std::string epoch_;
    CollieAdapter adapter_;

    std::atomic<bool>    running_{false};
    std::atomic<bool>    stop_requested_{false};
    std::atomic<bool>    ready_{false};
    std::atomic<bool>    has_polled_{false};
    std::atomic<int64_t> last_poll_ms_{0};

    std::thread              accept_thread_;
    std::vector<std::thread> workers_;

    std::mutex              queue_mu_;
    std::condition_variable queue_cv_;
    std::deque<int>         client_queue_;

    std::mutex                                 dedup_mu_;
    std::deque<std::string>                    dedup_order_;
    std::unordered_map<std::string, DedupEntry> dedup_map_;

    static int64_t steady_now_ms();
    static void set_cloexec(int fd);
    static void set_nonblocking(int fd);
    static std::string to_lower(std::string s);
    static std::string trim(const std::string& s);
    static std::string generate_epoch_hex();
    static bool const_time_equals(const std::string& provided, const std::string& expected);
    static bool check_bearer_auth(const std::map<std::string, std::string>& headers,
                                  const std::string& expected_token);
    static int hex_val(char c);
    static bool url_decode(const std::string& in, std::string& out, bool plus_as_space);
    static bool parse_query(const std::string& query, std::map<std::string, std::string>& out);
    static bool parse_u64(const std::string& s, uint64_t& out);
    static bool parse_i64(const std::string& s, int64_t& out);
    static bool is_valid_id(const std::string& id);
    static bool is_valid_history_cursor(const std::string& cursor);
    static bool has_control_chars(const std::string& s);
    static size_t utf8_codepoints(const std::string& s);
    static bool etag_matches(const std::string& if_none_match, const std::string& current_etag);
    static const char* reason_phrase(int status);
    static HttpResponseData make_error(int status, const std::string& code);
    static HttpResponseData make_problem(int status, const Json& err_body, const std::string& fallback_code);
    static HttpResponseData make_incompatible(const std::string& header_val);
    static HttpResponseData make_json(int status, const Json& j);
    static std::string extract_first_string(const Json& obj,
                                            std::initializer_list<const char*> keys);
    static void graceful_close(int fd);
    // Returns 0 on success, 1 on bad-json, 2 on bad-body (not an object).
    static int parse_json_object_body(const std::string& body, Json& out, bool allow_empty);

    bool finish_start(int fd,
                      bool is_unix,
                      const std::string& sock_path,
                      int port,
                      bool require_auth,
                      const std::string& token,
                      CollieAdapter adapter,
                      std::string& err);

    void accept_loop();
    void worker_loop();
    bool wait_fd(int fd, short events, int timeout_ms);
    bool recv_more(int fd, std::string& buf, size_t max_add, int timeout_ms);
    bool send_all(int fd, const std::string& data, int64_t deadline_ms = 0);
    void write_response(int fd, const HttpResponseData& resp, int64_t deadline_ms = 0);
    void handle_connection(int fd);
    int read_chunked_body(int fd, std::string& raw, std::string& out, int64_t deadline_ms);
    HttpResponseData route_request(const HttpRequest& req);
    HttpResponseData handle_hello();
    HttpResponseData handle_snapshot(const HttpRequest& req);
    HttpResponseData handle_pane_events(const std::string& pane_id, const HttpRequest& req);
    HttpResponseData run_idempotent(const std::string& request_id,
                                    const std::string& fingerprint,
                                    const std::function<HttpResponseData()>& fn);
    HttpResponseData handle_pane_send(const std::string& pane_id, const HttpRequest& req);
    HttpResponseData handle_pane_answer(const std::string& pane_id, const HttpRequest& req);
    HttpResponseData handle_pane_abort(const std::string& pane_id, const HttpRequest& req);
    HttpResponseData handle_pane_action(const std::string& pane_id, const HttpRequest& req);
    HttpResponseData handle_rename(const HttpRequest& req);
    HttpResponseData handle_close(const HttpRequest& req);
    HttpResponseData handle_starter(const std::string& starter_id, const HttpRequest& req);
    HttpResponseData handle_conversations(const HttpRequest& req);
    HttpResponseData handle_conversation_items(const std::string& conv_id, const HttpRequest& req);
    HttpResponseData handle_reopen(const HttpRequest& req);
};

} // namespace wh
