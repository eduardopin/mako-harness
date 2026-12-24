#include "cli_providers_internal.hpp"
#include "harness/http_client.hpp"
#include "harness/multimodal.hpp"
#include "harness/platform.hpp"
#include "harness/protocols.hpp"
#include "harness/sha256.hpp"
#include "harness/tls_pool.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#ifndef _WIN32
#include <arpa/inet.h>
#include <unistd.h>
#endif

namespace wh {

namespace cloud_detail {

bool ends_with_str(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string to_lower_str(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

namespace {

bool is_loopback_http_host(const std::string& host_in) {
    std::string h;
    h.reserve(host_in.size());
    for (char c : host_in) {
        if (c == '[' || c == ']') continue;
        h.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (h.empty()) return false;
    if (h == "localhost") return true;
#ifndef _WIN32
    struct in_addr v4{};
    if (::inet_pton(AF_INET, h.c_str(), &v4) == 1) {
        return (ntohl(v4.s_addr) & 0xFF000000u) == 0x7F000000u;
    }
    struct in6_addr v6{};
    if (::inet_pton(AF_INET6, h.c_str(), &v6) == 1) {
        if (IN6_IS_ADDR_LOOPBACK(&v6)) return true;
        if (IN6_IS_ADDR_V4MAPPED(&v6) && v6.s6_addr[12] == 127) return true;
    }
#else
    if (h == "127.0.0.1" || h == "::1") return true;
#endif
    return false;
}

bool is_loopback_http_url(const std::string& url) {
    auto scheme_pos = url.find("://");
    if (scheme_pos == std::string::npos) return false;
    if (to_lower_str(url.substr(0, scheme_pos)) != "http") return false;
    size_t host_start = scheme_pos + 3;
    size_t path_start = url.find('/', host_start);
    std::string authority = (path_start == std::string::npos)
                                ? url.substr(host_start)
                                : url.substr(host_start, path_start - host_start);
    if (authority.empty()) return false;
    std::string host;
    if (authority.front() == '[') {
        auto close_br = authority.find(']');
        if (close_br == std::string::npos) return false;
        host = authority.substr(1, close_br - 1);
    } else {
        auto colon = authority.rfind(':');
        host = (colon == std::string::npos) ? authority : authority.substr(0, colon);
    }
    return is_loopback_http_host(host);
}

bool has_credential_headers(const std::vector<std::pair<std::string, std::string>>& headers) {
    for (const auto& [k, v] : headers) {
        if (v.empty()) continue;
        std::string lk = to_lower_str(k);
        if (lk == "authorization" || lk == "x-api-key" || lk == "x-goog-api-key") {
            return true;
        }
    }
    return false;
}

} // namespace

bool is_valid_streamed_tool_call(const ToolCall& tc) {
    if (tc.name.empty()) return false;
    if (tc.arguments_json.empty()) return true;
    Json parsed;
    return Json::try_parse(tc.arguments_json, parsed) && parsed.is_object();
}

void tag_truncated_tool_call(ToolCall& tc) {
    if (tc.arguments_json.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) != 0) {
        tc.arguments_json = "__MAKO_TRUNCATED_TOOL_CALL__:" + tc.arguments_json;
    }
}

Json sanitize_tool_args_object_for_wire(const std::string& raw_args) {
    if (raw_args.empty()) {
        return Json::object();
    }
    Json parsed;
    if (raw_args.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0 ||
        !Json::try_parse(raw_args, parsed) || !parsed.is_object()) {
        Json fallback = Json::object();
        fallback["_truncated_or_invalid_arguments"] = true;
        return fallback;
    }
    return parsed;
}

namespace {

class ScopedTempHeaderFile {
    std::string path_;

public:
    ScopedTempHeaderFile() {
#ifndef _WIN32
        std::string tmpl = "/tmp/mako_curl_hdr_XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        int fd = ::mkstemp(buf.data());
        if (fd >= 0) {
            ::close(fd);
            path_.assign(buf.data());
        }
#endif
    }

    ~ScopedTempHeaderFile() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
        }
    }

    ScopedTempHeaderFile(const ScopedTempHeaderFile&) = delete;
    ScopedTempHeaderFile& operator=(const ScopedTempHeaderFile&) = delete;

    const std::string& path() const { return path_; }
};

struct CurlHeaderMeta {
    int  status_code     = 0;
    int  retry_after_sec = -1;
    bool has_status      = false;
};

CurlHeaderMeta parse_curl_header_file(const std::string& path) {
    CurlHeaderMeta meta;
    if (path.empty()) return meta;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return meta;
    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line.size() >= 9 && to_lower_str(line.substr(0, 5)) == "http/") {
            auto sp = line.find(' ');
            if (sp != std::string::npos) {
                while (sp < line.size() && line[sp] == ' ') ++sp;
                if (sp + 3 <= line.size() &&
                    line[sp] >= '0' && line[sp] <= '9' &&
                    line[sp + 1] >= '0' && line[sp + 1] <= '9' &&
                    line[sp + 2] >= '0' && line[sp + 2] <= '9') {
                    meta.status_code = (line[sp] - '0') * 100 +
                                       (line[sp + 1] - '0') * 10 +
                                       (line[sp + 2] - '0');
                    meta.retry_after_sec = -1;
                    meta.has_status      = true;
                }
            }
            continue;
        }
        auto colon = line.find(':');
        if (colon != std::string::npos) {
            std::string key = to_lower_str(trim_ws(line.substr(0, colon)));
            if (key == "retry-after") {
                meta.retry_after_sec = parse_retry_after_seconds(line.substr(colon + 1));
            }
        }
    }
    return meta;
}

bool is_transient_curl_exit_code(int code) {
    // P1-H10: Never retry curl timeout (28) or empty reply after POST (52).
    // 7: failed to connect (pre-write); 56: recv failure (kept for curl fallback compatibility).
    return code == 7 || code == 56;
}

bool is_retryable_pre_write_tls_error(const std::string& err) {
    // P1-H10: ONLY retry strictly pre-write connection errors where ZERO request bytes were sent.
    // NEVER re-POST on ambiguous post-write drops, read/send timeouts, TLS verification/version
    // errors, or cancellations!
    if (err.empty()) return false;
    if (err.find("not retried") != std::string::npos ||
        err.find("after request was sent") != std::string::npos ||
        err.find("TLS verification failed") != std::string::npos ||
        err.find("TLS protocol version") != std::string::npos ||
        err.find("TLS handshake failed") != std::string::npos ||
        err.find("Cancelled by user") != std::string::npos ||
        err.find("unsupported or malformed") != std::string::npos) {
        return false;
    }
    return err.rfind("connect failed: ", 0) == 0 ||
           err == "connect timed out" ||
           err.rfind("connection closed before send", 0) == 0 ||
           err.rfind("send failed before write: ", 0) == 0;
}

bool has_proxy_env_configured() {
    static constexpr const char* kProxyVars[] = {
        "HTTPS_PROXY", "https_proxy", "ALL_PROXY", "all_proxy"
    };
    for (const char* name : kProxyVars) {
        if (const char* v = std::getenv(name); v && *v) return true;
    }
    return false;
}

bool is_path_curl_test_stub() {
    const std::string curl_bin = resolve_system_curl_binary();
    if (curl_bin.empty()) return false;
    std::ifstream ifs(curl_bin, std::ios::binary);
    if (!ifs.is_open()) return false;
    char magic[2] = {0, 0};
    ifs.read(magic, 2);
    return ifs.gcount() == 2 && magic[0] == '#' && magic[1] == '!';
}

bool should_use_native_tls_pool(const AccountProfile& profile, const std::string& url) {
    if (!cli_detail::is_https_url(url)) return false;
    if (!profile.binary_path.empty()) return false;
    if (const char* fc = std::getenv("MAKO_FORCE_CURL"); fc && *fc && std::strcmp(fc, "0") != 0) {
        return false;
    }
    if (has_proxy_env_configured()) return false;
    if (is_path_curl_test_stub()) return false;
    return TlsHttpPool::instance().available();
}

} // namespace

