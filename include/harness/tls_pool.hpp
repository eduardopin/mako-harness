#pragma once
// Native TLS 1.3 + HTTP/1.1 Keep-Alive connection pool using runtime dlopen("libssl.so.3")
// + dlopen("libcrypto.so.3").
// Zero link-time external dependencies (`ldd ./mako` has NO libssl/libcrypto).
// Strict TLS certificate + RFC 6125 hostname/IP verification is ALWAYS enabled.

#include "harness/http_client.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace wh {

// Runtime dynamic loader for OpenSSL 3 (libssl.so.3 + libcrypto.so.3) via POSIX dlopen.
// Never requires compile-time OpenSSL headers or link-time -lssl/-lcrypto.
struct OpenSslDynLib {
    using TLSClientMethodFn              = const void* (*)();
    using SslCtxNewFn                    = void* (*)(const void*);
    using SslCtxFreeFn                   = void (*)(void*);
    using SslCtxSetDefaultVerifyPathsFn  = int (*)(void*);
    using SslCtxLoadVerifyLocationsFn    = int (*)(void*, const char*, const char*);
    using SslCtxSetVerifyFn              = void (*)(void*, int, int (*)(int, void*));
    using SslCtxCtrlFn                   = long (*)(void*, int, long, void*);
    using SslNewFn                       = void* (*)(void*);
    using SslFreeFn                      = void (*)(void*);
    using SslSetFdFn                     = int (*)(void*, int);
    using SslCtrlFn                      = long (*)(void*, int, long, void*);
    using SslSet1HostFn                  = int (*)(void*, const char*);
    using SslGet0ParamFn                 = void* (*)(void*);
    using SslConnectFn                   = int (*)(void*);
    using SslReadFn                      = int (*)(void*, void*, int);
    using SslPeekFn                      = int (*)(void*, void*, int);
    using SslWriteFn                     = int (*)(void*, const void*, int);
    using SslShutdownFn                  = int (*)(void*);
    using SslGetErrorFn                  = int (*)(const void*, int);
    using SslGetVerifyResultFn           = long (*)(const void*);
    using SslPendingFn                   = int (*)(const void*);
    using SslVersionFn                   = int (*)(const void*);
    using SslGetVersionFn                = const char* (*)(const void*);
    using ErrGetErrorFn                  = unsigned long (*)();
    using ErrClearErrorFn                = void (*)();
    using ErrErrorStringNFn              = void (*)(unsigned long, char*, size_t);
    using X509VerifyParamSet1IpAscFn     = int (*)(void*, const char*);
    using X509VerifyCertErrorStringFn    = const char* (*)(long);

    TLSClientMethodFn             TLS_client_method              = nullptr;
    SslCtxNewFn                   SSL_CTX_new                    = nullptr;
    SslCtxFreeFn                  SSL_CTX_free                   = nullptr;
    SslCtxSetDefaultVerifyPathsFn SSL_CTX_set_default_verify_paths = nullptr;
    SslCtxLoadVerifyLocationsFn   SSL_CTX_load_verify_locations  = nullptr;
    SslCtxSetVerifyFn             SSL_CTX_set_verify             = nullptr;
    SslCtxCtrlFn                  SSL_CTX_ctrl                   = nullptr;
    SslNewFn                      SSL_new                        = nullptr;
    SslFreeFn                     SSL_free                       = nullptr;
    SslSetFdFn                    SSL_set_fd                     = nullptr;
    SslCtrlFn                     SSL_ctrl                       = nullptr;
    SslSet1HostFn                 SSL_set1_host                  = nullptr;
    SslGet0ParamFn                SSL_get0_param                 = nullptr;
    SslConnectFn                  SSL_connect                    = nullptr;
    SslReadFn                     SSL_read                       = nullptr;
    SslPeekFn                     SSL_peek                       = nullptr;
    SslWriteFn                    SSL_write                      = nullptr;
    SslShutdownFn                 SSL_shutdown                   = nullptr;
    SslGetErrorFn                 SSL_get_error                  = nullptr;
    SslGetVerifyResultFn          SSL_get_verify_result          = nullptr;
    SslPendingFn                  SSL_pending                    = nullptr;
    SslVersionFn                  SSL_version                    = nullptr;
    SslGetVersionFn               SSL_get_version                = nullptr; // optional
    ErrGetErrorFn                 ERR_get_error                  = nullptr;
    ErrClearErrorFn               ERR_clear_error                = nullptr;
    ErrErrorStringNFn             ERR_error_string_n             = nullptr;
    X509VerifyParamSet1IpAscFn    X509_VERIFY_PARAM_set1_ip_asc  = nullptr;
    X509VerifyCertErrorStringFn   X509_verify_cert_error_string  = nullptr; // optional

