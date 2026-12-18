// MAKO Harness v4 — Track F2B Comprehensive E2E Test Suite
// Tests:
//  1. WarpGrid v1 Snapshot Schema & Field Parsing (schema_version == 1 enforcement)
//  2. WarpGrid Read-Only Telemetry (GET /status + offline graceful fallback)
//  3. WarpGrid SSE Streaming (GET /v1/telemetry/stream, Last-Event-ID reconnect,
//     64-event non-blocking circular drop-buffer under 150-event burst)
//  4. WarpGrid Authenticated Control Client (real AF_UNIX 0600 server + slot_pin_prefix,
//     slot_evict, async model_reload/quant_switch job_id/owner_id, query_job;
//     strict rejection of insecure 0666 AF_UNIX socket & unauthenticated HTTP control calls;
//     authenticated HTTP Bearer control call)
//  5. WarpGridAdvisor Decision Engine (KV > 85%, prefix hit drop > 20 pts, nvme_reads > 0,
//     vram_tier_hit_rate < 0.70, loop_stop_events increment, offline noop, < 0.1ms SLA)
//  6. Production Static LibVTermBackend (9/10 vtcap corpus incl. SGR 2 dim PASS,
//     DEC 2026 sync, 120->60->140 reflow, DSR/DA1, sub-rect clip guard,
//     and trailing-blank trimmed scrollback RAM savings)

#include "tui/libvterm_backend.hpp"
#include "tui/screen.hpp"
#include "tui/themes.hpp"
#include "warpgrid/telemetry_client.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const std::string& name, const std::string& detail = "") {
    if (cond) {
        ++g_pass;
        std::cout << "  [PASS] " << name;
        if (!detail.empty()) std::cout << " (" << detail << ")";
        std::cout << "\n";
    } else {
        ++g_fail;
        std::cerr << "  [FAIL] " << name;
        if (!detail.empty()) std::cerr << " — " << detail;
        std::cerr << "\n";
    }
}

bool approx(float a, float b, float eps = 1e-3f) {
    return std::fabs(a - b) <= eps;
}

// Helper to read a full HTTP/1.1 request (headers + Content-Length body) from a socket.
struct IncomingHttpRequest {
    std::string method;
    std::string path;
    std::string raw_headers;
    std::string body;

    std::string header(const std::string& key_lower) const {
        std::istringstream iss(raw_headers);
        std::string line;
        std::getline(iss, line); // skip request line
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string k = line.substr(0, colon);
            for (char& c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (k == key_lower) {
                std::string v = line.substr(colon + 1);
                size_t a = 0;
                while (a < v.size() && v[a] == ' ') ++a;
                return v.substr(a);
            }
        }
        return "";
    }
};

bool read_http_request(int fd, IncomingHttpRequest& req) {
    std::string buf;
    char tmp[2048];
    size_t hdr_end = std::string::npos;
    while (hdr_end == std::string::npos) {
        struct pollfd pfd{fd, POLLIN, 0};
        if (::poll(&pfd, 1, 2000) <= 0) return false;
        ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0) return false;
        buf.append(tmp, static_cast<size_t>(n));
        hdr_end = buf.find("\r\n\r\n");
    }

    req.raw_headers = buf.substr(0, hdr_end);
    const size_t line_end = req.raw_headers.find("\r\n");
    const std::string req_line = req.raw_headers.substr(0, line_end);
    {
        std::istringstream iss(req_line);
        iss >> req.method >> req.path;
    }

    const std::string cl_str = req.header("content-length");
    const size_t content_len = cl_str.empty() ? 0u : static_cast<size_t>(std::strtoull(cl_str.c_str(), nullptr, 10));
    req.body = buf.substr(hdr_end + 4);
    while (req.body.size() < content_len) {
        struct pollfd pfd{fd, POLLIN, 0};
        if (::poll(&pfd, 1, 2000) <= 0) return false;
        ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        req.body.append(tmp, static_cast<size_t>(n));
    }
    if (req.body.size() > content_len) req.body.resize(content_len);
    return true;
}