// Helper to execute an HTTPS request via native TlsHttpPool (TLS 1.3 + HTTP/1.1 Keep-Alive,
// zero fork/curl, strict cert+hostname verification) with automatic fallback to hardened
// curl -q -D <hdr> -K - when libssl.so.3 is absent, MAKO_FORCE_CURL is set, or a proxy/stub is active;
// or loopback HTTP via POSIX sockets.
bool execute_native_sse_request(
    const AccountProfile& profile,
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& json_body,
    const std::function<bool(const std::string& event_name, const std::string& data_line)>& on_event,
    std::string& err_out,
    int timeout_ms) {
    err_out.clear();
    if (!cli_detail::is_https_url(url)) {
        if (has_credential_headers(headers) && !is_loopback_http_url(url)) {
            err_out = "Refusing to send API credentials over non-loopback plaintext http:// URL: " + url;
            return false;
        }
        return http_post_sse_headers(url, json_body, headers, on_event, err_out, timeout_ms);
    }

    const int kMaxRetries = detail::SingleAttemptScope::active() ? 0 : 3;

    if (should_use_native_tls_pool(profile, url)) {
        for (int attempt = 0; attempt <= kMaxRetries; ++attempt) {
            if (StreamCancelScope::is_cancelled()) {
                err_out = "Cancelled by user";
                return false;
            }
            int http_status = 0;
            int retry_after = -1;
            std::string err_body;
            std::string tls_err;
            bool emitted_any_event = false;

            bool ok = TlsHttpPool::instance().post_sse(
                url, headers, json_body,
                [&](const std::string& ev, const std::string& data) -> bool {
                    emitted_any_event = true;
                    return on_event ? on_event(ev, data) : true;
                },
                http_status, retry_after, err_body, tls_err, timeout_ms);

            if (ok) return true;

            if (http_status > 0 && (http_status < 200 || http_status >= 300)) {
                if (!emitted_any_event && is_retryable_http_status(http_status) &&
                    attempt < kMaxRetries && !StreamCancelScope::is_cancelled()) {
                    sleep_retry_backoff_ms(compute_retry_backoff_ms(attempt, retry_after));
                    continue;
                }
                err_out = extract_http_error_message(http_status, err_body);
                return false;
            }

            if (!emitted_any_event && is_retryable_pre_write_tls_error(tls_err) &&
                attempt < kMaxRetries && !StreamCancelScope::is_cancelled()) {
                sleep_retry_backoff_ms(compute_retry_backoff_ms(attempt, -1));
                continue;
            }
            err_out = !tls_err.empty() ? tls_err : extract_http_error_message(http_status, err_body);
            return false;
        }
        return false;
    }

    const std::string curl_cfg = cli_detail::build_native_curl_config(url, headers, json_body, true);
    // H1: ALWAYS invoke resolved system curl with "-q" first and ignore untrusted binary_path/extra_args.
    const std::string curl_bin = resolve_system_curl_binary();
    const IsolatedEnv env      = build_isolated_env(profile);

    for (int attempt = 0; attempt <= kMaxRetries; ++attempt) {
        if (StreamCancelScope::is_cancelled()) {
            err_out = "Cancelled by user";
            return false;
        }

        ScopedTempHeaderFile hdr_file;
        const int64_t inactivity_ms = (timeout_ms > 0 ? timeout_ms : 120000);
        const int stall_timeout_s   = static_cast<int>(std::max<int64_t>(1, inactivity_ms / 1000));
        const auto now = detail::steady_now_ms();
        const int64_t total_cap_ms = detail::SingleAttemptScope::limit(
            now + std::max<int64_t>(1800000, inactivity_ms * 15)) - now;
        if (total_cap_ms <= 0) {
            err_out = "wall_exceeded";
            return false;
        }
        const int max_time_s        = static_cast<int>(std::max<int64_t>(1800, total_cap_ms / 1000));
        std::vector<std::string> args = {
            "-q", "-sS", "-N",
            "--connect-timeout", "30",
            "--speed-time", std::to_string(stall_timeout_s),
            "--speed-limit", "1",
            "--max-time", std::to_string(max_time_s)
        };
        if (!hdr_file.path().empty()) {
            args.push_back("-D");
            args.push_back(hdr_file.path());
        }
        args.push_back("-K");
        args.push_back("-");

        std::string cur_event;
        std::string raw_body_capture;
        constexpr size_t kMaxRawCapture = 16384;
        bool emitted_any_event = false;
        bool checked_hdr_on_stream = false;
        bool non_2xx_stream = false;

        auto res = run_subprocess_streaming(
            curl_bin, args, env, curl_cfg,
            [&](const std::string& line) -> bool {
                if (raw_body_capture.size() < kMaxRawCapture) {
                    if (!raw_body_capture.empty()) raw_body_capture.push_back('\n');
                    size_t avail = kMaxRawCapture - raw_body_capture.size();
                    raw_body_capture.append(line.data(), std::min(line.size(), avail));
                }
                if (line.empty()) {
                    cur_event.clear();
                    return true;
                }
                if (line.rfind("event:", 0) == 0) {
                    cur_event = trim_ws(line.substr(6));
                    return true;
                }
                if (line.rfind("data:", 0) == 0) {
                    if (!checked_hdr_on_stream) {
                        checked_hdr_on_stream = true;
                        CurlHeaderMeta hm = parse_curl_header_file(hdr_file.path());
                        if (hm.has_status && (hm.status_code < 200 || hm.status_code >= 300)) {
                            non_2xx_stream = true;
                        }
                    }
                    if (non_2xx_stream) return true;
                    std::string payload = line.substr(5);
                    if (!payload.empty() && payload[0] == ' ') payload.erase(0, 1);
                    emitted_any_event = true;
                    return on_event ? on_event(cur_event, payload) : true;
                }
                return true;
            },
            static_cast<int>(std::min<int64_t>(total_cap_ms, 86400000)));

        CurlHeaderMeta hm = parse_curl_header_file(hdr_file.path());

        if (hm.has_status && (hm.status_code < 200 || hm.status_code >= 300)) {
            if (!emitted_any_event && is_retryable_http_status(hm.status_code) &&
                attempt < kMaxRetries && !StreamCancelScope::is_cancelled()) {
                sleep_retry_backoff_ms(compute_retry_backoff_ms(attempt, hm.retry_after_sec));
                continue;
            }
            const std::string& err_src =
                !raw_body_capture.empty() ? raw_body_capture : res.stderr_output;
            err_out = extract_http_error_message(hm.status_code, err_src);
            return false;
        }

        if (!res.error.empty()) {
            if (!emitted_any_event && !res.timed_out &&
                is_transient_curl_exit_code(res.exit_code) &&
                attempt < kMaxRetries && !StreamCancelScope::is_cancelled()) {
                sleep_retry_backoff_ms(compute_retry_backoff_ms(attempt, -1));
                continue;
            }
            if (!raw_body_capture.empty()) {
                err_out = extract_http_error_message(hm.has_status ? hm.status_code : 0, raw_body_capture);
            } else {
                err_out = res.error;
            }
            return false;
        }

        return true;
    }
    return false;
}

