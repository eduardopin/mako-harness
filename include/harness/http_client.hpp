#pragma once
// Pure POSIX TCP HTTP/1.1 client with chunked & Content-Length SSE streaming.
// Zero external dependencies (no libcurl), zero TTY/UI dependencies.

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <poll.h>
#endif

namespace wh {

struct HttpResponse {
    int         status_code     = 0;
    std::string body;
    std::string error;
    int         retry_after_sec = -1; // Parsed Retry-After delta-seconds (-1 if absent)
};

namespace detail {

int64_t steady_now_ms();
bool is_loopback_host_http(const std::string& host);

// The failover decorator owns the retry budget for both SSE transports.
// Keep the original absolute deadline even across nested providers.
class SingleAttemptScope {
    inline static thread_local const SingleAttemptScope* current_ = nullptr;
    const SingleAttemptScope* previous_ = current_;
    int64_t deadline_ms_;
public:
    explicit SingleAttemptScope(std::chrono::steady_clock::time_point deadline)
        : deadline_ms_(limit(std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline.time_since_epoch()).count())) { current_ = this; }
    ~SingleAttemptScope() { current_ = previous_; }
    SingleAttemptScope(const SingleAttemptScope&) = delete;
    SingleAttemptScope& operator=(const SingleAttemptScope&) = delete;
    static bool active() { return current_ != nullptr; }
    static int64_t limit(int64_t deadline_ms) {
        return active() && current_->deadline_ms_ < deadline_ms ? current_->deadline_ms_ : deadline_ms;
    }
};

struct ParsedHttpHeaders {
    int    status_code           = 0;
    bool   chunked               = false;
    bool   has_content_length    = false;
    size_t content_length        = 0;
    int    retry_after_sec       = -1;
    bool   connection_close      = false;
    bool   connection_keep_alive = false;
    int    http_major            = 1;
    int    http_minor            = 1;

    bool should_keep_alive() const {
        if (connection_close) return false;
        if (http_major > 1 || (http_major == 1 && http_minor >= 1)) return true;
        return connection_keep_alive;
    }
};

bool parse_http_response_headers(const std::string& raw_hdrs, ParsedHttpHeaders& out);

class ChunkedDecoder {
    enum class State { SizeLine, Data, DataCrLf, Trailers, Done, Error };
    State       state_     = State::SizeLine;
    std::string buf_;
    size_t      chunk_rem_ = 0;

public:
    bool done()  const { return state_ == State::Done; }
    bool error() const { return state_ == State::Error; }
    bool has_trailing_bytes() const { return !buf_.empty(); }

    bool feed(const char* data, size_t len, const std::function<bool(const char*, size_t)>& on_bytes);
};

} // namespace detail

// Extracts a human-readable error message from HTTP status + JSON error payloads
// (OpenAI/OpenRouter/DeepInfra, Anthropic, Google Gemini) or raw body snippet (up to 512 bytes).
std::string extract_http_error_message(int status_code, const std::string& raw_body);

// True for transient retryable HTTP status codes: 429 and 5xx (500-599).
bool is_retryable_http_status(int status_code);

// Parses delta-seconds or IMF-fixdate HTTP-date from Retry-After header (clamped to [0, 60]; -1 if absent/invalid).
int parse_retry_after_seconds(const std::string& header_value);

// Computes backoff delay in milliseconds for 0-based attempt_index, honoring Retry-After and MAKO_RETRY_BASE_MS.
int compute_retry_backoff_ms(int attempt_index, int retry_after_sec = -1);

// Cooperative sleep for retry backoff (interruptible via StreamCancelScope).
void sleep_retry_backoff_ms(int delay_ms);

HttpResponse http_get(const std::string& url,
                      int timeout_ms = 3000,
                      const std::string& bearer_key = "");

HttpResponse http_post_json(const std::string& url,
                            const std::string& json_body,
                            int timeout_ms = 60000,
                            const std::string& bearer_key = "");

HttpResponse http_post_json_headers(
    const std::string& url,
    const std::string& json_body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    int timeout_ms = 60000);

// Streams SSE over HTTP POST. timeout_ms is an inactivity/stall timeout (reset whenever bytes arrive),
// bounded by a generous total-stream safety ceiling (at least 30 minutes).
bool http_post_sse(const std::string& url,
                   const std::string& json_body,
                   const std::function<bool(const std::string& data_line)>& on_data,
                   std::string& err_out,
                   int timeout_ms = 120000,
                   const std::string& bearer_key = "");

bool http_post_sse_headers(
    const std::string& url,
    const std::string& json_body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::function<bool(const std::string& event_name, const std::string& data_line)>& on_event,
    std::string& err_out,
    int timeout_ms = 120000);

} // namespace wh