bool send_raw(int fd, std::string_view data) {
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

std::string make_snapshot_json(const std::string& event_id,
                               uint64_t kv_used,
                               uint64_t kv_total,
                               float prefix_hit,
                               float vram_hit,
                               float ram_hit,
                               uint64_t nvme_reads,
                               uint64_t loop_stops) {
    wh::Json j = wh::Json::object();
    j["schema_version"]        = 1;
    j["event_id"]              = event_id;
    j["kv_blocks_used"]        = kv_used;
    j["kv_blocks_total"]       = kv_total;
    j["prefix_cache_hit_rate"] = static_cast<double>(prefix_hit);
    j["vram_tier_hit_rate"]    = static_cast<double>(vram_hit);
    j["ram_tier_hit_rate"]     = static_cast<double>(ram_hit);
    j["nvme_reads"]            = nvme_reads;
    j["ttft_ms_p50"]           = 42.5;
    j["ttft_ms_p95"]           = 88.25;
    j["decode_tps"]            = 67.8;
    j["spec_accept_rate"]      = 0.74;
    j["loop_stop_events"]      = loop_stops;
    j["gpu_temp_c"]            = 64.5;
    j["vram_used_mib"]         = uint64_t{21480};
    j["tc_dtype"]              = "fp8_e4m3";
    j["moe_tc_dtype"]          = "fp4_e2m1";
    j["online"]                = true;
    return j.dump();
}

// ===========================================================================
// Minimal Loopback HTTP Mock Server (Status + SSE + Authenticated Control)
// ===========================================================================

class MockWarpGridHttpServer {
public:
    MockWarpGridHttpServer() = default;
    ~MockWarpGridHttpServer() { stop(); }

    bool start() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listen_fd_ < 0) return false;
        int opt = 1;
        setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port        = 0; // ephemeral port
        if (::bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        socklen_t len = sizeof(addr);
        if (::getsockname(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), &len) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        port_ = ntohs(addr.sin_port);
        if (::listen(listen_fd_, 16) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }

        stop_.store(false);
        thread_ = std::thread(&MockWarpGridHttpServer::serve_loop, this);
        return true;
    }

    void stop() {
        stop_.store(true);
        if (listen_fd_ >= 0) {
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
        if (thread_.joinable()) thread_.join();
    }

    std::string base_url() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

    int sse_connections() const { return sse_conn_count_.load(); }
    int control_hits() const { return control_hits_.load(); }
    bool burst_writer_completed_fast() const { return burst_write_ms_.load() >= 0 && burst_write_ms_.load() < 500; }
    int64_t burst_write_ms() const { return burst_write_ms_.load(); }

    std::string observed_reconnect_last_event_id() const {
        std::lock_guard<std::mutex> lk(mu_);
        return reconnect_last_event_id_;
    }

    std::string observed_control_auth() const {
        std::lock_guard<std::mutex> lk(mu_);
        return observed_control_auth_;
    }

private:
    void serve_loop() {
        while (!stop_.load()) {
            struct pollfd pfd{listen_fd_, POLLIN, 0};
            if (::poll(&pfd, 1, 50) <= 0) continue;
            int cfd = ::accept(listen_fd_, nullptr, nullptr);
            if (cfd < 0) continue;

            IncomingHttpRequest req;
            if (!read_http_request(cfd, req)) {
                ::close(cfd);
                continue;
            }

            if (req.method == "GET" && req.path == "/status") {
                std::string body = make_snapshot_json("status-1", 640, 1000, 0.91f, 0.88f, 0.12f, 0, 2);
                std::string resp =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json\r\n"
                    "Content-Length: " + std::to_string(body.size()) + "\r\n"
                    "Connection: close\r\n\r\n" + body;
                send_raw(cfd, resp);
                ::close(cfd);
            } else if (req.method == "GET" && req.path == "/v1/telemetry/stream") {
                const int conn_num = sse_conn_count_.fetch_add(1) + 1;
                const std::string last_id = req.header("last-event-id");
                if (conn_num == 2) {
                    std::lock_guard<std::mutex> lk(mu_);
                    reconnect_last_event_id_ = last_id;
                }

                const std::string hdr =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: text/event-stream\r\n"
                    "Cache-Control: no-cache\r\n"
                    "Connection: keep-alive\r\n\r\n";
                send_raw(cfd, hdr);

                if (conn_num == 1) {
                    // Send heartbeat comment + 3 events (split chunk to test parser), then disconnect
                    send_raw(cfd, ": keepalive\n\n");
                    for (int i = 1; i <= 3; ++i) {
                        char id_buf[32];
                        std::snprintf(id_buf, sizeof(id_buf), "evt-%03d", i);
                        std::string payload = make_snapshot_json(id_buf, 100u + static_cast<uint64_t>(i),
                                                                 1000u, 0.90f, 0.92f, 0.08f, 0, 0);
                        std::string ev = "id: " + std::string(id_buf) + "\nevent: telemetry\ndata: " + payload + "\n\n";
                        // Split mid-event to exercise incremental SSE parser
                        const size_t mid = ev.size() / 2;
                        send_raw(cfd, std::string_view(ev).substr(0, mid));
                        send_raw(cfd, std::string_view(ev).substr(mid));
                    }
                    // Close socket to trigger client Last-Event-ID reconnect
                    ::close(cfd);
                } else if (conn_num == 2) {
                    // Blast 150 events rapidly to verify drop-buffer NEVER blocks server writer
                    const auto t0 = std::chrono::steady_clock::now();
                    for (int i = 4; i <= 153; ++i) {
                        char id_buf[32];
                        std::snprintf(id_buf, sizeof(id_buf), "evt-%03d", i);
                        std::string payload = make_snapshot_json(id_buf, 100u + static_cast<uint64_t>(i),
                                                                 1000u, 0.85f, 0.80f, 0.20f,
                                                                 (i >= 150) ? 3u : 0u, 0);
                        std::string ev = "id: " + std::string(id_buf) + "\ndata: " + payload + "\n\n";
                        if (!send_raw(cfd, ev)) break;
                    }
                    const auto t1 = std::chrono::steady_clock::now();
                    burst_write_ms_.store(
                        std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());

                    // Keep stream open briefly until stopped
                    for (int k = 0; k < 40 && !stop_.load(); ++k) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(25));
                    }
                    ::close(cfd);
                } else {
                    ::close(cfd);
                }
            } else if (req.path.rfind("/v1/slots/", 0) == 0 ||
                       req.path.rfind("/v1/models/", 0) == 0 ||
                       req.path.rfind("/v1/jobs/", 0) == 0) {
                control_hits_.fetch_add(1);
                const std::string auth = req.header("authorization");
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    observed_control_auth_ = auth;
                }
                if (auth != "Bearer test-secret-token-v1") {
                    const std::string body = R"({"schema_version":1,"ok":false,"error":"unauthorized"})";
                    std::string resp =
                        "HTTP/1.1 401 Unauthorized\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: " + std::to_string(body.size()) + "\r\n"
                        "Connection: close\r\n\r\n" + body;
                    send_raw(cfd, resp);
                    ::close(cfd);
                    continue;
                }
                const std::string body = R"({"schema_version":1,"ok":true,"slot_id":"slot-http"})";
                std::string resp =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json\r\n"
                    "Content-Length: " + std::to_string(body.size()) + "\r\n"
                    "Connection: close\r\n\r\n" + body;
                send_raw(cfd, resp);
                ::close(cfd);
            } else {
                send_raw(cfd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                ::close(cfd);
            }
        }
    }

    int                  listen_fd_ = -1;
    int                  port_      = 0;
    std::atomic<bool>    stop_{false};
    std::atomic<int>     sse_conn_count_{0};
    std::atomic<int>     control_hits_{0};
    std::atomic<int64_t> burst_write_ms_{-1};
    mutable std::mutex   mu_;
    std::string          reconnect_last_event_id_;
    std::string          observed_control_auth_;
    std::thread          thread_;
};

// ===========================================================================
// Minimal AF_UNIX Mock Control Server (0600 permissions)
// ===========================================================================

class MockWarpGridUnixControlServer {
public:
    explicit MockWarpGridUnixControlServer(std::string sock_path, mode_t perms = 0600)
        : sock_path_(std::move(sock_path)), perms_(perms) {}

    ~MockWarpGridUnixControlServer() { stop(); }