bool execute_native_json_request(
    const AccountProfile& profile,
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& json_body,
    std::string& body_out,
    std::string& err_out,
    int timeout_ms) {
    body_out.clear();
    err_out.clear();

    if (!cli_detail::is_https_url(url)) {
        if (has_credential_headers(headers) && !is_loopback_http_url(url)) {
            err_out = "Refusing to send API credentials over non-loopback plaintext http:// URL: " + url;
            return false;
        }
        HttpResponse resp = http_post_json_headers(url, json_body, headers, timeout_ms);
        if (!resp.error.empty()) {
            err_out = resp.error;
            return false;
        }
        if (resp.status_code < 200 || resp.status_code >= 300) {
            err_out = extract_http_error_message(resp.status_code, resp.body);
            return false;
        }
        body_out = std::move(resp.body);
        return true;
    }

    constexpr int kMaxRetries = 3; // 4 total attempts

    if (should_use_native_tls_pool(profile, url)) {
        for (int attempt = 0; attempt <= kMaxRetries; ++attempt) {
            if (StreamCancelScope::is_cancelled()) {
                err_out = "Cancelled by user";
                return false;
            }
            HttpResponse resp;
            bool ok = TlsHttpPool::instance().post_json(url, headers, json_body, resp, timeout_ms);
            if (ok && resp.status_code >= 200 && resp.status_code < 300) {
                body_out = std::move(resp.body);
                return true;
            }
            if (ok && (resp.status_code < 200 || resp.status_code >= 300)) {
                if (is_retryable_http_status(resp.status_code) &&
                    attempt < kMaxRetries && !StreamCancelScope::is_cancelled()) {
                    sleep_retry_backoff_ms(compute_retry_backoff_ms(attempt, resp.retry_after_sec));
                    continue;
                }
                err_out = extract_http_error_message(resp.status_code, resp.body);
                return false;
            }
            if (is_retryable_pre_write_tls_error(resp.error) &&
                attempt < kMaxRetries && !StreamCancelScope::is_cancelled()) {
                sleep_retry_backoff_ms(compute_retry_backoff_ms(attempt, -1));
                continue;
            }
            err_out = !resp.error.empty() ? resp.error : "HTTPS request failed";
            return false;
        }
        return false;
    }

    const std::string curl_cfg = cli_detail::build_native_curl_config(url, headers, json_body, false);
    // H1: ALWAYS invoke resolved system curl with "-q" first and ignore untrusted binary_path/extra_args.
    const std::string curl_bin = resolve_system_curl_binary();
    const IsolatedEnv env      = build_isolated_env(profile);

    for (int attempt = 0; attempt <= kMaxRetries; ++attempt) {
        if (StreamCancelScope::is_cancelled()) {
            err_out = "Cancelled by user";
            return false;
        }

        ScopedTempHeaderFile hdr_file;
        std::vector<std::string> args = {"-q", "-sS"};
        if (!hdr_file.path().empty()) {
            args.push_back("-D");
            args.push_back(hdr_file.path());
        }
        args.push_back("-K");
        args.push_back("-");

        std::string attempt_body;
        auto res = run_subprocess_streaming(
            curl_bin, args, env, curl_cfg,
            [&](const std::string& line) -> bool {
                if (!attempt_body.empty()) attempt_body.push_back('\n');
                attempt_body += line;
                return true;
            },
            timeout_ms);

        CurlHeaderMeta hm = parse_curl_header_file(hdr_file.path());

        if (hm.has_status && (hm.status_code < 200 || hm.status_code >= 300)) {
            if (is_retryable_http_status(hm.status_code) &&
                attempt < kMaxRetries && !StreamCancelScope::is_cancelled()) {
                sleep_retry_backoff_ms(compute_retry_backoff_ms(attempt, hm.retry_after_sec));
                continue;
            }
            const std::string& err_src =
                !attempt_body.empty() ? attempt_body : res.stderr_output;
            err_out = extract_http_error_message(hm.status_code, err_src);
            return false;
        }

        if (!res.error.empty()) {
            if (!res.timed_out && is_transient_curl_exit_code(res.exit_code) &&
                attempt < kMaxRetries && !StreamCancelScope::is_cancelled()) {
                sleep_retry_backoff_ms(compute_retry_backoff_ms(attempt, -1));
                continue;
            }
            if (!attempt_body.empty()) {
                err_out = extract_http_error_message(hm.has_status ? hm.status_code : 0, attempt_body);
            } else {
                err_out = res.error;
            }
            return false;
        }

        body_out = std::move(attempt_body);
        return true;
    }
    return false;
}

