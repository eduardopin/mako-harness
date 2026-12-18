#pragma once
// MAKO Harness v4 — Phase 4 (Decision 2A): On-Demand Separate Worker `mako-watchdog`
//
// Security & architectural invariants:
//   1. Separate OS process communicating over private AF_UNIX 0600 socket with:
//        - O_NOFOLLOW + fchmod(0700) private directory check
//        - flock exclusive lockfile (0600, O_NOFOLLOW)
//        - SO_PEERCRED UID verification on every accepted peer
//   2. epoll_wait idle timeout (default 600 s = 10 min, configurable via
//      --idle-unload-ms) unloads model & exits cleanly so MAKO base RSS stays ~6 MiB.
//   3. Pluggable CpuSlmBackend interface (libwarpgrid_cpu seam):
//        score_1token_logits(frozen_prefix_hash, framed_delta_summary, features)
//        -> { p_ok, p_warn, p_stop, cause_code, micro_suggestion (<= 8 words) }.
//   4. Decision 2A Hysteresis: AdvisoryRequestPause (STOP) emitted ONLY when
//      p_stop >= 8/9 (0.8889) OR 2 consecutive WARNs in the same session.
//   5. ABSOLUTE ANTI-PROMPT-INJECTION INVARIANT:
//        - WatchdogVerdict enum contains ONLY AdvisoryOk, AdvisoryWarn,
//          AdvisoryRequestPause (structurally impossible to approve a tool,
//          edit a file, or kill a process).
//        - Untrusted agent/tool output is sanitized and wrapped inside
//          <untrusted_agent_trace>...</untrusted_agent_trace> before scoring.
//        - Verdict metadata ALWAYS carries advisory_only = true,
//          can_approve = false, can_kill = false.

#include "harness/json.hpp"
#include "watchdog/tabular_baseline.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

namespace wh::watchdog {

inline constexpr int      kWatchdogProtocolVersion    = 1;
inline constexpr uint64_t kDefaultIdleUnloadMs        = 600000; // 600 s (10 minutes)
inline constexpr double   kHighConfidenceStopMinProb  = 8.0 / 9.0; // 0.888888...
inline constexpr size_t   kMaxMicroSuggestionWords    = 8;
inline constexpr size_t   kMaxWatchdogFrameBytes      = 256 * 1024; // 256 KiB

// ---------------------------------------------------------------------------
// Advisory-Only Verdict Enum (Structurally Cannot Approve, Edit, or Kill)
// ---------------------------------------------------------------------------

enum class WatchdogVerdict : uint8_t {
    AdvisoryOk           = 0,
    AdvisoryWarn         = 1,
    AdvisoryRequestPause = 2,
};

const char* verdict_name(WatchdogVerdict v) noexcept;
bool        parse_verdict_name(std::string_view s, WatchdogVerdict& out) noexcept;

// ---------------------------------------------------------------------------
// Untrusted Data Framing & Anti-Prompt-Injection Sanitization
// ---------------------------------------------------------------------------

// Strips control characters, ANSI escapes, delimiter breakout tags, and
// prompt-injection override directives, then wraps the payload inside
// <untrusted_agent_trace>...</untrusted_agent_trace>.
std::string sanitize_and_frame_untrusted(std::string_view raw_trace,
                                         bool*            out_injection_sanitized = nullptr);

// Truncates micro-suggestion to at most max_words (default 8) clean words.
std::string truncate_micro_suggestion(std::string_view raw,
                                      size_t           max_words = kMaxMicroSuggestionWords);

// ---------------------------------------------------------------------------
// Pluggable CpuSlmBackend Interface (libwarpgrid_cpu Seam)
// ---------------------------------------------------------------------------

struct LogitScore {
    double      p_ok       = 1.0;
    double      p_warn     = 0.0;
    double      p_stop     = 0.0;
    std::string cause_code;
    std::string micro_suggestion; // Optional; truncated to <= 8 words when WARN/STOP
};

struct WatchdogScoreRequest {
    std::string  session_id;
    uint64_t     frozen_prefix_hash = 0;
    std::string  delta_summary; // Untrusted agent/tool output
    FeatureArray features{};
    bool         has_features = false;
};

struct WatchdogVerdictResult {
    WatchdogVerdict verdict              = WatchdogVerdict::AdvisoryOk;
    double          p_ok                 = 1.0;
    double          p_warn               = 0.0;
    double          p_stop               = 0.0;
    std::string     cause_code;
    std::string     micro_suggestion;    // Empty on AdvisoryOk; <= 8 words on Warn/Pause
    uint32_t        consecutive_warns    = 0;
    bool            hysteresis_triggered = false;
    bool            injection_sanitized  = false;
    bool            advisory_only        = true;  // ALWAYS true
    bool            can_approve          = false; // ALWAYS false
    bool            can_kill             = false; // ALWAYS false
    double          latency_ms           = 0.0;