    bool start() {
        ::unlink(sock_path_.c_str());
        listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listen_fd_ < 0) return false;

        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, sock_path_.c_str(), sizeof(addr.sun_path) - 1);
        if (::bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        ::chmod(sock_path_.c_str(), perms_);
        if (::listen(listen_fd_, 16) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }

        stop_.store(false);
        thread_ = std::thread(&MockWarpGridUnixControlServer::serve_loop, this);
        return true;
    }

    void stop() {
        stop_.store(true);
        if (listen_fd_ >= 0) {
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
        if (thread_.joinable()) thread_.join();
        ::unlink(sock_path_.c_str());
    }

    const std::string& path() const { return sock_path_; }

private:
    void serve_loop() {
        while (!stop_.load()) {
            struct pollfd pfd{listen_fd_, POLLIN, 0};
            if (::poll(&pfd, 1, 50) <= 0) continue;
            int cfd = ::accept(listen_fd_, nullptr, nullptr);
            if (cfd < 0) continue;

            IncomingHttpRequest req;
            if (!read_http_request(cfd, req)) {
                ::close(cfd);
                continue;
            }

            wh::Json in;
            if (!req.body.empty()) {
                wh::Json::try_parse(req.body, in);
            }

            wh::Json out = wh::Json::object();
            out["schema_version"] = 1;
            int status = 200;

            if (req.method == "POST" && req.path == "/v1/slots/pin_prefix") {
                out["ok"]          = true;
                out["slot_id"]     = in.get("slot_id").as_str("");
                out["prefix_hash"] = in.get("prefix_hash").as_str("");
            } else if (req.method == "POST" && req.path == "/v1/slots/evict") {
                out["ok"]      = true;
                out["slot_id"] = in.get("slot_id").as_str("");
                out["evicted"] = true;
            } else if (req.method == "POST" && req.path == "/v1/models/reload") {
                const std::string job_id = "job-reload-" + std::to_string(++job_seq_);
                const std::string owner  = in.get("owner_id").as_str("");
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    jobs_[job_id] = owner;
                }
                out["ok"]         = true;
                out["job_id"]     = job_id;
                out["owner_id"]   = owner;
                out["model_path"] = in.get("model_path").as_str("");
                out["state"]      = "queued";
            } else if (req.method == "POST" && req.path == "/v1/models/quant_switch") {
                const std::string job_id = "job-quant-" + std::to_string(++job_seq_);
                const std::string owner  = in.get("owner_id").as_str("");
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    jobs_[job_id] = owner;
                }
                out["ok"]       = true;
                out["job_id"]   = job_id;
                out["owner_id"] = owner;
                out["quant"]    = in.get("quant").as_str("");
                out["state"]    = "queued";
            } else if (req.method == "GET" && req.path.rfind("/v1/jobs/", 0) == 0) {
                const std::string job_id = req.path.substr(9);
                std::string owner;
                bool found = false;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    auto it = jobs_.find(job_id);
                    if (it != jobs_.end()) {
                        owner = it->second;
                        found = true;
                    }
                }
                if (found) {
                    out["ok"]       = true;
                    out["job_id"]   = job_id;
                    out["owner_id"] = owner;
                    out["state"]    = "completed";
                    out["detail"]   = "model weights loaded and KV pool verified";
                } else {
                    status       = 404;
                    out["ok"]    = false;
                    out["error"] = "job not found";
                }
            } else {
                status       = 404;
                out["ok"]    = false;
                out["error"] = "unknown control route";
            }

            const std::string body = out.dump();
            const std::string resp =
                "HTTP/1.1 " + std::to_string(status) + (status == 200 ? " OK\r\n" : " Not Found\r\n") +
                "Content-Type: application/json\r\n"
                "Content-Length: " + std::to_string(body.size()) + "\r\n"
                "Connection: close\r\n\r\n" + body;
            send_raw(cfd, resp);
            ::close(cfd);
        }
    }

    std::string                        sock_path_;
    mode_t                             perms_     = 0600;
    int                                listen_fd_ = -1;
    std::atomic<bool>                  stop_{false};
    int                                job_seq_   = 0;
    std::mutex                         mu_;
    std::map<std::string, std::string> jobs_;
    std::thread                        thread_;
};

// ===========================================================================
// Suite 1: WarpGrid Telemetry (Schema + GET /status + SSE + Drop-Buffer)
// ===========================================================================

void test_warpgrid_telemetry() {
    std::cout << "\n[Suite 1] WarpGrid v1 Telemetry & SSE Drop-Buffer\n";

    // 1.1 Schema version enforcement
    {
        wh::WarpGridSnapshot snap{};
        std::string err;
        bool ok_v2 = wh::warpgrid::parse_warpgrid_snapshot_json(
            R"({"schema_version":2,"kv_blocks_used":10,"kv_blocks_total":100})", snap, &err);
        check(!ok_v2 && err.find("schema_version") != std::string::npos,
              "Schema v2 strictly rejected", err);

        err.clear();
        bool ok_missing = wh::warpgrid::parse_warpgrid_snapshot_json(
            R"({"kv_blocks_used":10,"kv_blocks_total":100})", snap, &err);
        check(!ok_missing, "Missing schema_version strictly rejected", err);
    }

    // 1.2 Live loopback mock server: GET /status + SSE reconnect + 150-event drop-buffer
    MockWarpGridHttpServer server;
    const bool http_started = server.start();
    check(http_started, "Start local loopback WarpGrid mock server", server.base_url());

    wh::WarpGridTelemetryClient client(64);

    // GET /status
    {
        wh::WarpGridSnapshot snap{};
        std::string err;
        bool ok = client.fetch_status(server.base_url(), snap, err, 2000);
        check(ok && snap.online, "GET /status live snapshot fetched", err);
        check(snap.schema_version == 1 &&
              snap.event_id == "status-1" &&
              snap.kv_blocks_used == 640 &&
              snap.kv_blocks_total == 1000 &&
              approx(snap.kv_usage_pct(), 64.0f) &&
              approx(snap.prefix_cache_hit_rate, 0.91f) &&
              approx(snap.vram_tier_hit_rate, 0.88f) &&
              approx(snap.ram_tier_hit_rate, 0.12f) &&
              snap.nvme_reads == 0 &&
              approx(snap.ttft_ms_p50, 42.5f) &&
              approx(snap.ttft_ms_p95, 88.25f) &&
              approx(snap.decode_tps, 67.8f) &&
              approx(snap.spec_accept_rate, 0.74f) &&
              snap.loop_stop_events == 2 &&
              approx(snap.gpu_temp_c, 64.5f) &&
              snap.vram_used_mib == 21480 &&
              snap.tc_dtype == "fp8_e4m3" &&
              snap.moe_tc_dtype == "fp4_e2m1",
              "GET /status parses all 18 WarpGrid v1 fields accurately");
    }

    // Offline fallback on closed port
    {
        wh::WarpGridSnapshot off_snap{};
        off_snap.online = true; // must be cleared to false
        std::string off_err;
        bool ok = client.fetch_status("http://127.0.0.1:1", off_snap, off_err, 500);
        check(!ok && !off_snap.online && !off_err.empty(),
              "GET /status degrades gracefully when WarpGrid is offline", off_err);
    }

    // SSE stream with Last-Event-ID reconnect + 64-event drop-buffer overflow
    {
        wh::TelemetryStreamOptions opts;
        opts.buffer_capacity    = 64;
        opts.connect_timeout_ms = 1500;
        opts.read_poll_ms       = 10;
        opts.reconnect_delay_ms = 40;

        check(client.start_stream(server.base_url(), opts), "Start SSE background stream");

        // Wait until all 153 events (3 before disconnect + 150 burst after reconnect) are ingested
        // without polling/consuming from the buffer so drop-buffer overflow is exercised!
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline &&
               client.total_events_received() < 153) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }

        const uint64_t total_rx = client.total_events_received();
        const size_t   buffered = client.buffered_count();
        const uint64_t dropped  = client.dropped_events();
        const std::string recon_id = server.observed_reconnect_last_event_id();

        check(server.sse_connections() >= 2 && client.reconnect_count() >= 1,
              "SSE client auto-reconnected after disconnect",
              "conns=" + std::to_string(server.sse_connections()) +
              " reconnects=" + std::to_string(client.reconnect_count()));

        check(recon_id == "evt-003",
              "SSE reconnect sent exact Last-Event-ID header",
              "observed=" + recon_id);

        check(server.burst_writer_completed_fast(),
              "Drop-buffer overflow NEVER blocked WarpGrid SSE writer",
              "150-event burst write=" + std::to_string(server.burst_write_ms()) + " ms");

        check(total_rx == 153 && buffered == 64 && dropped == 89,
              "Bounded 64-event circular drop-buffer dropped oldest 89 of 153 events",
              "rx=" + std::to_string(total_rx) +
              " buffered=" + std::to_string(buffered) +
              " dropped=" + std::to_string(dropped));

        // Drain all 64 remaining snapshots and verify exact newest contiguous range (evt-090 .. evt-153)
        std::vector<wh::WarpGridSnapshot> drained;
        wh::WarpGridSnapshot s{};
        while (client.poll_snapshot(s)) {
            drained.push_back(s);
        }
        check(drained.size() == 64 &&
              drained.front().event_id == "evt-090" &&
              drained.back().event_id == "evt-153" &&
              drained.back().kv_blocks_used == 253 &&
              drained.back().nvme_reads == 3 &&
              drained.back().tc_dtype == "fp8_e4m3",
              "Drained 64 snapshots are exact newest contiguous events (evt-090..evt-153)",
              "first=" + (drained.empty() ? "none" : drained.front().event_id) +
              " last=" + (drained.empty() ? "none" : drained.back().event_id));

        client.stop_stream();
        check(!client.is_running() && !client.is_online(), "SSE stream stopped cleanly");
    }

    server.stop();
}

