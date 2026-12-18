#include "harness/cli_providers.hpp"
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

namespace {

uint32_t clamp_u32_cloud(int64_t v) {
    return v <= 0 ? 0u : static_cast<uint32_t>(v);
}

bool ends_with_str(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string to_lower_str(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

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

std::string sanitize_tool_args_json_for_wire(const std::string& raw_args) {
    if (raw_args.empty()) {
        return "{}";
    }
    Json parsed;
    if (raw_args.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0 ||
        !Json::try_parse(raw_args, parsed) || !parsed.is_object()) {
        Json fallback = Json::object();
        fallback["_truncated_or_invalid_arguments"] = true;
        return fallback.dump();
    }
    return raw_args;
}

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
    int timeout_ms = 120000) {
    err_out.clear();
    if (!cli_detail::is_https_url(url)) {
        if (has_credential_headers(headers) && !is_loopback_http_url(url)) {
            err_out = "Refusing to send API credentials over non-loopback plaintext http:// URL: " + url;
            return false;
        }
        return http_post_sse_headers(url, json_body, headers, on_event, err_out, timeout_ms);
    }

    constexpr int kMaxRetries = 3; // 4 total attempts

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
        const int64_t total_cap_ms  = std::max<int64_t>(1800000, inactivity_ms * 15);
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
    int timeout_ms = 60000) {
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

struct NormalizedToolDef {
    std::string name;
    std::string description;
    Json        parameters;
};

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

} // namespace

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
// 1. AnthropicNativeProvider (https://api.anthropic.com/v1/messages)
// =============================================================================
std::string AnthropicNativeProvider::resolve_key(const HarnessConfig& cfg) const {
    std::string key = resolve_profile_api_key(profile_);
    if (key.empty() && profile_.api_key.empty() && profile_.api_key_env.empty()) {
        auto it = profile_.env_overrides.find("ANTHROPIC_API_KEY");
        if (it != profile_.env_overrides.end() && !it->second.empty()) {
            key = it->second;
        } else if (const char* v = std::getenv("ANTHROPIC_API_KEY"); v && *v) {
            key = v;
        } else {
            key = cfg.api_key;
        }
    }
    return key;
}

std::string AnthropicNativeProvider::resolve_endpoint() const {
    if (profile_.endpoint.empty()) return kDefaultAnthropicEndpoint;
    std::string ep = profile_.endpoint;
    while (!ep.empty() && ep.back() == '/') ep.pop_back();
    if (ends_with_str(ep, "/v1/messages") || ends_with_str(ep, "/messages")) return ep;
    if (ends_with_str(ep, "/v1")) return ep + "/messages";
    return ep + "/v1/messages";
}

Json AnthropicNativeProvider::build_messages_request_json(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    bool stream,
    const CompletionOptions& opts) {
    auto make_ephemeral_cc = []() {
        Json cc = Json::object();
        cc["type"] = "ephemeral";
        return cc;
    };

    Json req = Json::object();
    req["model"]       = cfg.model_name.empty() ? std::string(kDefaultAnthropicModel) : cfg.model_name;
    req["max_tokens"]  = cfg.max_output_tokens > 0 ? cfg.max_output_tokens : 8192u;
    req["temperature"] = static_cast<double>(cfg.temperature);
    req["stream"]      = stream;

    // Zone 1 frozen system prefix blocks.
    std::vector<std::string> sys_texts;
    std::vector<const Message*> conv_msgs;
    for (const auto& m : messages) {
        if (m.role == Role::System) {
            if (!m.content.empty()) {
                sys_texts.push_back(m.content);
            }
        } else {
            conv_msgs.push_back(&m);
        }
    }

    if (!sys_texts.empty()) {
        Json sys_blocks = Json::array();
        for (size_t i = 0; i < sys_texts.size(); ++i) {
            Json blk = Json::object();
            blk["type"] = "text";
            blk["text"] = sys_texts[i];
            if (opts.cache_write && i + 1 == sys_texts.size()) {
                blk["cache_control"] = make_ephemeral_cc();
            }
            sys_blocks.push(std::move(blk));
        }
        req["system"] = std::move(sys_blocks);
    }

    // Tools sorted deterministically by name; cache_control breakpoint on last tool when cache_write == true.
    if (!tool_schemas_json.empty()) {
        auto tools_norm = normalize_sorted_tools(tool_schemas_json);
        Json tools_arr = Json::array();
        for (size_t i = 0; i < tools_norm.size(); ++i) {
            Json jt = Json::object();
            jt["name"]         = tools_norm[i].name;
            jt["description"]  = tools_norm[i].description;
            jt["input_schema"] = std::move(tools_norm[i].parameters);
            if (opts.cache_write && i + 1 == tools_norm.size()) {
                jt["cache_control"] = make_ephemeral_cc();
            }
            tools_arr.push(std::move(jt));
        }
        req["tools"] = std::move(tools_arr);
    }

    // Conversation messages (Anthropic Messages API format).
    Json msg_arr = Json::array();
    const int rolling_bp_idx = (opts.cache_write && conv_msgs.size() >= 2)
                                   ? static_cast<int>(conv_msgs.size() - 2)
                                   : -1;

    for (size_t i = 0; i < conv_msgs.size(); ++i) {
        const Message& m = *conv_msgs[i];
        const bool mark_bp = (static_cast<int>(i) == rolling_bp_idx);

        Json jm = Json::object();
        if (m.role == Role::Tool) {
            jm["role"] = "user";
            Json blocks = Json::array();
            Json tr = Json::object();
            tr["type"]        = "tool_result";
            tr["tool_use_id"] = m.tool_call_id;
            tr["content"]     = m.content;
            if (mark_bp) tr["cache_control"] = make_ephemeral_cc();
            blocks.push(std::move(tr));
            jm["content"] = std::move(blocks);
        } else if (m.role == Role::Assistant && !m.tool_calls.empty()) {
            jm["role"] = "assistant";
            Json blocks = Json::array();
            if (!m.content.empty()) {
                Json tb = Json::object();
                tb["type"] = "text";
                tb["text"] = m.content;
                blocks.push(std::move(tb));
            }
            for (size_t ti = 0; ti < m.tool_calls.size(); ++ti) {
                const auto& tc = m.tool_calls[ti];
                Json tu = Json::object();
                tu["type"]  = "tool_use";
                tu["id"]    = tc.id;
                tu["name"]  = tc.name;
                tu["input"] = sanitize_tool_args_object_for_wire(tc.arguments_json);
                if (mark_bp && ti + 1 == m.tool_calls.size()) {
                    tu["cache_control"] = make_ephemeral_cc();
                }
                blocks.push(std::move(tu));
            }
            jm["content"] = std::move(blocks);
        } else {
            jm["role"] = (m.role == Role::Assistant) ? "assistant" : "user";
            if (mark_bp) {
                Json blocks = Json::array();
                Json tb = Json::object();
                tb["type"]          = "text";
                tb["text"]          = m.content;
                tb["cache_control"] = make_ephemeral_cc();
                blocks.push(std::move(tb));
                jm["content"] = std::move(blocks);
            } else {
                jm["content"] = m.content;
            }
        }
        msg_arr.push(std::move(jm));
    }
    req["messages"] = std::move(msg_arr);
    return req;
}

bool AnthropicNativeProvider::stream_chat_with_options(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const CompletionOptions& opts,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    err_out.clear();
    const std::string key = resolve_key(cfg);
    if (key.empty()) {
        err_out = "Anthropic Native API key is missing (set ANTHROPIC_API_KEY or configure api_key_env). "
                  "Note: Anthropic Terms of Service prohibit third-party harnesses from using Claude Pro/Max "
                  "consumer OAuth sessions — use an official ANTHROPIC_API_KEY or OpenRouter.";
        return false;
    }

    HarnessConfig req_cfg = apply_profile_to_config(cfg, profile_);
    if (!cfg.model_name.empty() && cfg.model_name != "local-slm") {
        req_cfg.model_name = cfg.model_name;
    }
    if (req_cfg.model_name.rfind("anthropic/", 0) == 0) {
        req_cfg.model_name = req_cfg.model_name.substr(10);
    }
    if (req_cfg.model_name.empty() || req_cfg.model_name == "local-slm") {
        req_cfg.model_name = kDefaultAnthropicModel;
    }
    const std::string url  = resolve_endpoint();
    const std::string body = build_messages_request_json(
                                 messages, tool_schemas_json, req_cfg, true, opts)
                                 .dump();

    const std::vector<std::pair<std::string, std::string>> headers = {
        {"x-api-key", key},
        {"anthropic-version", kDefaultAnthropicVersion}
    };

    AnthropicCacheUsage acc{};
    bool saw_usage = false;
    bool emitted_usage = false;
    bool emitted_done = false;
    std::string sse_err;
    std::map<int, ToolCall> pending_calls;

    auto update_usage_from_obj = [&](const Json& u) {
        if (!u.is_object()) return;
        if (u.has("input_tokens")) {
            acc.input_tokens = clamp_u32_cloud(u.get("input_tokens").as_int(0));
            saw_usage = true;
        }
        if (u.has("cache_creation_input_tokens")) {
            acc.cache_creation_input_tokens = clamp_u32_cloud(u.get("cache_creation_input_tokens").as_int(0));
            saw_usage = true;
        }
        if (u.has("cache_read_input_tokens")) {
            acc.cache_read_input_tokens = clamp_u32_cloud(u.get("cache_read_input_tokens").as_int(0));
            saw_usage = true;
        }
        if (u.has("output_tokens")) {
            acc.output_tokens = clamp_u32_cloud(u.get("output_tokens").as_int(0));
            saw_usage = true;
        }
    };

    auto to_usage_stats = [&]() -> UsageStats {
        UsageStats u;
        u.prompt_tokens     = acc.input_tokens + acc.cache_creation_input_tokens + acc.cache_read_input_tokens;
        u.cached_tokens     = acc.cache_read_input_tokens;
        u.completion_tokens = acc.output_tokens;
        return u;
    };

    bool truncated_finish = false;
    auto flush_tools = [&](ProviderChunk& chunk, bool is_truncated = false) {
        const bool truncated_now = is_truncated || truncated_finish;
        for (auto& [idx, tc] : pending_calls) {
            if (tc.id.empty()) {
                tc.id = "toolu_" + std::to_string(idx);
            }
            if (tc.name.empty()) {
                if (tc.arguments_json.empty()) continue;
                tc.name = "unknown_tool";
            }
            if (truncated_now || !is_valid_streamed_tool_call(tc)) {
                tag_truncated_tool_call(tc);
            }
            chunk.tool_calls.push_back(std::move(tc));
        }
        pending_calls.clear();
    };

    bool ok = execute_native_sse_request(
        profile_, url, headers, body,
        [&](const std::string& event_name, const std::string& data_line) -> bool {
            if (data_line.empty()) return true;
            Json obj;
            if (!Json::try_parse(data_line, obj) || !obj.is_object()) return true;

            std::string ev = obj.get("type").as_str();
            if (ev.empty()) ev = event_name;

            if (ev == "error") {
                if (obj.get("error").is_object()) {
                    sse_err = obj.get("error").get("message").as_str("Anthropic SSE error");
                } else {
                    sse_err = "Anthropic SSE error";
                }
                return false;
            }
            if (ev == "message_start") {
                if (obj.get("message").is_object() && obj.get("message").get("usage").is_object()) {
                    update_usage_from_obj(obj.get("message").get("usage"));
                }
                return true;
            }
            if (ev == "content_block_start") {
                const int idx = static_cast<int>(obj.get("index").as_int(0));
                if (obj.get("content_block").is_object()) {
                    const Json& cb = obj.get("content_block");
                    if (cb.get("type").as_str() == "tool_use") {
                        ToolCall& tc = pending_calls[idx];
                        tc.id   = cb.get("id").as_str();
                        tc.name = cb.get("name").as_str();
                    }
                }
                return true;
            }
            if (ev == "content_block_delta") {
                if (!obj.get("delta").is_object()) return true;
                const Json& delta = obj.get("delta");
                const std::string dtype = delta.get("type").as_str();
                if (dtype == "text_delta") {
                    ProviderChunk c;
                    c.content_delta = delta.get("text").as_str();
                    if (!c.content_delta.empty() && on_chunk) on_chunk(c);
                } else if (dtype == "thinking_delta") {
                    ProviderChunk c;
                    c.reasoning_delta = delta.get("thinking").as_str();
                    if (!c.reasoning_delta.empty() && on_chunk) on_chunk(c);
                } else if (dtype == "input_json_delta") {
                    const int idx = static_cast<int>(obj.get("index").as_int(0));
                    pending_calls[idx].arguments_json += delta.get("partial_json").as_str();
                }
                return true;
            }
            if (ev == "message_delta") {
                if (obj.get("usage").is_object()) {
                    update_usage_from_obj(obj.get("usage"));
                }
                ProviderChunk c;
                bool emit = false;
                if (obj.get("delta").is_object()) {
                    std::string sr = obj.get("delta").get("stop_reason").as_str();
                    if (!sr.empty()) {
                        const bool is_trunc = (sr == "max_tokens" || sr == "length");
                        if (is_trunc) truncated_finish = true;
                        if (sr == "end_turn") sr = "stop";
                        else if (sr == "tool_use") sr = "tool_calls";
                        c.finish_reason = std::move(sr);
                        flush_tools(c, is_trunc);
                        emit = true;
                    }
                }
                if (saw_usage) {
                    c.has_usage = true;
                    c.usage = to_usage_stats();
                    emitted_usage = true;
                    emit = true;
                }
                if (emit && on_chunk) on_chunk(c);
                return true;
            }
            if (ev == "message_stop") {
                ProviderChunk fin;
                flush_tools(fin);
                if (saw_usage && !emitted_usage) {
                    fin.has_usage = true;
                    fin.usage = to_usage_stats();
                    emitted_usage = true;
                }
                fin.done = true;
                emitted_done = true;
                if (on_chunk) on_chunk(fin);
                return false;
            }
            return true;
        },
        err_out,
        120000);

    {
        std::lock_guard<std::mutex> lk(mu_);
        last_usage_ = acc;
    }

    if (!sse_err.empty()) {
        err_out = sse_err;
        return false;
    }
    if (!ok) return false;
    if (!emitted_done) {
        ProviderChunk fin;
        const bool had_pending = !pending_calls.empty();
        flush_tools(fin, had_pending);
        if (had_pending && !fin.tool_calls.empty()) {
            fin.finish_reason = "length";
        }
        if (saw_usage && !emitted_usage) {
            fin.has_usage = true;
            fin.usage = to_usage_stats();
        }
        fin.done = true;
        if (on_chunk) on_chunk(fin);
    }
    return true;
}

bool AnthropicNativeProvider::stream_chat(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    return stream_chat_with_options(
        messages, tool_schemas_json, cfg, CompletionOptions{}, on_chunk, err_out);
}

std::string AnthropicNativeProvider::complete_smol(
    const std::string& prompt,
    const HarnessConfig& cfg,
    std::string& err_out) {
    err_out.clear();
    const std::string key = resolve_key(cfg);
    if (key.empty()) {
        err_out = "Anthropic Native API key is missing (set ANTHROPIC_API_KEY or configure api_key_env). "
                  "Note: Anthropic Terms of Service prohibit third-party harnesses from using Claude Pro/Max "
                  "consumer OAuth sessions — use an official ANTHROPIC_API_KEY or OpenRouter.";
        return "";
    }

    HarnessConfig req_cfg = apply_profile_to_config(cfg, profile_);
    if (!req_cfg.smol_model.empty()) req_cfg.model_name = req_cfg.smol_model;
    if (req_cfg.model_name.empty() || req_cfg.model_name == "local-slm") {
        req_cfg.model_name = kDefaultAnthropicModel;
    }
    req_cfg.temperature = 0.1f;
    req_cfg.max_output_tokens = std::min<uint32_t>(req_cfg.max_output_tokens, 1024u);

    Message u;
    u.role = Role::User;
    u.content = prompt;

    // Auxiliary/smol call: cache_write = false so no cache_control breakpoint is emitted!
    CompletionOptions smol_opts = CompletionOptions::background_no_cache_write();
    const std::string body = build_messages_request_json({u}, {}, req_cfg, false, smol_opts).dump();
    const std::string url  = resolve_endpoint();
    const std::vector<std::pair<std::string, std::string>> headers = {
        {"x-api-key", key},
        {"anthropic-version", kDefaultAnthropicVersion}
    };

    std::string resp_body;
    if (!execute_native_json_request(profile_, url, headers, body, resp_body, err_out, 60000)) {
        return "";
    }
    Json j;
    if (!Json::try_parse(resp_body, j) || !j.is_object()) {
        err_out = "invalid JSON response from Anthropic smol completion";
        return "";
    }
    if (j.get("content").is_array()) {
        std::string out;
        for (const auto& blk : j.get("content").as_arr()) {
            if (blk.is_object() && blk.get("type").as_str() == "text") {
                out += blk.get("text").as_str();
            }
        }
        if (!out.empty()) return out;
    }
    err_out = "Anthropic smol completion response missing text content";
    return "";
}

bool AnthropicNativeProvider::poll_status(const HarnessConfig& cfg, std::string& status_json_out) {
    Json j = Json::object();
    j["backend"] = "anthropic-native";
    std::string mdl = profile_.model;
    if (mdl.empty()) {
        mdl = (!cfg.model_name.empty() && cfg.model_name != "local-slm")
                  ? cfg.model_name
                  : std::string(kDefaultAnthropicModel);
    }
    j["model"] = mdl;
    if (!profile_.id.empty()) j["profile"] = profile_.id;
    if (resolve_key(cfg).empty()) {
        j["auth_note"] = "Missing ANTHROPIC_API_KEY. Anthropic ToS prohibits third-party harnesses from using "
                         "Claude Pro/Max consumer OAuth sessions — use ANTHROPIC_API_KEY or OpenRouter.";
    }
    status_json_out = j.dump();
    return true;
}

// =============================================================================
// 2. OpenAIResponsesNativeProvider (/v1/responses & /v1/chat/completions)
// =============================================================================
std::string OpenAIResponsesNativeProvider::resolve_key(const HarnessConfig& cfg) const {
    std::string key = resolve_profile_api_key(profile_);
    if (key.empty() && profile_.api_key.empty() && profile_.api_key_env.empty()) {
        auto it = profile_.env_overrides.find("OPENAI_API_KEY");
        if (it != profile_.env_overrides.end() && !it->second.empty()) {
            key = it->second;
        } else if (const char* v = std::getenv("OPENAI_API_KEY"); v && *v) {
            key = v;
        } else {
            key = cfg.api_key;
        }
    }
    return key;
}

std::string OpenAIResponsesNativeProvider::normalize_endpoint(const std::string& ep) {
    if (ep.empty()) return kDefaultOpenAIResponsesEndpoint;
    std::string base = ep;
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (ends_with_str(base, "/v1/responses") || ends_with_str(base, "/responses") ||
        ends_with_str(base, "/v1/chat/completions") || ends_with_str(base, "/chat/completions")) {
        return base;
    }
    if (ends_with_str(base, "/v1")) return base + "/responses";
    return base + "/v1/responses";
}

std::string OpenAIResponsesNativeProvider::derive_prompt_cache_key(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const std::string& model) {
    Sha256 h;
    h.update("mako-v4-oai-prefix\n");
    h.update(model);
    h.update("\n");
    for (const auto& m : messages) {
        if (m.role == Role::System) {
            h.update("SYS:");
            h.update(m.content);
            h.update("\n");
        }
    }
    auto sorted = tool_schemas_json;
    std::sort(sorted.begin(), sorted.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [name, schema] : sorted) {
        h.update("TOOL:");
        h.update(name);
        h.update(":");
        h.update(schema);
        h.update("\n");
    }
    return "mako-pfx-" + Sha256::hex(h.finalize(), 32);
}

Json OpenAIResponsesNativeProvider::build_responses_request_json(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    bool stream,
    bool store,
    const CompletionOptions& opts,
    const std::string& endpoint_hint) {
    const std::string model =
        cfg.model_name.empty() ? std::string(kDefaultOpenAIModel) : cfg.model_name;
    const bool use_chat_completions = ends_with_str(endpoint_hint, "/chat/completions");

    std::string cache_key;
    if (opts.cache_write) {
        cache_key = opts.cache_key.empty()
                        ? derive_prompt_cache_key(messages, tool_schemas_json, model)
                        : opts.cache_key;
    }

    if (use_chat_completions) {
        HarnessConfig c = cfg;
        c.model_name = model;
        CompletionOptions co = opts;
        co.cache_key = cache_key;
        Json req = OpenAICompatProvider::build_chat_request_json(messages, tool_schemas_json, c, stream, co);
        req["store"] = store;
        if (!cache_key.empty()) req["prompt_cache_key"] = cache_key;
        return req;
    }

    Json req = Json::object();
    req["model"]             = model;
    req["stream"]            = stream;
    req["store"]             = store;
    req["temperature"]       = static_cast<double>(cfg.temperature);
    req["max_output_tokens"] = cfg.max_output_tokens > 0 ? cfg.max_output_tokens : 8192u;
    if (!cache_key.empty()) {
        req["prompt_cache_key"] = cache_key;
    }

    Json input = Json::array();
    for (const auto& m : messages) {
        if (m.role == Role::Tool) {
            Json item = Json::object();
            item["type"]    = "function_call_output";
            item["call_id"] = m.tool_call_id;
            item["output"]  = m.content;
            input.push(std::move(item));
            continue;
        }
        Json item = Json::object();
        item["role"]    = (m.role == Role::System) ? "developer" : role_name(m.role);
        item["content"] = m.content;
        input.push(std::move(item));

        if (m.role == Role::Assistant && !m.tool_calls.empty()) {
            for (const auto& tc : m.tool_calls) {
                Json fc = Json::object();
                fc["type"]      = "function_call";
                fc["call_id"]   = tc.id;
                fc["name"]      = tc.name;
                fc["arguments"] = sanitize_tool_args_json_for_wire(tc.arguments_json);
                input.push(std::move(fc));
            }
        }
    }
    req["input"] = std::move(input);

    if (!tool_schemas_json.empty()) {
        auto tools_norm = normalize_sorted_tools(tool_schemas_json);
        Json tools_arr = Json::array();
        for (auto& td : tools_norm) {
            Json jt = Json::object();
            jt["type"]        = "function";
            jt["name"]        = td.name;
            jt["description"] = td.description;
            jt["parameters"]  = std::move(td.parameters);
            tools_arr.push(std::move(jt));
        }
        req["tools"] = std::move(tools_arr);
    }
    return req;
}

bool OpenAIResponsesNativeProvider::stream_chat_with_options(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const CompletionOptions& opts,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    err_out.clear();
    const std::string key = resolve_key(cfg);
    if (key.empty()) {
        err_out = "OpenAI Native API key is missing (set OPENAI_API_KEY or configure api_key_env)";
        return false;
    }

    HarnessConfig req_cfg = apply_profile_to_config(cfg, profile_);
    if (!cfg.model_name.empty() && cfg.model_name != "local-slm") {
        req_cfg.model_name = cfg.model_name;
    }
    if (req_cfg.model_name.rfind("openai/", 0) == 0) {
        req_cfg.model_name = req_cfg.model_name.substr(7);
    }
    if (req_cfg.model_name.empty() || req_cfg.model_name == "local-slm") {
        req_cfg.model_name = kDefaultOpenAIModel;
    }
    const std::string url  = normalize_endpoint(profile_.endpoint);
    const std::string body = build_responses_request_json(
                                 messages, tool_schemas_json, req_cfg, true, store_, opts, url)
                                 .dump();

    const std::vector<std::pair<std::string, std::string>> headers = {
        {"Authorization", "Bearer " + key}
    };

    std::map<int, ToolCall> pending_calls;
    std::map<std::string, int> call_item_to_idx;
    int next_call_idx = 0;
    bool emitted_done = false;
    std::string sse_err;

    bool truncated_finish = false;
    auto flush_tools = [&](ProviderChunk& chunk, bool is_truncated = false) {
        const bool truncated_now = is_truncated || truncated_finish;
        for (auto& [idx, tc] : pending_calls) {
            if (tc.id.empty()) {
                tc.id = "call_" + std::to_string(idx);
            }
            if (tc.name.empty()) {
                if (tc.arguments_json.empty()) continue;
                tc.name = "unknown_tool";
            }
            if (truncated_now || !is_valid_streamed_tool_call(tc)) {
                tag_truncated_tool_call(tc);
            }
            chunk.tool_calls.push_back(std::move(tc));
        }
        pending_calls.clear();
    };

    bool ok = execute_native_sse_request(
        profile_, url, headers, body,
        [&](const std::string& event_name, const std::string& data_line) -> bool {
            if (data_line.empty()) return true;
            if (data_line == "[DONE]") {
                ProviderChunk fin;
                flush_tools(fin);
                fin.done = true;
                emitted_done = true;
                if (on_chunk) on_chunk(fin);
                return false;
            }

            Json obj;
            if (!Json::try_parse(data_line, obj) || !obj.is_object()) return true;

            // Chat Completions SSE fallback if endpoint is /chat/completions
            if (obj.has("choices")) {
                return cli_detail::parse_openai_sse_data_line(data_line, pending_calls, emitted_done, on_chunk);
            }

            std::string ev = obj.get("type").as_str();
            if (ev.empty()) ev = event_name;

            if (ev == "error" || ev == "response.failed") {
                if (obj.get("error").is_object()) {
                    sse_err = obj.get("error").get("message").as_str("OpenAI Responses SSE error");
                } else if (obj.get("response").is_object() && obj.get("response").get("error").is_object()) {
                    sse_err = obj.get("response").get("error").get("message").as_str("OpenAI Responses failed");
                } else {
                    sse_err = "OpenAI Responses SSE error";
                }
                return false;
            }
            if (ev == "response.output_text.delta") {
                ProviderChunk c;
                c.content_delta = obj.get("delta").as_str();
                if (!c.content_delta.empty() && on_chunk) on_chunk(c);
                return true;
            }
            if (ev == "response.reasoning_summary_text.delta" || ev == "response.reasoning.delta") {
                ProviderChunk c;
                c.reasoning_delta = obj.get("delta").as_str();
                if (!c.reasoning_delta.empty() && on_chunk) on_chunk(c);
                return true;
            }
            if (ev == "response.output_item.added") {
                if (obj.get("item").is_object() && obj.get("item").get("type").as_str() == "function_call") {
                    const Json& item = obj.get("item");
                    const std::string item_id = item.get("id").as_str();
                    int idx = next_call_idx++;
                    if (!item_id.empty()) call_item_to_idx[item_id] = idx;
                    ToolCall& tc = pending_calls[idx];
                    tc.id   = item.get("call_id").as_str(item_id);
                    tc.name = item.get("name").as_str();
                }
                return true;
            }
            if (ev == "response.function_call_arguments.delta") {
                const std::string item_id = obj.get("item_id").as_str();
                int idx = 0;
                auto it = call_item_to_idx.find(item_id);
                if (it != call_item_to_idx.end()) {
                    idx = it->second;
                } else {
                    idx = static_cast<int>(obj.get("output_index").as_int(0));
                }
                pending_calls[idx].arguments_json += obj.get("delta").as_str();
                return true;
            }
            if (ev == "response.incomplete") {
                truncated_finish = true;
                ProviderChunk fin;
                flush_tools(fin, true);
                fin.finish_reason = "length";
                const Json* usage_obj = nullptr;
                if (obj.get("response").is_object() && obj.get("response").get("usage").is_object()) {
                    usage_obj = &obj.get("response").get("usage");
                } else if (obj.get("usage").is_object()) {
                    usage_obj = &obj.get("usage");
                }
                if (usage_obj && cli_detail::parse_usage_json(*usage_obj, fin.usage, false)) {
                    fin.has_usage = true;
                }
                fin.done = true;
                emitted_done = true;
                if (on_chunk) on_chunk(fin);
                return false;
            }
            if (ev == "response.completed") {
                bool is_max_out = false;
                if (obj.get("response").is_object()) {
                    const Json& resp = obj.get("response");
                    if (resp.get("status").as_str() == "incomplete") is_max_out = true;
                    if (resp.get("incomplete_details").is_object() &&
                        resp.get("incomplete_details").get("reason").as_str() == "max_output_tokens") {
                        is_max_out = true;
                    }
                }
                if (is_max_out) truncated_finish = true;
                ProviderChunk fin;
                flush_tools(fin, is_max_out);
                fin.finish_reason = is_max_out ? "length" : (!fin.tool_calls.empty() ? "tool_calls" : "stop");
                const Json* usage_obj = nullptr;
                if (obj.get("response").is_object() && obj.get("response").get("usage").is_object()) {
                    usage_obj = &obj.get("response").get("usage");
                } else if (obj.get("usage").is_object()) {
                    usage_obj = &obj.get("usage");
                }
                if (usage_obj && cli_detail::parse_usage_json(*usage_obj, fin.usage, false)) {
                    fin.has_usage = true;
                }
                fin.done = true;
                emitted_done = true;
                if (on_chunk) on_chunk(fin);
                return false;
            }
            return true;
        },
        err_out,
        120000);

    if (!sse_err.empty()) {
        err_out = sse_err;
        return false;
    }
    if (!ok) return false;
    if (!emitted_done) {
        ProviderChunk fin;
        const bool had_pending = !pending_calls.empty();
        flush_tools(fin, had_pending);
        if (had_pending && !fin.tool_calls.empty()) {
            fin.finish_reason = "length";
        }
        fin.done = true;
        if (on_chunk) on_chunk(fin);
    }
    return true;
}

bool OpenAIResponsesNativeProvider::stream_chat(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    return stream_chat_with_options(
        messages, tool_schemas_json, cfg, CompletionOptions{}, on_chunk, err_out);
}

std::string OpenAIResponsesNativeProvider::complete_smol(
    const std::string& prompt,
    const HarnessConfig& cfg,
    std::string& err_out) {
    err_out.clear();
    const std::string key = resolve_key(cfg);
    if (key.empty()) {
        err_out = "OpenAI Native API key is missing (set OPENAI_API_KEY or configure api_key_env)";
        return "";
    }

    HarnessConfig req_cfg = apply_profile_to_config(cfg, profile_);
    if (!req_cfg.smol_model.empty()) req_cfg.model_name = req_cfg.smol_model;
    if (req_cfg.model_name.empty() || req_cfg.model_name == "local-slm") {
        req_cfg.model_name = kDefaultOpenAIModel;
    }
    req_cfg.temperature = 0.1f;
    req_cfg.max_output_tokens = std::min<uint32_t>(req_cfg.max_output_tokens, 1024u);

    Message u;
    u.role = Role::User;
    u.content = prompt;

    const std::string url = normalize_endpoint(profile_.endpoint);
    const std::string body = build_responses_request_json(
                                 {u}, {}, req_cfg, false, /*store=*/false,
                                 CompletionOptions::background_no_cache_write(), url)
                                 .dump();
    const std::vector<std::pair<std::string, std::string>> headers = {
        {"Authorization", "Bearer " + key}
    };

    std::string resp_body;
    if (!execute_native_json_request(profile_, url, headers, body, resp_body, err_out, 60000)) {
        return "";
    }
    Json j;
    if (!Json::try_parse(resp_body, j) || !j.is_object()) {
        err_out = "invalid JSON response from OpenAI Responses smol completion";
        return "";
    }
    if (j.get("output_text").is_string() && !j.get("output_text").as_str().empty()) {
        return j.get("output_text").as_str();
    }
    if (j.get("output").is_array()) {
        std::string out;
        for (const auto& item : j.get("output").as_arr()) {
            if (!item.is_object()) continue;
            if (item.get("content").is_array()) {
                for (const auto& c : item.get("content").as_arr()) {
                    if (c.is_object() && c.get("text").is_string()) {
                        out += c.get("text").as_str();
                    }
                }
            } else if (item.get("text").is_string()) {
                out += item.get("text").as_str();
            }
        }
        if (!out.empty()) return out;
    }
    if (j.get("choices").is_array() && !j.get("choices").as_arr().empty()) {
        const Json& c0 = j.get("choices").as_arr()[0];
        if (c0.get("message").is_object()) return c0.get("message").get("content").as_str();
    }
    err_out = "OpenAI Responses smol completion response missing text output";
    return "";
}

bool OpenAIResponsesNativeProvider::poll_status(const HarnessConfig& cfg, std::string& status_json_out) {
    Json j = Json::object();
    j["backend"] = "openai-responses-native";
    std::string mdl = profile_.model;
    if (mdl.empty()) {
        mdl = (!cfg.model_name.empty() && cfg.model_name != "local-slm")
                  ? cfg.model_name
                  : std::string(kDefaultOpenAIModel);
    }
    j["model"] = mdl;
    j["store"] = store_;
    if (!profile_.id.empty()) j["profile"] = profile_.id;
    status_json_out = j.dump();
    return true;
}

// =============================================================================
// 3. GoogleVertexGeminiNativeProvider (Gemini API key OR Official Vertex AI ADC)
// =============================================================================
std::string GoogleVertexGeminiNativeProvider::lookup_setting(const std::string& key) const {
    auto it = profile_.env_overrides.find(key);
    if (it != profile_.env_overrides.end() && !it->second.empty()) {
        return it->second;
    }
    const char* v = std::getenv(key.c_str());
    return (v && *v) ? std::string(v) : std::string{};
}

std::string GoogleVertexGeminiNativeProvider::resolve_api_key(const HarnessConfig& cfg) const {
    std::string key = resolve_profile_api_key(profile_);
    if (key.empty() && profile_.api_key.empty() && profile_.api_key_env.empty()) {
        key = lookup_setting("GEMINI_API_KEY");
        if (key.empty()) key = lookup_setting("GOOGLE_API_KEY");
        if (key.empty()) key = cfg.api_key;
    }
    return key;
}

GoogleAuthMode GoogleVertexGeminiNativeProvider::resolve_auth_mode(const HarnessConfig& cfg) const {
    if (auth_mode_ != GoogleAuthMode::Auto) return auth_mode_;

    const std::string ep_low = to_lower_str(profile_.endpoint);
    if (ep_low.find("aiplatform.googleapis.com") != std::string::npos) {
        return GoogleAuthMode::VertexAIAdc;
    }
    const std::string tag = to_lower_str(lookup_setting("MAKO_NATIVE_PROVIDER"));
    if (tag == "vertex-gemini" || tag == "google-vertex") {
        return GoogleAuthMode::VertexAIAdc;
    }
    const bool has_project = !lookup_setting("GOOGLE_CLOUD_PROJECT").empty() ||
                             !lookup_setting("VERTEX_PROJECT").empty();
    if (adc_token_provider_ && has_project) {
        return GoogleAuthMode::VertexAIAdc;
    }
    if (!resolve_api_key(cfg).empty()) {
        return GoogleAuthMode::GeminiApiKey;
    }
    if (has_project || !lookup_setting("GOOGLE_APPLICATION_CREDENTIALS").empty()) {
        return GoogleAuthMode::VertexAIAdc;
    }
    return GoogleAuthMode::GeminiApiKey;
}

std::string GoogleVertexGeminiNativeProvider::resolve_official_adc_access_token(
    const AccountProfile& profile,
    std::string& err_out) {
    err_out.clear();

    // Verify official documented Google Application Default Credentials exist before invoking gcloud.
    std::string gac_path;
    if (auto it = profile.env_overrides.find("GOOGLE_APPLICATION_CREDENTIALS");
        it != profile.env_overrides.end() && !it->second.empty()) {
        gac_path = expand_home_dir(it->second);
    } else if (const char* v = std::getenv("GOOGLE_APPLICATION_CREDENTIALS"); v && *v) {
        gac_path = expand_home_dir(v);
    }

    const std::string default_adc = expand_home_dir("~/.config/gcloud/application_default_credentials.json");
    std::error_code ec;
    const bool has_adc_file =
        (!gac_path.empty() && std::filesystem::exists(gac_path, ec)) ||
        (!default_adc.empty() && std::filesystem::exists(default_adc, ec));

    std::string gcloud_bin;
    if (auto it = profile.env_overrides.find("MAKO_GCLOUD_BIN");
        it != profile.env_overrides.end() && !it->second.empty()) {
        gcloud_bin = it->second;
    } else {
        gcloud_bin = find_executable_in_path("gcloud");
    }

    if (gcloud_bin.empty()) {
        err_out = "Google Vertex AI ADC requires 'gcloud' CLI (run 'gcloud auth application-default login') "
                  "or configure GEMINI_API_KEY for Gemini AI Studio API";
        return "";
    }
    if (!has_adc_file) {
        err_out = "Google Application Default Credentials not found "
                  "(set GOOGLE_APPLICATION_CREDENTIALS or run 'gcloud auth application-default login')";
        return "";
    }

    IsolatedEnv env = build_isolated_env(profile);
    if (!gac_path.empty()) {
        env.set_vars["GOOGLE_APPLICATION_CREDENTIALS"] = gac_path;
    }

    std::string token;
    auto res = run_subprocess_streaming(
        gcloud_bin,
        {"auth", "application-default", "print-access-token"},
        env,
        "",
        [&](const std::string& line) -> bool {
            std::string t = trim_ws(line);
            if (!t.empty() && token.empty()) token = std::move(t);
            return true;
        },
        15000);

    if (!res.error.empty() || token.empty()) {
        err_out = "Failed to obtain Google Vertex AI ADC access token via "
                  "'gcloud auth application-default print-access-token': " +
                  (res.error.empty() ? std::string("empty token") : res.error);
        return "";
    }
    return token;
}

namespace {

std::string extract_gemini_part_thought_signature(const Json& part) {
    if (!part.is_object()) return {};
    if (part.get("thoughtSignature").is_string() && !part.get("thoughtSignature").as_str().empty()) {
        return part.get("thoughtSignature").as_str();
    }
    if (part.get("thought_signature").is_string() && !part.get("thought_signature").as_str().empty()) {
        return part.get("thought_signature").as_str();
    }
    return {};
}

// Unified Gemini GenerateContentResponse parser for both streaming SSE chunks and non-streaming JSON.
// Captures thoughtSignature (or thought_signature) from functionCall parts and sibling thought parts.
bool parse_gemini_generate_content_response(
    const Json& obj,
    int& call_seq,
    std::string& pending_thought_sig,
    bool& saw_any_tool_call,
    ProviderChunk& chunk,
    bool& should_emit,
    std::string& err_out) {
    should_emit = false;
    if (!obj.is_object()) return true;

    if (obj.get("error").is_object()) {
        int code = static_cast<int>(obj.get("error").get("code").as_int(0));
        err_out = extract_http_error_message(code, obj.dump());
        return false;
    }

    if (obj.get("candidates").is_array() && !obj.get("candidates").as_arr().empty()) {
        const Json& c0 = obj.get("candidates").as_arr()[0];
        if (c0.get("content").is_object() && c0.get("content").get("parts").is_array()) {
            const auto& parts_arr = c0.get("content").get("parts").as_arr();
            // Pre-scan non-functionCall parts (e.g. sibling thought part) for thoughtSignature
            for (const auto& part : parts_arr) {
                if (!part.is_object() || part.get("functionCall").is_object()) continue;
                std::string sig = extract_gemini_part_thought_signature(part);
                if (!sig.empty()) {
                    pending_thought_sig = std::move(sig);
                }
            }
            for (const auto& part : parts_arr) {
                if (!part.is_object()) continue;
                if (part.get("text").is_string()) {
                    if (part.get("thought").as_bool(false)) {
                        chunk.reasoning_delta += part.get("text").as_str();
                    } else {
                        chunk.content_delta += part.get("text").as_str();
                    }
                    should_emit = true;
                }
                if (part.get("functionCall").is_object()) {
                    const Json& fc = part.get("functionCall");
                    ToolCall tc;
                    if (fc.get("id").is_string() && !fc.get("id").as_str().empty()) {
                        tc.id = fc.get("id").as_str();
                    } else {
                        tc.id = "gemini_call_" + std::to_string(++call_seq);
                    }
                    tc.name = fc.get("name").as_str();
                    tc.arguments_json = fc.has("args") ? fc.get("args").dump() : "{}";
                    std::string part_sig = extract_gemini_part_thought_signature(part);
                    if (!part_sig.empty()) {
                        tc.thought_signature = std::move(part_sig);
                    } else if (!pending_thought_sig.empty()) {
                        tc.thought_signature = pending_thought_sig;
                        pending_thought_sig.clear();
                    }
                    chunk.tool_calls.push_back(std::move(tc));
                    saw_any_tool_call = true;
                    should_emit = true;
                }
            }
        }
        if (c0.get("finishReason").is_string() && !c0.get("finishReason").as_str().empty()) {
            std::string fr = c0.get("finishReason").as_str();
            if (fr == "MAX_TOKENS") {
                for (auto& tc : chunk.tool_calls) {
                    if (tc.name.empty()) tc.name = "unknown_tool";
                    tag_truncated_tool_call(tc);
                }
                fr = "length";
            } else if (fr == "STOP") {
                fr = (chunk.tool_calls.empty() && !saw_any_tool_call) ? "stop" : "tool_calls";
            }
            chunk.finish_reason = std::move(fr);
            should_emit = true;
        }
    }

    if (obj.get("usageMetadata").is_object()) {
        if (cli_detail::parse_usage_json(obj.get("usageMetadata"), chunk.usage, false)) {
            chunk.has_usage = true;
            should_emit = true;
        }
    }
    return true;
}

} // namespace

Json GoogleVertexGeminiNativeProvider::build_generate_content_request_json(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const CompletionOptions& opts) {
    Json req = Json::object();

    std::string sys_text;
    Json contents = Json::array();
    std::map<std::string, std::string> call_id_to_name;

    for (size_t i = 0; i < messages.size(); ++i) {
        const Message& m = messages[i];
        if (m.role == Role::System) {
            if (!m.content.empty()) {
                if (!sys_text.empty()) sys_text += "\n\n";
                sys_text += m.content;
            }
            continue;
        }
        Json entry = Json::object();
        Json parts = Json::array();
        if (m.role == Role::Tool) {
            // Gemini 3.5+: Group consecutive Role::Tool results into ONE "role": "user" entry!
            entry["role"] = "user";
            for (size_t j = i; j < messages.size() && messages[j].role == Role::Tool; ++j) {
                const Message& tm = messages[j];
                std::string fn_name = tm.tool_name;
                if (fn_name.empty() && !tm.tool_call_id.empty()) {
                    auto it = call_id_to_name.find(tm.tool_call_id);
                    if (it != call_id_to_name.end()) fn_name = it->second;
                }
                Json fr_part = Json::object();
                Json fr = Json::object();
                fr["name"] = fn_name.empty() ? std::string("tool") : fn_name;
                Json resp = Json::object();
                resp["output"] = tm.content;
                fr["response"] = std::move(resp);
                fr_part["functionResponse"] = std::move(fr);
                parts.push(std::move(fr_part));
                i = j;
            }
        } else if (m.role == Role::Assistant) {
            entry["role"] = "model";
            if (!m.content.empty()) {
                Json tp = Json::object();
                tp["text"] = m.content;
                parts.push(std::move(tp));
            }
            for (const auto& tc : m.tool_calls) {
                if (!tc.id.empty() && !tc.name.empty()) {
                    call_id_to_name[tc.id] = tc.name;
                }
                Json fcp = Json::object();
                Json fc = Json::object();
                fc["name"] = tc.name;
                fc["args"] = sanitize_tool_args_object_for_wire(tc.arguments_json);
                fcp["functionCall"] = std::move(fc);
                // Gemini 3.5+: Re-emit thoughtSignature verbatim on the functionCall part!
                if (!tc.thought_signature.empty()) {
                    fcp["thoughtSignature"] = tc.thought_signature;
                }
                parts.push(std::move(fcp));
            }
        } else {
            entry["role"] = "user";
            Json tp = Json::object();
            tp["text"] = m.content;
            parts.push(std::move(tp));
        }
        if (!parts.as_arr().empty()) {
            entry["parts"] = std::move(parts);
            contents.push(std::move(entry));
        }
    }

    if (!sys_text.empty()) {
        Json si = Json::object();
        Json sp = Json::array();
        Json p0 = Json::object();
        p0["text"] = sys_text;
        sp.push(std::move(p0));
        si["parts"] = std::move(sp);
        req["systemInstruction"] = std::move(si);
    }

    req["contents"] = std::move(contents);

    if (!tool_schemas_json.empty()) {
        auto tools_norm = normalize_sorted_tools(tool_schemas_json);
        Json decls = Json::array();
        for (auto& td : tools_norm) {
            Json d = Json::object();
            d["name"]        = td.name;
            d["description"] = td.description;
            d["parameters"]  = std::move(td.parameters);
            decls.push(std::move(d));
        }
        Json tool_wrapper = Json::object();
        tool_wrapper["functionDeclarations"] = std::move(decls);
        Json tools_arr = Json::array();
        tools_arr.push(std::move(tool_wrapper));
        req["tools"] = std::move(tools_arr);
    }

    Json gen = Json::object();
    gen["temperature"]     = static_cast<double>(cfg.temperature);
    gen["maxOutputTokens"] = cfg.max_output_tokens > 0 ? cfg.max_output_tokens : 8192u;
    req["generationConfig"] = std::move(gen);

    if (opts.cache_write && opts.cache_key.rfind("cachedContents/", 0) == 0) {
        req["cachedContent"] = opts.cache_key;
    }

    return req;
}

bool GoogleVertexGeminiNativeProvider::build_request_spec(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    bool stream,
    const CompletionOptions& opts,
    GoogleRequestSpec& spec_out,
    std::string& err_out) const {
    err_out.clear();
    spec_out = GoogleRequestSpec{};

    HarnessConfig req_cfg = apply_profile_to_config(cfg, profile_);
    if (!cfg.model_name.empty() && cfg.model_name != "local-slm") {
        req_cfg.model_name = cfg.model_name;
    }
    std::string model = req_cfg.model_name;
    if (model.empty() || model == "local-slm") model = kDefaultVertexGeminiModel;
    if (model.rfind("google/", 0) == 0) model = model.substr(7);

    const GoogleAuthMode mode = resolve_auth_mode(cfg);
    spec_out.auth_mode = mode;

    const std::string action = stream ? ":streamGenerateContent?alt=sse" : ":generateContent";
    const std::string custom_ep = profile_.endpoint;

    if (mode == GoogleAuthMode::VertexAIAdc) {
        std::string project = lookup_setting("GOOGLE_CLOUD_PROJECT");
        if (project.empty()) project = lookup_setting("VERTEX_PROJECT");
        if (project.empty()) project = lookup_setting("GCLOUD_PROJECT");
        if (project.empty() && custom_ep.find("/projects/") == std::string::npos) {
            err_out = "Google Vertex AI ADC requires GOOGLE_CLOUD_PROJECT (or VERTEX_PROJECT)";
            return false;
        }
        std::string location = lookup_setting("GOOGLE_CLOUD_LOCATION");
        if (location.empty()) location = lookup_setting("VERTEX_LOCATION");
        if (location.empty()) location = kDefaultVertexAILocation;

        std::string token;
        if (adc_token_provider_) {
            token = adc_token_provider_(err_out);
            if (token.empty()) {
                if (err_out.empty()) err_out = "Vertex AI ADC token provider returned empty token";
                return false;
            }
        } else {
            token = resolve_official_adc_access_token(profile_, err_out);
            if (token.empty()) return false;
        }

        if (!custom_ep.empty()) {
            std::string base = custom_ep;
            while (!base.empty() && base.back() == '/') base.pop_back();
            if (base.find(":streamGenerateContent") != std::string::npos ||
                base.find(":generateContent") != std::string::npos) {
                spec_out.url = base;
            } else {
                spec_out.url = base + "/v1/projects/" + project + "/locations/" + location +
                               "/publishers/google/models/" + model + action;
            }
        } else {
            spec_out.url = "https://" + location + "-aiplatform.googleapis.com/v1/projects/" +
                           project + "/locations/" + location +
                           "/publishers/google/models/" + model + action;
        }
        spec_out.headers.emplace_back("Authorization", "Bearer " + token);
    } else {
        const std::string key = resolve_api_key(cfg);
        if (key.empty()) {
            err_out = "Gemini Native API key is missing (set GEMINI_API_KEY or configure Google Vertex AI ADC)";
            return false;
        }
        if (!custom_ep.empty()) {
            std::string base = custom_ep;
            while (!base.empty() && base.back() == '/') base.pop_back();
            if (base.find(":streamGenerateContent") != std::string::npos ||
                base.find(":generateContent") != std::string::npos) {
                spec_out.url = base;
            } else if (ends_with_str(base, "/v1beta") || ends_with_str(base, "/v1")) {
                spec_out.url = base + "/models/" + model + action;
            } else {
                spec_out.url = base + "/v1beta/models/" + model + action;
            }
        } else {
            spec_out.url = std::string(kDefaultGoogleGeminiNativeEndpoint) +
                           "/models/" + model + action;
        }
        spec_out.headers.emplace_back("x-goog-api-key", key);
    }

    spec_out.body = build_generate_content_request_json(messages, tool_schemas_json, req_cfg, opts);
    return true;
}

bool GoogleVertexGeminiNativeProvider::stream_chat_with_options(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const CompletionOptions& opts,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    GoogleRequestSpec spec;
    if (!build_request_spec(messages, tool_schemas_json, cfg, true, opts, spec, err_out)) {
        return false;
    }

    bool emitted_done = false;
    int call_seq = 0;
    std::string pending_thought_sig;
    bool saw_any_tool_call = false;
    std::string sse_err;

    bool ok = execute_native_sse_request(
        profile_, spec.url, spec.headers, spec.body.dump(),
        [&](const std::string& /*event_name*/, const std::string& data_line) -> bool {
            if (data_line.empty() || data_line == "[DONE]") return true;
            Json obj;
            if (!Json::try_parse(data_line, obj) || !obj.is_object()) return true;

            ProviderChunk chunk;
            bool should_emit = false;
            if (!parse_gemini_generate_content_response(
                    obj, call_seq, pending_thought_sig, saw_any_tool_call, chunk, should_emit, sse_err)) {
                return false;
            }
            if (should_emit && on_chunk) on_chunk(chunk);
            return true;
        },
        err_out,
        120000);

    if (!sse_err.empty()) {
        err_out = sse_err;
        return false;
    }
    if (ok && !emitted_done) {
        ProviderChunk fin;
        fin.done = true;
        if (on_chunk) on_chunk(fin);
    }
    return ok;
}

bool GoogleVertexGeminiNativeProvider::stream_chat(
    const std::vector<Message>& messages,
    const std::vector<std::pair<std::string, std::string>>& tool_schemas_json,
    const HarnessConfig& cfg,
    const std::function<void(const ProviderChunk&)>& on_chunk,
    std::string& err_out) {
    return stream_chat_with_options(
        messages, tool_schemas_json, cfg, CompletionOptions{}, on_chunk, err_out);
}

std::string GoogleVertexGeminiNativeProvider::complete_smol(
    const std::string& prompt,
    const HarnessConfig& cfg,
    std::string& err_out) {
    HarnessConfig smol_cfg = cfg;
    if (!smol_cfg.smol_model.empty()) smol_cfg.model_name = smol_cfg.smol_model;
    smol_cfg.temperature = 0.1f;
    smol_cfg.max_output_tokens = std::min<uint32_t>(smol_cfg.max_output_tokens, 1024u);

    Message u;
    u.role = Role::User;
    u.content = prompt;

    GoogleRequestSpec spec;
    if (!build_request_spec({u}, {}, smol_cfg, false,
                            CompletionOptions::background_no_cache_write(), spec, err_out)) {
        return "";
    }

    std::string resp_body;
    if (!execute_native_json_request(profile_, spec.url, spec.headers, spec.body.dump(), resp_body, err_out, 60000)) {
        return "";
    }
    Json j;
    if (!Json::try_parse(resp_body, j) || !j.is_object()) {
        err_out = "invalid JSON response from Google Gemini smol completion";
        return "";
    }
    int call_seq = 0;
    std::string pending_thought_sig;
    bool saw_tool = false;
    ProviderChunk parsed;
    bool should_emit = false;
    std::string parse_err;
    if (!parse_gemini_generate_content_response(
            j, call_seq, pending_thought_sig, saw_tool, parsed, should_emit, parse_err)) {
        err_out = parse_err;
        return "";
    }
    if (!parsed.content_delta.empty()) {
        return parsed.content_delta;
    }
    err_out = "Google Gemini smol completion missing candidates[0].content.parts text";
    return "";
}

bool GoogleVertexGeminiNativeProvider::poll_status(const HarnessConfig& cfg, std::string& status_json_out) {
    Json j = Json::object();
    j["backend"]   = "google-vertex-gemini-native";
    j["auth_mode"] = (resolve_auth_mode(cfg) == GoogleAuthMode::VertexAIAdc)
                         ? "vertex-adc"
                         : "gemini-api-key";
    std::string mdl = profile_.model;
    if (mdl.empty()) {
        mdl = (!cfg.model_name.empty() && cfg.model_name != "local-slm")
                  ? cfg.model_name
                  : std::string(kDefaultVertexGeminiModel);
    }
    j["model"] = mdl;
    if (!profile_.id.empty()) j["profile"] = profile_.id;
    status_json_out = j.dump();
    return true;
}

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