std::vector<NormalizedToolDef> normalize_sorted_tools(
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json) {
    auto sorted = tool_schemas_json;
    std::sort(sorted.begin(), sorted.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    std::vector<NormalizedToolDef> out;
    out.reserve(sorted.size());
    for (const auto& [name, schema_str] : sorted) {
        NormalizedToolDef td;
        td.name = name;
        Json parsed;
        if (Json::try_parse(schema_str, parsed) && parsed.is_object()) {
            if (parsed.get("type").as_str() == "function" && parsed.get("function").is_object()) {
                const Json& fn = parsed.get("function");
                if (fn.get("name").is_string() && !fn.get("name").as_str().empty()) {
                    td.name = fn.get("name").as_str();
                }
                td.description = fn.get("description").as_str();
                if (fn.get("parameters").is_object()) {
                    td.parameters = fn.get("parameters");
                }
            } else if (parsed.has("input_schema") && parsed.get("input_schema").is_object()) {
                if (parsed.get("name").is_string() && !parsed.get("name").as_str().empty()) {
                    td.name = parsed.get("name").as_str();
                }
                td.description = parsed.get("description").as_str();
                td.parameters  = parsed.get("input_schema");
            } else if (parsed.has("parameters") && parsed.get("parameters").is_object()) {
                if (parsed.get("name").is_string() && !parsed.get("name").as_str().empty()) {
                    td.name = parsed.get("name").as_str();
                }
                td.description = parsed.get("description").as_str();
                td.parameters  = parsed.get("parameters");
            } else {
                td.parameters = std::move(parsed);
            }
        } else {
            td.description = schema_str;
        }
        if (!td.parameters.is_object()) {
            Json params = Json::object();
            params["type"]       = "object";
            params["properties"] = Json::object();
            td.parameters = std::move(params);
        }
        out.push_back(std::move(td));
    }
    return out;
}

} // namespace cloud_detail

