#pragma once
// MAKO Harness v4 — Native WarpGrid v1 Telemetry, Control & Advisor Client.
// Strictly implements Blueprint §4.2 security & reliability contract (schema_version: 1):
//  1. Read-Only Telemetry (WarpGridTelemetryClient):
//     - GET /status JSON snapshot
//     - GET /v1/telemetry/stream SSE consumer with Last-Event-ID reconnect
//     - Bounded circular drop-buffer (default 64): oldest events drop on slow consumer,
//       NEVER blocking or applying backpressure to WarpGrid inference.
//  2. Authenticated Control Client (WarpGridControlClient):
//     - Private AF_UNIX socket (warpgrid-ctrl.sock) verifying 0600 perms & same UID
//       OR HTTP with mandatory non-empty Authorization: Bearer <token>
//     - Explicitly REFUSES unauthenticated HTTP control calls (CSRF / DNS-rebinding defense)
//     - Commands: slot_pin_prefix, slot_evict, submit_model_reload, submit_quant_switch, query_job
//  3. Decision Engine (WarpGridAdvisor):
//     - Evaluates WarpGridSnapshot in < 0.1 ms (0 tokens) with graceful offline noop fallback.
//
// Zero external dependencies (pure POSIX sockets + wh::Json).

#include "harness/json.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace wh::warpgrid {

static constexpr int    kWarpGridSchemaVersion = 1;
static constexpr size_t kDefaultDropBufferCap  = 64;

// ---------------------------------------------------------------------------
// WarpGrid v1 Telemetry Snapshot
// ---------------------------------------------------------------------------

struct WarpGridSnapshot {
    int         schema_version        = kWarpGridSchemaVersion;
    std::string event_id;

    uint64_t    kv_blocks_used        = 0;
    uint64_t    kv_blocks_total       = 0;
    float       kv_utilization_pct    = -1.0f; // exact server kv_cache.utilization_pct when reported

    // SPEC-23 HiCache runtime_profile metadata
    std::string kv_format;                     // e.g. "FP8_E4M3" | "BF16"
    float       kv_compression_ratio  = 0.0f;
    uint32_t    kv_bytes_per_token    = 0;
    uint32_t    kv_total_mib          = 0;
    uint32_t    prefix_snapshots      = 0;
    bool        ssd_cache_enabled     = false;
    uint32_t    ssd_cache_dirs        = 0;
    bool        low_mem               = false;
    bool        unified_memory        = false;

    float       prefix_cache_hit_rate = 0.0f; // canonical [0.0, 1.0]
    float       vram_tier_hit_rate    = 0.0f; // canonical [0.0, 1.0]
    bool        has_vram_tier_hit_rate = true; // false when server /status omits vram_tier_hit_rate
    float       ram_tier_hit_rate     = 0.0f; // canonical [0.0, 1.0]
    uint64_t    nvme_reads            = 0;

    float       ttft_ms_p50           = 0.0f;
    float       ttft_ms_p95           = 0.0f;
    float       decode_tps            = 0.0f;
    float       avg_decode_tps        = 0.0f; // session-wide average decode tok/s
    float       live_decode_tps       = 0.0f; // strictly > 0 only while actively decoding now
    float       prefill_tps           = 0.0f; // uncached prefill tok/s (server or derived from last req)
    float       spec_accept_rate      = 0.0f; // canonical [0.0, 1.0]
    uint64_t    loop_stop_events      = 0;

    // Token counters (Prefill / Decode / Prefix Cache)
    uint64_t    prompt_tokens_total    = 0; // total prefill (prompt) tokens processed
    uint64_t    generated_tokens_total = 0; // total decode (completion) tokens generated
    uint64_t    cached_tokens_total    = 0; // total prompt tokens served from prefix cache
    uint64_t    last_prompt_tokens     = 0; // last completed request prompt_tokens
    uint64_t    last_completion_tokens = 0; // last completed request completion_tokens
    uint64_t    last_cached_tokens     = 0; // last completed request cached_tokens
    float       last_ttft_ms           = 0.0f;

    // Requests & slot capacity
    uint64_t    requests_active       = 0;
    uint64_t    requests_pending      = 0;
    uint64_t    requests_total        = 0;
    uint64_t    requests_error        = 0;
    uint64_t    requests_cancelled    = 0;
    uint32_t    max_slots             = 0;
    uint64_t    max_seq_len           = 0;