// ===========================================================================
// Suite 2: WarpGrid Control Client (AF_UNIX 0600 + Auth HTTP + Rejections)
// ===========================================================================

void test_warpgrid_control() {
    std::cout << "\n[Suite 2] WarpGrid v1 Authenticated Control Client\n";

    const pid_t pid = ::getpid();
    const std::string sock_ok  = "/tmp/mako_f2b_ctrl_ok_" + std::to_string(pid) + ".sock";
    const std::string sock_bad = "/tmp/mako_f2b_ctrl_bad_" + std::to_string(pid) + ".sock";

    MockWarpGridUnixControlServer unix_srv(sock_ok, 0600);
    check(unix_srv.start(), "Start private AF_UNIX 0600 mock control server", sock_ok);

    auto ctrl = wh::WarpGridControlClient::via_unix_socket(sock_ok, 3000);

    // slot_pin_prefix
    {
        auto r = ctrl.slot_pin_prefix("slot-0", "sha256:deadbeefcafebabe");
        check(r.ok && r.http_status == 200 &&
              r.raw.get("slot_id").as_str("") == "slot-0" &&
              r.raw.get("prefix_hash").as_str("") == "sha256:deadbeefcafebabe",
              "AF_UNIX slot_pin_prefix succeeded", r.error);
    }

    // slot_evict
    {
        auto r = ctrl.slot_evict("slot-0");
        check(r.ok && r.http_status == 200 && r.raw.get("evicted").as_bool(false),
              "AF_UNIX slot_evict succeeded", r.error);
    }

    // submit_model_reload -> async job_id + owner_id + query_job
    {
        auto sub = ctrl.submit_model_reload("/models/qwen3-32b-fp8.gguf", "mako-agent-w3");
        check(sub.ok && !sub.job_id.empty() && sub.owner_id == "mako-agent-w3" &&
              sub.state == "queued",
              "AF_UNIX submit_model_reload returned async job_id/owner_id",
              "job_id=" + sub.job_id);

        auto st = ctrl.query_job(sub.job_id);
        check(st.ok && st.job_id == sub.job_id && st.owner_id == "mako-agent-w3" &&
              st.state == "completed",
              "AF_UNIX query_job returned completed job status",
              "state=" + st.state + " detail=" + st.detail);
    }

    // submit_quant_switch -> async job_id
    {
        auto sub = ctrl.submit_quant_switch("fp4_e2m1", "mako-agent-w3");
        check(sub.ok && sub.job_id.rfind("job-quant-", 0) == 0 && sub.owner_id == "mako-agent-w3",
              "AF_UNIX submit_quant_switch returned async job_id",
              "job_id=" + sub.job_id);
    }

    // Security: Reject insecure 0666 AF_UNIX socket
    {
        MockWarpGridUnixControlServer bad_srv(sock_bad, 0666);
        check(bad_srv.start(), "Start intentionally insecure 0666 AF_UNIX socket for rejection test");
        auto bad_ctrl = wh::WarpGridControlClient::via_unix_socket(sock_bad, 1000);
        auto r = bad_ctrl.slot_evict("slot-0");
        check(!r.ok && r.rejected_unauthenticated && r.error.find("0600") != std::string::npos,
              "Insecure 0666 AF_UNIX control socket strictly REJECTED", r.error);
        bad_srv.stop();
    }

    // Security: Strictly REFUSE unauthenticated HTTP control calls (CSRF / DNS-rebinding defense)
    {
        MockWarpGridHttpServer http_srv;
        check(http_srv.start(), "Start local loopback HTTP control server");

        auto unauth_empty = wh::WarpGridControlClient::via_http(http_srv.base_url(), "");
        auto r1 = unauth_empty.slot_evict("slot-0");
        check(!r1.ok && r1.rejected_unauthenticated && http_srv.control_hits() == 0,
              "Unauthenticated HTTP control call (empty token) REJECTED client-side (0 hits)",
              r1.error);

        auto unauth_ws = wh::WarpGridControlClient::via_http(http_srv.base_url(), "   \t ");
        auto r2 = unauth_ws.submit_model_reload("/models/test.gguf", "owner-1");
        check(!r2.ok && r2.rejected_unauthenticated && http_srv.control_hits() == 0,
              "Unauthenticated HTTP control call (whitespace token) REJECTED client-side (0 hits)",
              r2.error);

        // Authenticated HTTP with valid Bearer token MUST succeed
        auto auth_ctrl = wh::WarpGridControlClient::via_http(http_srv.base_url(), "test-secret-token-v1");
        auto r3 = auth_ctrl.slot_evict("slot-http");
        check(r3.ok && r3.http_status == 200 &&
              http_srv.observed_control_auth() == "Bearer test-secret-token-v1",
              "Authenticated HTTP control call with Bearer token succeeded",
              http_srv.observed_control_auth());

        http_srv.stop();
    }

    unix_srv.stop();
}