using namespace cloud_detail;

namespace cli_detail {

bool is_https_url(const std::string& url) {
    if (url.size() < 8) return false;
    std::string pfx = url.substr(0, 8);
    for (char& c : pfx) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return pfx == "https://";
}

std::string normalize_cloud_chat_url(const std::string& ep, const char* default_ep) {
    if (ep.empty()) return default_ep ? std::string(default_ep) : std::string();
    std::string base = ep;
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (ends_with_str(base, "/chat/completions")) return base;
    if (ends_with_str(base, "/openai") || ends_with_str(base, "/v1")) return base + "/chat/completions";
    return OpenAICompatProvider::chat_completions_url(base);
}

std::string build_cloud_curl_config(
    const std::string& url,
    const std::string& api_key,
    const std::string& json_body,
    bool sse,
    const std::vector<std::pair<std::string, std::string>>& extra_headers) {
    std::vector<std::pair<std::string, std::string>> hdrs;
    if (!api_key.empty()) {
        hdrs.emplace_back("Authorization", "Bearer " + api_key);
    }
    for (const auto& h : extra_headers) {
        hdrs.push_back(h);
    }
    return build_native_curl_config(url, hdrs, json_body, sse);
}

std::string CloudOpenAIProviderBase::resolve_key(const HarnessConfig& cfg) const {
    std::string key = resolve_profile_api_key(profile_);
    if (key.empty() && profile_.api_key.empty() && profile_.api_key_env.empty()) {
        key = cfg.api_key;
    }
    return key;
}

bool CloudOpenAIProviderBase::stream_chat(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    err_out.clear();
    const std::string url = normalize_cloud_chat_url(profile_.endpoint, default_endpoint());
    const std::string key = resolve_key(cfg);
    if (key.empty()) {
        err_out = std::string(display_name()) +
                  " API key is missing (configure api_key_env or api_key)";
        return false;
    }

    HarnessConfig req_cfg = apply_profile_to_config(cfg, profile_);
    if (!cfg.model_name.empty() && cfg.model_name != "local-slm") {
        req_cfg.model_name = cfg.model_name;
    }
    if (std::string(backend_name()) == "google-aistudio" &&
        req_cfg.model_name.rfind("google/", 0) == 0) {
        req_cfg.model_name = req_cfg.model_name.substr(7);
    }
    req_cfg.endpoint = url;
    req_cfg.api_key  = key;

    const MediaOutputKind mok = infer_model_output_kind(req_cfg.model_name);
    if (mok == MediaOutputKind::Image || mok == MediaOutputKind::Video) {
        std::string prompt;
        for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
            if (it->role == Role::User && !it->content.empty()) {
                prompt = it->content;
                break;
            }
        }
        const std::string out_dir =
            (req_cfg.workspace_dir.empty() ? std::string(".") : req_cfg.workspace_dir) +
            "/.harness/outputs";
        AccountProfile eff_prof = profile_;
        eff_prof.model = req_cfg.model_name;
        eff_prof.endpoint = url;
        if (eff_prof.api_key.empty()) eff_prof.api_key = key;

        MediaGenerationResult mr = (mok == MediaOutputKind::Image)
                                       ? generate_image_via_provider(eff_prof, prompt, out_dir)
                                       : generate_video_via_provider(eff_prof, prompt, out_dir);
        if (!mr.ok) {
            err_out = mr.error;
            return false;
        }

        std::string reply;
        for (const auto& path : mr.saved_paths) {
            if (!reply.empty()) reply += "\n";
            if (mok == MediaOutputKind::Image) {
                reply += "[Imagem gerada] Salva em: " + path;
            } else {
                reply += "[Video gerado] Salvo em: " + path;
            }
        }
        if (!mr.text_reply.empty()) {
            if (!reply.empty()) reply += "\n\n";
            reply += mr.text_reply;
        }
        if (on_chunk) {
            ProviderChunk text_chunk;
            text_chunk.content_delta = std::move(reply);
            on_chunk(text_chunk);

            ProviderChunk done_chunk;
            done_chunk.finish_reason = "stop";
            done_chunk.done = true;
            on_chunk(done_chunk);
        }
        return true;
    }