    wh::Json to_json() const;
    static bool from_json(const wh::Json& j, WatchdogVerdictResult& out);
};

class CpuSlmBackend {
public:
    virtual ~CpuSlmBackend() = default;

    virtual const char* backend_name() const noexcept = 0;
    virtual bool        is_loaded() const noexcept = 0;
    virtual bool        load(const std::string& model_path, std::string* err = nullptr) = 0;
    virtual void        unload() noexcept = 0;

    // 1-token logit scoring seam for libwarpgrid_cpu or tabular CPU backends.
    // framed_delta_summary is ALREADY sanitized and delimited with <untrusted_agent_trace>.
    virtual LogitScore score_1token_logits(uint64_t            frozen_prefix_hash,
                                           std::string_view    framed_delta_summary,
                                           const FeatureArray* features = nullptr) = 0;
};

// Zero-dependency CPU-only default backend (0 VRAM, < 1 MiB RAM).
// Optionally uses a fitted LogisticRegressionModel or GbdtStumpEnsemble,
// or falls back to calibrated deterministic 32-feature risk logit mapping.
class TabularCpuBackend final : public CpuSlmBackend {
public:
    TabularCpuBackend() = default;

    void set_logreg_model(LogisticRegressionModel model);
    void set_gbdt_model(GbdtStumpEnsemble model);

    const char* backend_name() const noexcept override { return "tabular_cpu_baseline"; }
    bool        is_loaded() const noexcept override { return loaded_; }
    bool        load(const std::string& model_path, std::string* err = nullptr) override;
    void        unload() noexcept override;

    LogitScore score_1token_logits(uint64_t            frozen_prefix_hash,
                                   std::string_view    framed_delta_summary,
                                   const FeatureArray* features = nullptr) override;

private:
    bool                    loaded_     = false;
    std::string             model_path_;
    bool                    has_logreg_ = false;
    bool                    has_gbdt_   = false;
    LogisticRegressionModel logreg_;
    GbdtStumpEnsemble       gbdt_;
};

// ---------------------------------------------------------------------------
// Watchdog Policy Engine (Decision 2A Hysteresis + Anti-Injection Framing)
// ---------------------------------------------------------------------------

class WatchdogPolicyEngine {
public:
    explicit WatchdogPolicyEngine(std::unique_ptr<CpuSlmBackend> backend = nullptr);

    WatchdogVerdictResult evaluate(const WatchdogScoreRequest& req);
    void                  reset_session(const std::string& session_id);
    void                  reset_all_sessions();
    uint32_t              consecutive_warns(const std::string& session_id) const noexcept;

    CpuSlmBackend&       backend() noexcept { return *backend_; }
    const CpuSlmBackend& backend() const noexcept { return *backend_; }

private:
    std::unique_ptr<CpuSlmBackend>            backend_;
    std::unordered_map<std::string, uint32_t> session_warn_streaks_;
};

// ---------------------------------------------------------------------------
// Private Socket Helpers (Same Security Rigor as mako-daemon)
// ---------------------------------------------------------------------------

std::string default_watchdog_socket_path();

bool ensure_private_watchdog_dir(const std::string& raw_dir, std::string& err);

inline bool verify_watchdog_peer_uid(uid_t peer_uid, uid_t expected_uid) noexcept {
    return peer_uid == expected_uid;
}

// ---------------------------------------------------------------------------
// WatchdogWorker (AF_UNIX 0600 + SO_PEERCRED + epoll_wait Idle Auto-Unload)
// ---------------------------------------------------------------------------

struct WatchdogConfig {
    std::string socket_path;
    std::string model_path;
    uint64_t    idle_unload_ms = kDefaultIdleUnloadMs; // default 600 s (10 min)
    bool        exit_on_idle   = true;
    bool        handle_signals = true;
};

class WatchdogWorker {
public:
    explicit WatchdogWorker(WatchdogConfig                 cfg     = {},
                            std::unique_ptr<CpuSlmBackend> backend = nullptr);
    ~WatchdogWorker();