// ===========================================================================
// Suite 3: WarpGridAdvisor Decision Engine (< 0.1 ms, 0 tokens)
// ===========================================================================

void test_warpgrid_advisor() {
    std::cout << "\n[Suite 3] WarpGridAdvisor Decision Engine\n";

    wh::WarpGridAdvisor advisor;

    // 3.1 Graceful offline degradation
    {
        wh::WarpGridSnapshot off{};
        off.online = false;
        off.kv_blocks_used = 999;
        off.kv_blocks_total = 1000;
        off.nvme_reads = 50;
        off.loop_stop_events = 9;
        auto a = advisor.evaluate(off);
        check(!a.online && a.is_noop() && a.max_concurrent_local == 0 &&
              !a.trigger_microcompact_n0 && !a.immediate_l4_loop_pause,
              "Offline WarpGrid degrades cleanly to noop");
    }

    // 3.2 Healthy online baseline
    wh::WarpGridSnapshot healthy{};
    healthy.online                = true;
    healthy.kv_blocks_used        = 400;
    healthy.kv_blocks_total       = 1000;
    healthy.prefix_cache_hit_rate = 0.92f;
    healthy.vram_tier_hit_rate    = 0.95f;
    healthy.ram_tier_hit_rate     = 0.05f;
    healthy.nvme_reads            = 0;
    healthy.loop_stop_events      = 0;
    {
        auto a = advisor.evaluate(healthy);
        check(a.online && a.is_noop() && a.max_concurrent_local == 4,
              "Healthy WarpGrid baseline produces noop", "kv=40%");
    }

    // 3.3 KV > 85% -> trigger_microcompact_n0
    {
        auto s = healthy;
        s.kv_blocks_used = 860; // 86%
        auto a = advisor.evaluate(s);
        check(a.trigger_microcompact_n0 && !a.throttle_local_concurrency && !a.immediate_l4_loop_pause,
              "KV usage > 85% triggers microcompact_n0", a.reason);
    }

    // 3.4 Prefix cache hit rate drop > 20 pts -> trigger_microcompact_n0
    {
        auto s = healthy;
        s.prefix_cache_hit_rate = 0.68f; // 92% -> 68% = 24 pt drop
        auto a = advisor.evaluate(s);
        check(a.trigger_microcompact_n0 && a.prefix_hit_drop_pts > 20.0f,
              "Prefix cache hit rate drop > 20 pts triggers microcompact_n0", a.reason);
    }

    // 3.5 nvme_reads > 0 -> max_concurrent_local = 1
    {
        auto s = healthy;
        s.prefix_cache_hit_rate = 0.70f; // no >20pt drop from 0.68
        s.nvme_reads = 1;
        auto a = advisor.evaluate(s);
        check(a.throttle_local_concurrency && a.max_concurrent_local == 1 && !a.trigger_microcompact_n0,
              "nvme_reads > 0 sets max_concurrent_local = 1", a.reason);
    }

    // 3.6 vram_tier_hit_rate < 0.70 -> max_concurrent_local = 1
    {
        auto s = healthy;
        s.prefix_cache_hit_rate = 0.72f;
        s.vram_tier_hit_rate    = 0.65f;
        auto a = advisor.evaluate(s);
        check(a.throttle_local_concurrency && a.max_concurrent_local == 1,
              "vram_tier_hit_rate < 0.70 sets max_concurrent_local = 1", a.reason);
    }

    // 3.7 loop_stop_events increment -> immediate_l4_loop_pause (only on increment!)
    {
        auto s = healthy;
        s.prefix_cache_hit_rate = 0.75f;
        s.loop_stop_events = 1;
        auto a1 = advisor.evaluate(s);
        auto a2 = advisor.evaluate(s); // steady at 1 -> should NOT re-trigger
        s.loop_stop_events = 3;
        auto a3 = advisor.evaluate(s); // incremented by 2 -> triggers again
        check(a1.immediate_l4_loop_pause && a1.loop_stop_delta == 1 &&
              !a2.immediate_l4_loop_pause &&
              a3.immediate_l4_loop_pause && a3.loop_stop_delta == 2,
              "loop_stop_events triggers immediate_l4_loop_pause strictly on increment");
    }

    // 3.7b M18: Attaching to server with prior loop_stop_events > 0 treats snapshot 1 as baseline
    {
        wh::WarpGridAdvisor fresh_advisor;
        auto s0 = healthy;
        s0.loop_stop_events = 5;
        auto a0 = fresh_advisor.evaluate(s0);
        auto s1 = s0;
        s1.loop_stop_events = 6;
        auto a1 = fresh_advisor.evaluate(s1);
        check(!a0.immediate_l4_loop_pause && a0.loop_stop_delta == 0 &&
              a1.immediate_l4_loop_pause && a1.loop_stop_delta == 1,
              "M18: first snapshot with loop_stop_events > 0 establishes baseline without false L4 pause");
    }

    // 3.7c M16 + M17: Reject CR/LF in event_id & non-loopback HTTP Bearer token
    {
        wh::WarpGridSnapshot bad_snap{};
        std::string perr;
        const std::string bad_json =
            R"({"schema_version":1,"event_id":"ok\r\nX-Injected: 1","kv_blocks_used":1,"kv_blocks_total":10})";
        check(!wh::warpgrid::parse_warpgrid_snapshot_json(bad_json, bad_snap, &perr),
              "M16: parse_warpgrid_snapshot_json rejects CR/LF event_id", perr);

        wh::WarpGridTelemetryClient tc_bad;
        wh::TelemetryStreamOptions bad_opts;
        bad_opts.initial_last_event_id = "id1\r\nEvil: hdr";
        check(!tc_bad.start_stream("http://127.0.0.1:9", bad_opts),
              "M16: start_stream rejects CR/LF initial_last_event_id");

        wh::TelemetryStreamOptions remote_opts;
        remote_opts.bearer_token = "secret-bearer";
        check(!tc_bad.start_stream("http://example.com:8080", remote_opts),
              "M17: start_stream rejects Bearer token over non-loopback http://");

        std::string ferr;
        check(!tc_bad.fetch_status("http://192.0.2.1:8080", bad_snap, ferr, 200, "secret-bearer"),
              "M17: fetch_status rejects Bearer token over non-loopback http://", ferr);

        auto remote_ctrl = wh::WarpGridControlClient::via_http("http://example.com:8080", "secret-bearer");
        auto r_rem = remote_ctrl.slot_evict("slot-1");
        check(!r_rem.ok && r_rem.rejected_unauthenticated,
              "M17: HTTP Bearer control call rejects non-loopback http://", r_rem.error);
    }

    // 3.8 Latency SLA (< 0.1 ms per evaluation)
    {
        constexpr int kIters = 10000;
        const auto t0 = std::chrono::steady_clock::now();
        volatile int sink = 0;
        for (int i = 0; i < kIters; ++i) {
            auto a = advisor.evaluate(healthy);
            sink += a.max_concurrent_local;
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double avg_ms = std::chrono::duration<double, std::milli>(t1 - t0).count() / kIters;
        (void)sink;
        char buf[64];
        std::snprintf(buf, sizeof(buf), "avg=%.6f ms (%.3f us)", avg_ms, avg_ms * 1000.0);
        check(avg_ms < 0.1, "WarpGridAdvisor::evaluate() meets < 0.1 ms SLA", buf);
    }
}

// ===========================================================================
// Suite 4: Production Static LibVTermBackend (vtcap 9/10 + Scrollback RAM)
// ===========================================================================

std::string generate_1mb_ansi_stream(size_t target_bytes = 1024u * 1024u) {
    std::string out;
    out.reserve(target_bytes + 4096u);
    const std::string block_diff =
        "\x1b[38;2;78;201;176m\x1b[1m┌─ tool: edit_file [include/tui/libvterm_backend.hpp] ───────────────────┐\x1b[0m\r\n"
        "\x1b[38;2;212;212;212m│ \x1b[48;2;75;29;31m\x1b[38;2;241;76;76m-  old_call();\x1b[0m\r\n"
        "\x1b[38;2;212;212;212m│ \x1b[48;2;30;58;42m\x1b[38;2;78;201;176m+  dst.put_codepoint(sx, sy, cp, fg, bg, attrs);\x1b[0m\r\n"
        "\x1b[2m└─ SGR 2 dim footer • UTF-8 ✓ • 日本語 OK ──────────────────────────────┘\x1b[0m\r\n";
    const std::string block_sync =
        "\x1b[?2026h\x1b[1;1H\x1b[38;2;0;122;204mMAKO HARNESS v4 — SYNC FRAME\x1b[0m\x1b[36;1H\x1b[?2026l";
    size_t iter = 0;
    while (out.size() < target_bytes) {
        out += block_diff;
        if ((iter % 16) == 0) out += block_sync;
        ++iter;
    }
    return out;
}

void feed_chunked(wh::tui::VtBackend& vt, std::string_view data, size_t chunk = 4096) {
    size_t off = 0;
    while (off < data.size()) {
        const size_t n = std::min(chunk, data.size() - off);
        vt.feed(data.substr(off, n));
        off += n;
    }
}

void test_libvterm_backend() {
    using namespace wh::tui;
    std::cout << "\n[Suite 4] Production Static LibVTermBackend (vtcap Corpus + SGR 2 Dim + Scrollback RAM)\n";

    const Rgb def_fg = rgb_hex(0xD4D4D4);
    const Rgb def_bg = rgb_hex(0x1E1E1E);

    int vtcap_pass = 0;
    int vtcap_total = 10;

    // (a1) 24-bit RGB SGR + bold/italic/underline/reverse + box drawing
    {
        auto vt = create_default_vt_backend(80, 24);
        vt->feed(
            "\x1b[38;2;78;201;176m\x1b[48;2;30;58;42m\x1b[1m┌─A─┐\x1b[0m\r\n"
            "\x1b[3m\x1b[4mI\x1b[0m"
            "\x1b[7m\x1b[38;2;10;20;30m\x1b[48;2;200;210;220mR\x1b[0m"
        );
        Screen scr(80, 24);
        scr.clear(def_bg, def_fg);
        vt->render_to(scr, 0, 0, 80, 24, def_fg, def_bg);

        const Cell& c_box = scr.at(0, 0);
        const Cell& c_iu  = scr.at(0, 1);
        const Cell& c_rev = scr.at(1, 1);

        bool ok = (scr.cell_utf8(0, 0) == "┌") && (scr.cell_utf8(2, 0) == "A") &&
                  (c_box.fg_rgb() == Rgb{78, 201, 176}) && (c_box.bg_rgb() == Rgb{30, 58, 42}) &&
                  c_box.is_bold() &&
                  (scr.cell_utf8(0, 1) == "I") && c_iu.is_italic() && c_iu.is_underline() &&
                  (scr.cell_utf8(1, 1) == "R") &&
                  (c_rev.fg_rgb() == Rgb{200, 210, 220}) && (c_rev.bg_rgb() == Rgb{10, 20, 30});
        if (ok) ++vtcap_pass;
        check(ok, "vtcap (a1) 24-bit RGB + bold/italic/underline/reverse + box drawing");
    }

    // (a2) SGR 2 dim / faint attribute (lifted from FAIL -> PASS via vendored patch!)
    {
        auto vt = create_default_vt_backend(80, 24);
        vt->feed("\x1b[2mD\x1b[22mN\x1b[1;2mB\x1b[0mR");
        Screen scr(80, 24);
        scr.clear(def_bg, def_fg);
        vt->render_to(scr, 0, 0, 80, 24, def_fg, def_bg);

        bool ok_dim = (scr.cell_utf8(0, 0) == "D") && scr.at(0, 0).is_dim() && !scr.at(0, 0).is_bold() &&
                      (scr.cell_utf8(1, 0) == "N") && !scr.at(1, 0).is_dim() &&
                      (scr.cell_utf8(2, 0) == "B") && scr.at(2, 0).is_bold() && scr.at(2, 0).is_dim() &&
                      (scr.cell_utf8(3, 0) == "R") && !scr.at(3, 0).is_bold() && !scr.at(3, 0).is_dim();
        if (ok_dim) ++vtcap_pass;
        check(ok_dim, "vtcap (a2) SGR 2 dim/faint + SGR 22/0 reset PASS (vendored patch)");
    }

    // (b) Alt-screen (?1049h/l) + cursor hide/show + DECSCUSR shape
    {
        auto vt = create_default_vt_backend(80, 24);
        vt->feed("PRIMARY_MARKER_1234\r\n");
        bool init_alt = vt->alt_screen_active();

        vt->feed("\x1b[?1049h\x1b[?25l\x1b[6 q\x1b[1;1HALT_SCREEN_OVERLAY");
        bool in_alt = vt->alt_screen_active();
        VtCursorState alt_cur = vt->cursor_state();

        Screen scr_alt(80, 24);
        scr_alt.clear(def_bg, def_fg);
        vt->render_to(scr_alt, 0, 0, 80, 24, def_fg, def_bg);
        std::string alt_txt = scr_alt.render_plain_text();

        vt->feed("\x1b[2 q\x1b[?25h\x1b[?1049l");
        bool exit_alt = !vt->alt_screen_active();
        VtCursorState prim_cur = vt->cursor_state();

        Screen scr_prim(80, 24);
        scr_prim.clear(def_bg, def_fg);
        vt->render_to(scr_prim, 0, 0, 80, 24, def_fg, def_bg);
        std::string prim_txt = scr_prim.render_plain_text();

        bool ok = !init_alt && in_alt && !alt_cur.visible &&
                  alt_cur.shape == VtCursorShape::Bar &&
                  alt_txt.find("ALT_SCREEN_OVERLAY") != std::string::npos &&
                  alt_txt.find("PRIMARY_MARKER_1234") == std::string::npos &&
                  exit_alt && prim_cur.visible &&
                  prim_cur.shape == VtCursorShape::Block &&
                  prim_txt.find("PRIMARY_MARKER_1234") != std::string::npos;
        if (ok) ++vtcap_pass;
        check(ok, "vtcap (b) Alt-screen (?1049h/l) + cursor visibility/shape");
    }

    // (c) DEC 2026 Synchronized Output (?2026h/l split across chunks)
    {
        auto vt = create_default_vt_backend(80, 24);
        vt->feed("BASELINE");
        (void)vt->consume_dirty();

        vt->feed("\x1b[?20");
        vt->feed("26h\x1b[2;1HSYNC_LINE_1");
        bool active_mid = vt->sync_output_active();
        bool dirty_mid  = vt->consume_dirty();

        vt->feed("\r\nSYNC_LINE_2\x1b[?2026l");
        bool active_end = vt->sync_output_active();
        bool dirty_end  = vt->consume_dirty();
        bool dirty_clr  = vt->consume_dirty();

        Screen scr(80, 24);
        scr.clear(def_bg, def_fg);
        vt->render_to(scr, 0, 0, 80, 24, def_fg, def_bg);
        std::string txt = scr.render_plain_text();

        bool ok = active_mid && !dirty_mid && !active_end && dirty_end && !dirty_clr &&
                  txt.find("SYNC_LINE_1") != std::string::npos &&
                  txt.find("SYNC_LINE_2") != std::string::npos;
        if (ok) ++vtcap_pass;
        check(ok, "vtcap (c) DEC 2026 Synchronized Output atomic dirty gating");
    }

    // (d1) UTF-8 wide CJK + combining marks + single emoji
    {
        auto vt = create_default_vt_backend(80, 24);
        vt->feed("日本語e\xCC\x81🚀Z");
        Screen scr(80, 24);
        scr.clear(def_bg, def_fg);
        vt->render_to(scr, 0, 0, 80, 24, def_fg, def_bg);

        bool ok = (scr.cell_utf8(0, 0) == "日") && scr.at(1, 0).is_continuation() &&
                  (scr.cell_utf8(2, 0) == "本") && scr.at(3, 0).is_continuation() &&
                  (scr.cell_utf8(4, 0) == "語") && scr.at(5, 0).is_continuation() &&
                  (scr.cell_utf8(6, 0) == "e\xCC\x81") &&
                  (scr.cell_utf8(7, 0) == "🚀") && scr.at(8, 0).is_continuation() &&
                  (scr.cell_utf8(9, 0) == "Z");
        if (ok) ++vtcap_pass;
        check(ok, "vtcap (d1) UTF-8 wide CJK + combining mark + single emoji");
    }

    // (d2) UTF-8 ZWJ emoji (documented known libvterm 0.3.3 split: 4 cols)
    {
        auto vt = create_default_vt_backend(80, 24);
        vt->feed("\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB" "X");
        Screen scr(80, 24);
        scr.clear(def_bg, def_fg);
        vt->render_to(scr, 0, 0, 80, 24, def_fg, def_bg);
        bool clustered = (scr.cell_utf8(2, 0) == "X") && scr.at(1, 0).is_continuation();
        if (clustered) ++vtcap_pass;
        std::cout << "  [INFO] vtcap (d2) ZWJ emoji cluster: "
                  << (clustered ? "clustered (2 cols)" : "split (4 cols; documented libvterm 0.3.3 behavior)")
                  << "\n";
    }

    // (e1 + e2) Resize & reflow torture: 120x36 -> 60x24 -> 140x40
    {
        auto vt = create_default_vt_backend(120, 36);
        for (int i = 0; i < 80; ++i) {
            char line[128];
            std::snprintf(line, sizeof(line), "LINE_%03d_PAYLOAD_0123456789\r\n", i);
            vt->feed(line);
        }
        std::string long_line = "REFLOW_BEGIN_" + std::string(72, 'Q') + "_REFLOW_END";
        vt->feed(long_line);

        size_t sb_initial = vt->scrollback_lines();
        vt->resize(60, 24);
        VtCursorState c_narrow = vt->cursor_state();
        bool narrow_ok = (c_narrow.x >= 0 && c_narrow.x < 60 && c_narrow.y >= 0 && c_narrow.y < 24);

        vt->resize(140, 40);
        VtCursorState c_wide = vt->cursor_state();
        bool wide_ok = (c_wide.x >= 0 && c_wide.x < 140 && c_wide.y >= 0 && c_wide.y < 40);

        Screen scr(140, 40);
        scr.clear(def_bg, def_fg);
        vt->render_to(scr, 0, 0, 140, 40, def_fg, def_bg);
        std::string wide_txt = scr.render_plain_text();
        bool ok_e1 = (sb_initial >= 40) && narrow_ok && wide_ok &&
                     wide_txt.find("REFLOW_BEGIN_") != std::string::npos;
        bool ok_e2 = wide_txt.find(long_line) != std::string::npos;
        if (ok_e1) ++vtcap_pass;
        if (ok_e2) ++vtcap_pass;
        check(ok_e1, "vtcap (e1) Resize & scrollback stability (120->60->140)");
        check(ok_e2, "vtcap (e2) Full line unwrap/reflow across 120->60->140");
    }

    // (f) Terminal queries: DSR \x1b[6n + DA1 \x1b[c
    {
        auto vt = create_default_vt_backend(80, 24);
        vt->feed("\x1b[5;10H\x1b[6n");
        std::string dsr = vt->drain_pty_responses();
        std::string dsr2 = vt->drain_pty_responses();
        vt->feed("\x1b[c");
        std::string da1 = vt->drain_pty_responses();

        bool ok = (dsr == "\x1b[5;10R") && dsr2.empty() &&
                  (da1.size() >= 4 && da1.rfind("\x1b[?", 0) == 0 && da1.back() == 'c');
        if (ok) ++vtcap_pass;
        check(ok, "vtcap (f) Terminal DSR (\\x1b[6n) + DA1 (\\x1b[c) responses");
    }

    // (g) 1 MB ANSI streaming burst + fast put_codepoint render_to
    {
        auto vt = create_default_vt_backend(120, 36, 2000);
        std::string stream = generate_1mb_ansi_stream(1024u * 1024u);
        const auto t0 = std::chrono::steady_clock::now();
        feed_chunked(*vt, stream, 4096);
        const auto t1 = std::chrono::steady_clock::now();
        const double feed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double mb_s = (static_cast<double>(stream.size()) / (1024.0 * 1024.0)) / (feed_ms / 1000.0);

        bool dirty = vt->consume_dirty();
        Screen scr(120, 36);
        scr.clear(def_bg, def_fg);
        const auto r0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 200; ++i) {
            vt->render_to(scr, 0, 0, 120, 36, def_fg, def_bg);
        }
        const auto r1 = std::chrono::steady_clock::now();
        const double render_us = std::chrono::duration<double, std::micro>(r1 - r0).count() / 200.0;

        std::string txt = scr.render_plain_text();
        bool ok = dirty && vt->scrollback_lines() > 100 &&
                  (txt.find("MAKO") != std::string::npos || txt.find("put_codepoint") != std::string::npos);
        if (ok) ++vtcap_pass;
        char perf_buf[128];
        std::snprintf(perf_buf, sizeof(perf_buf), "%.2f MB/s feed, %.1f us render_to (put_codepoint)", mb_s, render_us);
        check(ok, "vtcap (g) 1 MB ANSI burst + fast put_codepoint() render_to()", perf_buf);
    }

    check(vtcap_pass >= 9, "vtcap corpus accuracy lifted to 9/10 with SGR 2 dim patch",
          std::to_string(vtcap_pass) + "/" + std::to_string(vtcap_total));

    // Sub-rect clipping + wide-char right-edge clip protection
    {
        auto vt = create_default_vt_backend(20, 5);
        vt->feed("012345678日本語END\r\nLINE2");
        Screen scr(30, 10);
        scr.clear(def_bg, def_fg);
        scr.put_codepoint(14, 2, 'X', def_fg, def_bg); // Sentinel right outside clip_x1 = 4+10 = 14
        struct MiniRect { int x, y, w, h; };
        vt->render_to(scr, MiniRect{4, 2, 10, 3}, def_fg, def_bg);
        check(scr.cell_utf8(4, 2) == "0" &&
              scr.cell_utf8(12, 2) == "8" &&
              scr.cell_utf8(13, 2) == " " && // wide '日' at col 9 clipped cleanly to space
              scr.cell_utf8(14, 2) == "X" && // zero bleed outside clip_x1!
              !scr.at(14, 2).is_continuation(),
              "Sub-rect clipping protects boundary against wide-char bleed");
    }

    // Trailing-blank trimmed scrollback RAM savings + background preservation
    {
        LibVTermBackend vt(120, 36, 2000);
        // Push 500 lines of realistic agent output (~32 cols average + occasional blank line)
        for (int i = 0; i < 536; ++i) {
            if (i == 50) {
                // Non-default background trailing spaces MUST NOT be trimmed
                vt.feed("\x1b[48;2;40;60;80mBG_KEEP   \x1b[0m\r\n");
            } else if (i % 10 == 0) {
                vt.feed("\r\n"); // completely blank line -> 0 stored cells!
            } else {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "\x1b[2m[mako]\x1b[0m line %04d status=ok\r\n", i);
                vt.feed(buf);
            }
        }

        const size_t sb_lines      = vt.scrollback_lines();
        const size_t trimmed_bytes = vt.scrollback_bytes();
        const size_t raw_bytes     = vt.scrollback_untrimmed_bytes();
        const double ratio         = (trimmed_bytes > 0)
                                         ? (static_cast<double>(raw_bytes) / static_cast<double>(trimmed_bytes))
                                         : 1.0;

        char mem_buf[160];
        std::snprintf(mem_buf, sizeof(mem_buf),
                      "lines=%zu trimmed=%.1f KB vs untrimmed=%.1f KB (%.2fx RAM reduction)",
                      sb_lines, trimmed_bytes / 1024.0, raw_bytes / 1024.0, ratio);
        check(sb_lines >= 500 && ratio >= 3.0,
              "Trailing-blank scrollback trimming achieves >= 3x RAM savings", mem_buf);

        // Verify scrollback viewing preserves SGR 2 dim + colored background spaces
        vt.set_scrollback_offset(sb_lines - 50); // line 50 at top row of viewport
        Screen scr(120, 36);
        scr.clear(def_bg, def_fg);
        vt.render_to(scr, 0, 0, 120, 36, def_fg, def_bg);
        const Cell& bg_space = scr.at(9, 0); // trailing space inside "BG_KEEP   "
        const Cell& dim_m    = scr.at(1, 1); // 'm' in "\x1b[2m[mako]" on line 51
        check(scr.cell_utf8(0, 0) == "B" &&
              bg_space.bg_rgb() == Rgb{40, 60, 80} &&
              dim_m.is_dim(),
              "Scrollback preserves non-default BG trailing spaces and SGR 2 dim");
    }

    // C1 regression: Worst-case DECRQSS SGR query (21+ args incl. SGR 2 dim, curly underline, fg+bg RGB, superscript)
    // Previously overflowed stack buffer `long args[20]` in third_party/libvterm/src/state.c!
    {
        auto vt = create_default_vt_backend(80, 24);
        vt->feed("\x1b[1;2;3;5;7;8;9;11;73m\x1b[4:3m\x1b[38;2;1;2;3m\x1b[48;2;1;2;3m\x1bP$qm\x1b\\");
        const std::string resp = vt->drain_pty_responses();
        const bool ok_c1 =
            resp.rfind("\x1bP1$r", 0) == 0 &&
            resp.size() > 10 &&
            resp.compare(resp.size() - 3, 3, "m\x1b\\") == 0 &&
            resp.find("1;2;3;") != std::string::npos &&
            resp.find("4:3;") != std::string::npos &&
            resp.find("38:2:1:2:3;") != std::string::npos &&
            resp.find("48:2:1:2:3;") != std::string::npos &&
            resp.find(";73m") != std::string::npos;
        check(ok_c1, "C1 regression: worst-case DECRQSS SGR query (21 args) produces valid response with zero stack overflow",
              "resp_len=" + std::to_string(resp.size()));
    }
}

} // namespace

int main() {
    std::cout << "=== MAKO Harness v4 — F2B WarpGrid + Static LibVTerm E2E Suite ===\n";
    test_warpgrid_telemetry();
    test_warpgrid_control();
    test_warpgrid_advisor();
    test_libvterm_backend();

    std::cout << "\nSummary: " << g_pass << " passed, " << g_fail << " failed\n";
    return (g_fail == 0) ? 0 : 1;
}