    if (!is_https_url(url)) {
        if (!key.empty() && !is_loopback_http_url(url)) {
            err_out = "Refusing to send API credentials over non-loopback plaintext http:// URL: " + url;
            return false;
        }
        return openai_.stream_chat(messages, tool_schemas_json, req_cfg, on_chunk, err_out);
    }

    Json req_json;
    if (std::string(backend_name()) == "openrouter" &&
        req_cfg.model_name.rfind("anthropic/", 0) == 0) {
        req_json = build_anthropic_cached_chat_request(messages, tool_schemas_json, req_cfg);
        req_json["stream"] = true;
        Json opts = Json::object();
        opts["include_usage"] = true;
        req_json["stream_options"] = std::move(opts);
    } else {
        req_json = OpenAICompatProvider::build_chat_request_json(
            messages, tool_schemas_json, req_cfg, true);
    }
    const std::string body = req_json.dump();
    std::vector<std::pair<std::string, std::string>> headers;
    if (!key.empty()) {
        headers.emplace_back("Authorization", "Bearer " + key);
    }
    for (const auto& h : extra_curl_headers()) {
        headers.push_back(h);
    }

    std::map<int, ToolCall> pending_calls;
    bool emitted_done = false;

    bool ok = execute_native_sse_request(
        profile_, url, headers, body,
        [&](const std::string& /*event_name*/, const std::string& payload) -> bool {
            return parse_openai_sse_data_line(payload, pending_calls, emitted_done, on_chunk);
        },
        err_out,
        120000);