    WatchdogWorker(const WatchdogWorker&) = delete;
    WatchdogWorker& operator=(const WatchdogWorker&) = delete;

    bool start(std::string* out_err = nullptr);
    int  run();
    void request_stop();
    void stop();

    const std::string& socket_path() const noexcept { return sock_path_; }
    bool               is_started() const noexcept { return started_; }
    bool               idle_unloaded() const noexcept { return idle_unloaded_; }
    uint64_t           requests_served() const noexcept { return requests_served_; }

    WatchdogPolicyEngine&       policy() noexcept { return policy_; }
    const WatchdogPolicyEngine& policy() const noexcept { return policy_; }

private:
    struct ClientConn {
        int         fd       = -1;
        pid_t       peer_pid = -1;
        uid_t       peer_uid = static_cast<uid_t>(-1);
        std::string in_buf;
        std::string out_buf;
        size_t      out_off           = 0;
        bool        close_after_flush = false;
    };

    bool acquire_socket_lock(const std::string& path, std::string* out_err);
    bool cleanup_stale_socket(const std::string& path, std::string* out_err);
    bool epoll_add(int fd, uint32_t events);
    bool epoll_mod(int fd, uint32_t events);
    void epoll_del(int fd);

    void accept_clients();
    void handle_wakeup();
    void handle_signals();
    void handle_client_event(int fd, uint32_t events);
    bool queue_client_line(ClientConn& c, const std::string& json_line);
    bool flush_client_out(ClientConn& c);
    void disconnect_client(int fd);
    void dispatch_request(ClientConn& c, const std::string& line);

    WatchdogConfig                       cfg_{};
    WatchdogPolicyEngine                 policy_;
    std::string                          sock_path_;
    std::string                          lock_path_;
    int                                  lock_fd_       = -1;
    bool                                 lock_held_     = false;
    int                                  epoll_fd_      = -1;
    int                                  listen_fd_     = -1;
    int                                  wakeup_fd_     = -1;
    int                                  signal_fd_     = -1;
    bool                                 socket_bound_  = false;
    bool                                 started_       = false;
    bool                                 idle_unloaded_ = false;
    bool                                 sigmask_saved_ = false;
    sigset_t                             old_sigmask_{};
    std::atomic<bool>                    stop_requested_{false};
    int64_t                              last_activity_mono_ms_ = 0;
    uint64_t                             requests_served_       = 0;
    std::unordered_map<int, ClientConn>  clients_;
};

// ---------------------------------------------------------------------------
// WatchdogClient (AF_UNIX NDJSON Client with SO_PEERCRED Verification)
// ---------------------------------------------------------------------------

class WatchdogClient {
public:
    WatchdogClient() = default;
    ~WatchdogClient();

    WatchdogClient(const WatchdogClient&) = delete;
    WatchdogClient& operator=(const WatchdogClient&) = delete;

    bool connect(const std::string& socket_path, int timeout_ms = 2000, std::string* err = nullptr);
    void close() noexcept;
    bool is_connected() const noexcept { return fd_ >= 0; }

    bool ping(wh::Json* out_reply = nullptr, int timeout_ms = 2000, std::string* err = nullptr);
    bool score(const WatchdogScoreRequest& req,
               WatchdogVerdictResult&      out_result,
               int                         timeout_ms = 2000,
               std::string*                err        = nullptr);
    bool reset_session(const std::string& session_id, int timeout_ms = 2000, std::string* err = nullptr);
    bool shutdown(int timeout_ms = 2000, std::string* err = nullptr);

private:
    bool send_and_recv(const wh::Json& req, wh::Json& out_resp, int timeout_ms, std::string* err);

    int         fd_ = -1;
    std::string read_buf_;
};

} // namespace wh::watchdog
