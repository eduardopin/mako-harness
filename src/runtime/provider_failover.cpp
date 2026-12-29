#include "harness/provider_failover.hpp"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <stdexcept>
#include <string_view>

namespace wh {
namespace {
using View = std::string_view;
using Clock = std::chrono::steady_clock;

enum class Location { Invalid, Local, Remote };

// Parse the authority, never look for "localhost" in a path, credentials, or a suffix.
Location parse_authority(View url, std::string* host_port_out = nullptr) {
    if (host_port_out) host_port_out->clear();
    if (std::ranges::any_of(url, [](unsigned char c) { return c <= ' ' || c == 127 || c == '\\'; }))
        return Location::Invalid;
    const auto scheme = url.find("://");
    if (scheme == View::npos) return Location::Invalid;
    std::string protocol(url.substr(0, scheme));
    for (char& c : protocol) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (protocol != "http" && protocol != "https") return Location::Invalid;
    url.remove_prefix(scheme + 3);
    auto authority = url.substr(0, url.find_first_of("/?#"));
    if (authority.empty() || authority.find('@') != View::npos) return Location::Invalid;
    View host;
    bool bracketed = false;
    if (authority.front() == '[') {
        const auto end = authority.find(']');
        if (end == View::npos) return Location::Invalid;
        host = authority.substr(1, end - 1);
        authority.remove_prefix(end + 1);
        bracketed = true;
    } else {
        host = authority.substr(0, authority.find(':'));
        authority.remove_prefix(host.size());
    }
    if (host.empty() || host.find_first_of("[]%") != View::npos) return Location::Invalid;
    unsigned port = 0;
    if (!authority.empty()) {
        if (authority.front() != ':') return Location::Invalid;
        authority.remove_prefix(1);
        auto [end, ec] = std::from_chars(authority.data(), authority.data() + authority.size(), port);
        if (ec != std::errc{} || end != authority.data() + authority.size() || !port || port > 65535)
            return Location::Invalid;
    }
    // An ambiguous primary must not authorize forwarding a local session.
    if (host.ends_with('.')) host.remove_suffix(1);
    if (host.empty() || host == "0.0.0.0" || host == "::" ||
        (host.starts_with("127.") && host.find_first_not_of("0123456789.") == View::npos &&
         std::ranges::count(host, '.') < 3)) return Location::Invalid;
    if (host_port_out) {
        std::string norm_host(host);
        for (char& c : norm_host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        *host_port_out = bracketed ? ("[" + norm_host + "]") : norm_host;
        if (port) *host_port_out += ":" + std::to_string(port);
    }
    return detail::is_loopback_host_http(std::string(host)) ? Location::Local : Location::Remote;
}

Location location(View url) {
    return parse_authority(url, nullptr);
}

// Provider diagnostics may contain response bodies, URLs and secrets. Return only fixed labels.
std::string transient_reason(const std::string& error) {
    std::string prefix = error.substr(0, 64);
    for (char& c : prefix) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (prefix.starts_with("http ")) {
        const auto status = prefix.substr(5, 3);
        if (prefix.size() > 8 && prefix[8] != ':' && prefix[8] != ' ') return {};
        if (status == "429" || status == "500" || status == "502" || status == "503" || status == "504")
            return "HTTP " + status;
        return {};
    }
    for (auto start : {"timeout", "timed out", "request timed out", "request timeout", "connect timed out",
                       "connection timed out", "connection timeout", "connect timeout", "recv timed out", "send timed out",
                       "tls handshake timed out", "tls i/o timed out"})
        if (prefix.starts_with(start)) return "timeout";
    for (auto start : {"connection refused", "connection error", "connection failed", "connection reset",
                       "connection closed", "connection dropped", "connection lost", "connect failed", "socket failed",
                       "getaddrinfo failed", "send failed", "recv failed", "poll recv failed", "poll send failed"})
        if (prefix.starts_with(start)) return "connection error";
    return {};
}
} // namespace

FailoverProvider::FailoverProvider(std::shared_ptr<LlmProvider> primary, std::vector<Fallback> fallbacks)
    : primary_(std::move(primary)), fallbacks_(std::move(fallbacks)) {
    if (!primary_) throw std::invalid_argument("Failover requires a primary provider");
}

bool is_local_endpoint_url(std::string_view url) {
    return parse_authority(url, nullptr) == Location::Local;
}

std::string failover_provider_label(std::string_view url) {
    std::string host_port;
    if (parse_authority(url, &host_port) == Location::Invalid || host_port.empty()) {
        return "failover:unknown";
    }
    return "failover:" + host_port;
}

std::shared_ptr<LlmProvider> FailoverProvider::configured(std::shared_ptr<LlmProvider> primary,
                                                          const HarnessConfig& cfg) {
    if (cfg.fallback_endpoints.empty() || dynamic_cast<FailoverProvider*>(primary.get())) return primary;
    std::vector<Fallback> fallbacks;
    for (const auto& endpoint : cfg.fallback_endpoints)
        fallbacks.push_back({endpoint, std::make_shared<OpenAICompatProvider>()});
    return std::make_shared<FailoverProvider>(std::move(primary), std::move(fallbacks));
}

bool FailoverProvider::stream_chat(const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& schemas, const HarnessConfig& cfg,
        const std::function<void(const ProviderChunk&)>& emit, std::string& error) {
    return stream_chat_with_options(messages, schemas, cfg, {}, emit, error);
}

bool FailoverProvider::stream_chat_with_options(const std::vector<Message>& messages,
        const std::vector<std::pair<std::string, std::string>>& schemas, const HarnessConfig& cfg,
        const CompletionOptions& opts, const std::function<void(const ProviderChunk&)>& emit,
        std::string& error) {
    error.clear();
    if (detail::SingleAttemptScope::active() || fallbacks_.empty())
        return primary_->stream_chat_with_options(messages, schemas, cfg, opts, emit, error);

    detail::SingleAttemptScope scope(opts.deadline);
    auto stopped = [&] {
        if (StreamCancelScope::is_cancelled()) error = "Cancelled by user";
        else if (Clock::now() >= opts.deadline) error = "wall_exceeded";
        else return false;
        return true;
    };
    if (stopped()) return false;

    bool emitted = false;
    auto primary_opts = opts;
    if (opts.on_tool_call_ready) {
        primary_opts.on_tool_call_ready = [&](size_t index, const ToolCall& call) {
            emitted = true;
            opts.on_tool_call_ready(index, call);
        };
    }
    const bool ok = primary_->stream_chat_with_options(messages, schemas, cfg, primary_opts,
        [&](const ProviderChunk& chunk) {
            emitted |= !chunk.content_delta.empty() || !chunk.reasoning_delta.empty() ||
                       !chunk.tool_calls.empty() || chunk.has_usage || chunk.done || !chunk.finish_reason.empty();
            if (emit) emit(chunk);
        }, error);
    if (stopped()) return false;
    if (ok || emitted) return ok;
    const auto reason = transient_reason(error);
    if (reason.empty()) return false;

    const bool local = location(cfg.endpoint) != Location::Remote;
    for (size_t i = 0; i < fallbacks_.size(); ++i) {
        if (stopped()) return false;
        const auto& [endpoint, provider] = fallbacks_[i];
        if (!provider || endpoint == cfg.endpoint) continue;
        const auto target = location(endpoint);
        const auto label = "endpoint #" + std::to_string(i + 1);
        if (local && target != Location::Local && !cfg.allow_cloud_failover) {
            if (opts.on_log) opts.on_log("[failover] refused local->remote " + label +
                                         " (set allow_cloud_failover=true to opt in)");
            continue;
        }
        if (target == Location::Invalid) continue;
        HarnessConfig next = cfg;
        next.endpoint = endpoint;
        next.api_key.clear(); // Credentials belong to the primary, even on loopback.
        next.fallback_endpoints.clear();
        if (opts.on_log) opts.on_log("[failover] primary -> fallback (" + label + ", " + reason + ")");
        if (stopped()) return false;
        if (opts.on_failover) opts.on_failover(endpoint);
        if (stopped()) return false;
        error.clear();
        const bool recovered = provider->stream_chat_with_options(messages, schemas, next, opts, emit, error);
        return !stopped() && recovered;
    }
    return false;
}

std::string FailoverProvider::complete_smol(const std::string& prompt, const HarnessConfig& cfg,
                                             std::string& error) {
    return primary_->complete_smol(prompt, cfg, error);
}

bool FailoverProvider::poll_status(const HarnessConfig& cfg, std::string& json) {
    return primary_->poll_status(cfg, json);
}

} // namespace wh