    if (!ok) {
        return false;
    }
    if (!emitted_done) {
        ProviderChunk done_chunk;
        bool had_pending = false;
        for (auto& [idx, tc] : pending_calls) {
            if (tc.id.empty()) {
                tc.id = "call_" + std::to_string(idx);
            }
            if (tc.name.empty()) {
                if (tc.arguments_json.empty()) continue;
                tc.name = "unknown_tool";
            }
            // Premature EOF without [DONE] or finish_reason: preserve pending tool calls
            // explicitly tagged as truncated so AgentEngine feeds a Role::Tool retry error.
            tag_truncated_tool_call(tc);
            done_chunk.tool_calls.push_back(std::move(tc));
            had_pending = true;
        }
        pending_calls.clear();
        if (had_pending) {
            done_chunk.finish_reason = "length";
        }
        done_chunk.done = true;
        if (on_chunk) on_chunk(done_chunk);
    }
    return true;
}

std::string CloudOpenAIProviderBase::complete_smol(
    const std::string& prompt,
    const HarnessConfig& cfg,
    std::string& err_out) {
    err_out.clear();
    const std::string url = normalize_cloud_chat_url(profile_.endpoint, default_endpoint());
    const std::string key = resolve_key(cfg);
    if (key.empty()) {
        err_out = std::string(display_name()) +
                  " API key is missing (configure api_key_env or api_key)";
        return "";
    }

    HarnessConfig req_cfg = apply_profile_to_config(cfg, profile_);
    if (!cfg.model_name.empty() && cfg.model_name != "local-slm") {
        req_cfg.model_name = cfg.model_name;
    }
    if (std::string(backend_name()) == "google-aistudio" &&
        req_cfg.model_name.rfind("google/", 0) == 0) {
        req_cfg.model_name = req_cfg.model_name.substr(7);
    }
    req_cfg.endpoint = url;
    req_cfg.smol_endpoint = url;
    req_cfg.api_key = key;

    if (!is_https_url(url)) {
        if (!key.empty() && !is_loopback_http_url(url)) {
            err_out = "Refusing to send API credentials over non-loopback plaintext http:// URL: " + url;
            return "";
        }
        return openai_.complete_smol(prompt, req_cfg, err_out);
    }

    Json req = Json::object();
    req["model"] = req_cfg.smol_model.empty() ? req_cfg.model_name : req_cfg.smol_model;
    req["stream"] = false;
    req["temperature"] = 0.1;
    req["max_tokens"] = std::min<uint32_t>(req_cfg.max_output_tokens, 1024u);
    Json msgs = Json::array();
    Json m = Json::object();
    m["role"] = "user";
    m["content"] = prompt;
    msgs.push(std::move(m));
    req["messages"] = std::move(msgs);

    std::vector<std::pair<std::string, std::string>> headers;
    if (!key.empty()) {
        headers.emplace_back("Authorization", "Bearer " + key);
    }
    for (const auto& h : extra_curl_headers()) {
        headers.push_back(h);
    }

    std::string body_out;
    if (!execute_native_json_request(profile_, url, headers, req.dump(), body_out, err_out, 60000)) {
        return "";
    }
    Json j;
    if (!Json::try_parse(body_out, j) || !j.is_object()) {
        err_out = std::string("invalid JSON response from ") + display_name() + " smol completion";
        return "";
    }
    if (j.has("choices") && j.get("choices").is_array() && !j.get("choices").as_arr().empty()) {
        const Json& c0 = j.get("choices").as_arr()[0];
        if (c0.has("message") && c0.get("message").is_object()) {
            return c0.get("message").get("content").as_str();
        }
        if (c0.has("text")) return c0.get("text").as_str();
    }
    err_out = std::string(display_name()) + " smol completion missing choices[0].message.content";
    return "";
}