    bool        slot_active           = false;
    uint64_t    slot_pos              = 0;
    uint64_t    slot_generated        = 0;
    std::string slot_parse_mode;             // "thinking" | "content" | "tool_json" | ...
    uint64_t    slot_tool_buf_bytes   = 0;   // tool-call JSON buffered so far (not streamed to the client)
    uint64_t    slot_cached_tokens    = 0;   // prompt tokens served from the prefix cache

    float       gpu_temp_c            = 0.0f;
    uint64_t    vram_used_mib         = 0;
    uint64_t    vram_total_mib        = 0;
    bool        has_separate_vram_used = false;
    uint64_t    host_mem_avail_mib    = 0;
    uint64_t    host_mem_total_mib    = 0;

    std::string model_name;
    std::string backend;
    std::string gpu_name;
    double      uptime_s              = 0.0;

    std::string tc_dtype;
    std::string moe_tc_dtype;

    bool        online                = false;

    uint64_t total_tokens() const noexcept {
        return prompt_tokens_total + generated_tokens_total;
    }

    uint64_t host_mem_used_mib() const noexcept {
        return (host_mem_total_mib > host_mem_avail_mib)
                   ? (host_mem_total_mib - host_mem_avail_mib)
                   : 0;
    }

    float kv_usage_pct() const noexcept {
        if (kv_utilization_pct >= 0.0f) return kv_utilization_pct;
        if (kv_blocks_total == 0) return 0.0f;
        return (100.0f * static_cast<float>(kv_blocks_used)) /
               static_cast<float>(kv_blocks_total);
    }

    uint64_t hicache_token_capacity() const noexcept {
        return kv_blocks_total * 64ULL;
    }

    uint64_t hicache_slot_token_budget() const noexcept {
        const uint64_t slots = (max_slots > 0) ? static_cast<uint64_t>(max_slots) : 1ULL;
        return (kv_blocks_total / slots) * 64ULL;
    }

    std::string hicache_tier_label() const {
        if (ssd_cache_enabled || nvme_reads > 0) return "T3-NVMe";
        if (unified_memory) return "T1-UMA";
        if (low_mem && (hicache_token_capacity() > max_seq_len || kv_total_mib >= 256u)) return "T2-RAM";
        return "T1-VRAM";
    }
};

// Strictly parses a WarpGrid v1 JSON payload into WarpGridSnapshot (enforces schema_version == 1).
bool parse_warpgrid_snapshot(const wh::Json& j, WarpGridSnapshot& out, std::string* err = nullptr);
bool parse_warpgrid_snapshot_json(const std::string& json_text, WarpGridSnapshot& out,
                                  std::string* err = nullptr);

// ---------------------------------------------------------------------------
// Incremental SSE Parser (WHATWG EventSource compliant)
// ---------------------------------------------------------------------------

struct SseEvent {
    std::string id;
    std::string event;
    std::string data;
    int         retry_ms = -1;
};

class SseTelemetryParser {
public:
    using EventHandler = std::function<void(SseEvent&&)>;

    void feed(std::string_view chunk, const EventHandler& on_event);
    void flush(const EventHandler& on_event);
    void reset();

    const std::string& last_event_id() const noexcept { return last_event_id_; }
    void set_last_event_id(std::string id) { last_event_id_ = std::move(id); }

private:
    void process_line(std::string_view line, const EventHandler& on_event);
    void dispatch_event(const EventHandler& on_event);

    std::string line_buf_;
    std::string cur_event_;
    std::string cur_data_;
    std::string cur_id_;
    bool        has_id_        = false;
    bool        has_data_      = false;
    int         cur_retry_ms_  = -1;
    std::string last_event_id_;
};

// ---------------------------------------------------------------------------
// Non-Blocking Bounded Circular Drop-Buffer (Default 64 events)
// ---------------------------------------------------------------------------
// Never blocks producers. If consumer is slow, oldest events drop silently while
// tracking exact dropped_count() so WarpGrid inference never experiences backpressure.

class TelemetryDropBuffer {
public:
    explicit TelemetryDropBuffer(size_t capacity = kDefaultDropBufferCap);

    // Non-blocking push. Returns true if an older event was dropped to make room.
    bool push(WarpGridSnapshot snap);

    // Pop oldest unread snapshot. Returns false if empty.
    bool try_pop(WarpGridSnapshot& out);