    bool loaded = false;

    static const OpenSslDynLib& instance();
};

struct TlsPoolOptions {
    std::string ca_bundle_path;
    bool        allow_tls12 = false; // Strict TLS 1.3 (0x0304) minimum by default.
};

class TlsHttpPool {
public:
    static constexpr size_t  kMaxIdlePerHost = 4;
    static constexpr int64_t kIdleTtlMs      = 60000;

    static TlsHttpPool& instance();

    // Construct an isolated pool (e.g., for unit tests with a custom self-signed CA bundle).
    // Empty ca_bundle_path uses the system default CA store (SSL_CTX_set_default_verify_paths).
    // Strict peer certificate + hostname/IP verification and TLS 1.3 minimum (0x0304) are ALWAYS
    // enforced by default unless allow_tls12 is explicitly set to true.
    explicit TlsHttpPool(std::string ca_bundle_path = {}, bool allow_tls12 = false);
    explicit TlsHttpPool(const TlsPoolOptions& opts);
    ~TlsHttpPool();

    TlsHttpPool(const TlsHttpPool&) = delete;
    TlsHttpPool& operator=(const TlsHttpPool&) = delete;
    TlsHttpPool(TlsHttpPool&&) = delete;
    TlsHttpPool& operator=(TlsHttpPool&&) = delete;

    // True when libssl.so.3 & libcrypto.so.3 loaded, all symbols resolved, and SSL_CTX initialized.
    bool available() const;

    // Performs HTTPS POST with HTTP/1.1 Keep-Alive pooling.
    // Returns true if an HTTP response was received (including 4xx/5xx; check out.status_code).
    // Returns false on transport, TLS, timeout, cancellation, or URL error (see out.error).
    bool post_json(
        const std::string& url,
        const std::vector<std::pair<std::string, std::string>>& headers,
        const std::string& body,
        HttpResponse& out,
        int timeout_ms = 60000);

    // Performs HTTPS POST expecting Server-Sent Events (SSE) with HTTP/1.1 Keep-Alive pooling.
    // inactivity_timeout_ms resets whenever bytes arrive, bounded by a generous safety ceiling.
    // Returns true on 2xx stream completion (or clean early callback stop).
    // Returns false on non-2xx HTTP status (populates http_status_out, retry_after_out, err_body_out, err_out)
    // or on transport/TLS/timeout/cancellation error (http_status_out == 0, populates err_out).
    bool post_sse(
        const std::string& url,
        const std::vector<std::pair<std::string, std::string>>& headers,
        const std::string& body,
        const std::function<bool(const std::string& event_name, const std::string& data_line)>& on_event,
        int& http_status_out,
        int& retry_after_out,
        std::string& err_body_out,
        std::string& err_out,
        int inactivity_timeout_ms = 120000);

    uint64_t connections_opened() const { return connections_opened_.load(std::memory_order_relaxed); }
    uint64_t connections_reused() const { return connections_reused_.load(std::memory_order_relaxed); }
    size_t   idle_count() const;
    void     clear_idle();
    std::string last_tls_version() const;
    bool     allows_tls12() const { return allow_tls12_; }

private:
    struct PooledConn {
        int     fd            = -1;
        void*   ssl           = nullptr;
        int64_t idle_since_ms = 0;
    };

    struct HostBucket {
        std::string             host_key;
        std::vector<PooledConn> conns;
    };

    void* ctx_         = nullptr;
    bool  allow_tls12_ = false;

    mutable std::mutex       pool_mu_;
    std::vector<HostBucket>  idle_pool_;
    std::string              last_tls_version_;

    std::atomic<uint64_t> connections_opened_{0};
    std::atomic<uint64_t> connections_reused_{0};

    void close_conn(PooledConn& c) const;
    bool is_conn_alive(const PooledConn& c, int64_t now_ms) const;
    bool acquire_idle(const std::string& host_key, PooledConn& out);
    void release_idle(const std::string& host_key, PooledConn c);
    bool open_conn(const std::string& host, const std::string& port,
                   int64_t deadline_ms, PooledConn& out, std::string& err_out);
    bool send_request_and_read_headers(const std::string& host,
                                       const std::string& port,
                                       const std::string& host_key,
                                       const std::string& req_bytes,
                                       int64_t step_timeout_ms,
                                       int64_t hard_deadline_ms,
                                       PooledConn& conn_out,
                                       detail::ParsedHttpHeaders& hdrs_out,
                                       std::string& leftover_out,
                                       std::string& err_out);
};

} // namespace wh