bool CloudOpenAIProviderBase::poll_status(const HarnessConfig& cfg, std::string& status_json_out) {
    Json j = Json::object();
    j["backend"] = backend_name();
    std::string mdl = profile_.model;
    if (mdl.empty()) {
        const char* def_m = default_model();
        if (def_m && *def_m && (cfg.model_name.empty() || cfg.model_name == "local-slm")) {
            mdl = def_m;
        } else {
            mdl = cfg.model_name;
        }
    }
    j["model"] = mdl;
    if (!omit_empty_profile_in_status() || !profile_.id.empty()) {
        j["profile"] = profile_.id;
    }
    status_json_out = j.dump();
    return true;
}

} // namespace cli_detail

// =============================================================================
// OpenRouter extra headers & Provider Factory (MAKO Nativo Puro)
// =============================================================================
std::vector<std::pair<std::string, std::string>> OpenRouterProvider::extra_curl_headers() const {
    return {
        {"HTTP-Referer", "https://warp-harness.local"},
        {"X-Title", "warp-harness"}
    };
}

std::shared_ptr<LlmProvider> create_provider_for_profile(const AccountProfile& profile) {
    switch (profile.kind) {
        case ProfileKind::WarpGrid:
            return std::make_shared<WarpGridProvider>();
        case ProfileKind::OpenAICompat:
            if (is_anthropic_native_profile(profile)) {
                return std::make_shared<AnthropicNativeProvider>(profile);
            }
            if (is_openai_responses_native_profile(profile)) {
                return std::make_shared<OpenAIResponsesNativeProvider>(profile);
            }
            if (is_vertex_gemini_native_profile(profile)) {
                return std::make_shared<GoogleVertexGeminiNativeProvider>(profile);
            }
            return std::make_shared<OpenAICompatProvider>();
        case ProfileKind::GoogleAIStudio:
            if (is_vertex_gemini_native_profile(profile)) {
                return std::make_shared<GoogleVertexGeminiNativeProvider>(profile);
            }
            return std::make_shared<GoogleAIStudioProvider>(profile);
        case ProfileKind::OpenRouter:
            return std::make_shared<OpenRouterProvider>(profile);
        case ProfileKind::DeepInfra:
            return std::make_shared<DeepInfraProvider>(profile);
        case ProfileKind::ClaudeCli:
        case ProfileKind::AgyCli:
        case ProfileKind::CodexCli:
            // Decision 5B: MAKO Nativo Puro NEVER spawns hidden CLI wrappers masquerading as native harness.
            return std::make_shared<RejectedLegacyCliProvider>(profile);
        case ProfileKind::Mock:
            return std::make_shared<MockProvider>();
    }
    return std::make_shared<OpenAICompatProvider>();
}

} // namespace wh