    // Copy the most recently pushed snapshot (even if already popped).
    bool latest(WarpGridSnapshot& out) const;

    size_t   size() const;
    size_t   capacity() const;
    uint64_t dropped_count() const;
    uint64_t total_pushed() const;
    void     clear();
    void     reset_capacity(size_t new_capacity);

private:
    mutable std::mutex            mu_;
    size_t                        capacity_     = kDefaultDropBufferCap;
    std::vector<WarpGridSnapshot> ring_;
    size_t                        head_         = 0; // oldest unread index
    size_t                        count_        = 0;
    uint64_t                      dropped_      = 0;
    uint64_t                      total_pushed_ = 0;
    WarpGridSnapshot              latest_{};
    bool                          has_latest_   = false;
};

// ---------------------------------------------------------------------------
// Read-Only WarpGrid Telemetry Client (GET /status + GET /v1/telemetry/stream)
// ---------------------------------------------------------------------------

struct TelemetryStreamOptions {
    size_t      buffer_capacity    = kDefaultDropBufferCap;
    int         connect_timeout_ms = 1500;
    int         read_poll_ms       = 25;
    int         reconnect_delay_ms = 250;
    std::string initial_last_event_id;
    std::string bearer_token; // optional read-only auth header if server requires it
};

class WarpGridTelemetryClient {
public:
    explicit WarpGridTelemetryClient(size_t buffer_capacity = kDefaultDropBufferCap);
    ~WarpGridTelemetryClient();

    WarpGridTelemetryClient(const WarpGridTelemetryClient&)            = delete;
    WarpGridTelemetryClient& operator=(const WarpGridTelemetryClient&) = delete;
    WarpGridTelemetryClient(WarpGridTelemetryClient&&)                 = delete;
    WarpGridTelemetryClient& operator=(WarpGridTelemetryClient&&)      = delete;

    // One-shot read-only GET /status snapshot.
    // On offline/error: sets out_snap.online = false, populates err, returns false.
    bool fetch_status(const std::string& base_url,
                      WarpGridSnapshot& out_snap,
                      std::string& err,
                      int timeout_ms = 2000,
                      const std::string& bearer_token = "") const;

    // Start non-blocking background SSE consumer for GET /v1/telemetry/stream.
    // Automatically reconnects with Last-Event-ID and pushes into bounded drop-buffer.
    bool start_stream(const std::string& base_url,
                      TelemetryStreamOptions opts = {});

    void stop_stream();

    bool is_running() const noexcept { return running_.load(); }
    bool is_online() const noexcept  { return online_.load(); }

    // Non-blocking consumer access to bounded circular drop-buffer.
    bool             poll_snapshot(WarpGridSnapshot& out) { return buffer_.try_pop(out); }
    WarpGridSnapshot latest_snapshot() const;
    size_t           buffered_count() const { return buffer_.size(); }
    size_t           buffer_capacity() const { return buffer_.capacity(); }
    uint64_t         dropped_events() const { return buffer_.dropped_count(); }
    uint64_t         total_events_received() const { return buffer_.total_pushed(); }
    uint64_t         reconnect_count() const noexcept { return reconnects_.load(); }
    std::string      last_event_id() const;
    std::string      last_error() const;

private:
    void stream_loop(std::string base_url, TelemetryStreamOptions opts);
    bool consume_sse_connection(const std::string& base_url,
                                const TelemetryStreamOptions& opts,
                                std::string& io_last_event_id,
                                std::string& out_err);

    TelemetryDropBuffer  buffer_;
    std::atomic<bool>    running_{false};
    std::atomic<bool>    stop_requested_{false};
    std::atomic<bool>    online_{false};
    std::atomic<uint64_t> reconnects_{0};
    std::atomic<intptr_t> active_fd_{-1};

    mutable std::mutex   state_mu_;
    std::string          last_event_id_;
    std::string          last_error_;
    std::thread          worker_;
};

// ---------------------------------------------------------------------------
// Authenticated WarpGrid Control Client (AF_UNIX 0600 or HTTP + Bearer Token)
// ---------------------------------------------------------------------------

struct ControlResult {
    bool        ok                     = false;
    int         http_status            = 0;
    bool        rejected_unauthenticated = false;
    std::string error;
    wh::Json    raw;
};

struct JobSubmission {
    bool        ok                       = false;
    int         http_status              = 0;
    bool        rejected_unauthenticated = false;
    std::string job_id;
    std::string owner_id;
    std::string state;
    std::string error;
    wh::Json    raw;
};

struct JobStatus {
    bool        ok                       = false;
    int         http_status              = 0;
    bool        rejected_unauthenticated = false;
    std::string job_id;
    std::string owner_id;
    std::string state;   // e.g. "queued", "running", "completed", "failed"
    std::string detail;
    std::string error;
    wh::Json    raw;
};

class WarpGridControlClient {
public:
    enum class Transport : uint8_t {
        UnixSocket = 0,
        HttpBearer = 1,
    };

    static WarpGridControlClient via_unix_socket(std::string sock_path,
                                                 int timeout_ms = 5000);

    static WarpGridControlClient via_http(std::string base_url,
                                          std::string bearer_token,
                                          int timeout_ms = 5000);

    Transport          transport() const noexcept { return transport_; }
    const std::string& endpoint() const noexcept  { return endpoint_; }

    // Security check: verifies AF_UNIX socket is S_ISSOCK, owned by current euid,
    // and has permissions 0600 or stricter (no group/other bits set).
    static bool verify_unix_socket_security(const std::string& sock_path, std::string& err);

    // Control plane commands (v1)
    ControlResult slot_pin_prefix(const std::string& slot_id,
                                  const std::string& prefix_hash) const;

    ControlResult slot_evict(const std::string& slot_id) const;

    JobSubmission submit_model_reload(const std::string& model_path,
                                      const std::string& owner_id) const;

    JobSubmission submit_quant_switch(const std::string& quant,
                                      const std::string& owner_id) const;

    JobStatus query_job(const std::string& job_id) const;

private:
    WarpGridControlClient(Transport t, std::string ep, std::string token, int timeout_ms);

    ControlResult send_control_request(const std::string& method,
                                       const std::string& path,
                                       const wh::Json* body_json) const;

    Transport   transport_    = Transport::UnixSocket;
    std::string endpoint_;
    std::string bearer_token_;
    int         timeout_ms_   = 5000;
};

// ---------------------------------------------------------------------------
// Zero-Token, Sub-0.1ms WarpGrid Decision Engine (WarpGridAdvisor)
// ---------------------------------------------------------------------------

struct WarpGridAdvisorConfig {
    float kv_high_water_pct            = 85.0f;
    float prefix_hit_drop_pts          = 20.0f;
    float vram_tier_hit_min            = 0.70f;
    int   default_max_concurrent_local = 4;
};

struct AdvisorActions {
    bool        online                     = false;
    bool        trigger_microcompact_n0    = false;
    bool        throttle_local_concurrency = false;
    int         max_concurrent_local       = 0;     // 1 when throttled; 0 when offline/noop
    bool        immediate_l4_loop_pause    = false;
    uint64_t    loop_stop_delta            = 0;
    float       kv_usage_pct               = 0.0f;
    float       prefix_hit_drop_pts        = 0.0f;
    std::string reason;

    bool is_noop() const noexcept {
        return !trigger_microcompact_n0 &&
               !throttle_local_concurrency &&
               !immediate_l4_loop_pause;
    }
};

class WarpGridAdvisor {
public:
    explicit WarpGridAdvisor(WarpGridAdvisorConfig cfg = {}) : cfg_(cfg) {}

    AdvisorActions evaluate(const WarpGridSnapshot& snap);
    void           reset() noexcept;

    const WarpGridAdvisorConfig& config() const noexcept { return cfg_; }

private:
    WarpGridAdvisorConfig cfg_{};
    bool                  has_prev_              = false;
    float                 prev_prefix_hit_pct_   = 0.0f;
    uint64_t              prev_loop_stop_events_ = 0;
};

} // namespace wh::warpgrid

namespace wh {
using warpgrid::WarpGridSnapshot;
using warpgrid::SseEvent;
using warpgrid::SseTelemetryParser;
using warpgrid::TelemetryDropBuffer;
using warpgrid::TelemetryStreamOptions;
using warpgrid::WarpGridTelemetryClient;
using warpgrid::ControlResult;
using warpgrid::JobSubmission;
using warpgrid::JobStatus;
using warpgrid::WarpGridControlClient;
using warpgrid::WarpGridAdvisorConfig;
using warpgrid::AdvisorActions;
using warpgrid::WarpGridAdvisor;
} // namespace wh
