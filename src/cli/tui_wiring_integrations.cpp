#include "tui_wiring_internal.hpp"
#include "harness/auto_discover.hpp"
#include "harness/cli_providers.hpp"
#include "harness/http_client.hpp"
#include "harness/mcp_runtime.hpp"
#include "harness/model_catalog.hpp"
#include "harness/multimodal.hpp"
#include "tui/widgets.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace wh::cli {

using tui_wiring_detail::compact_snippet;
using tui_wiring_detail::lower_copy;
using tui_wiring_detail::spawn_detached_process;

namespace {

std::string build_warpgrid_dashboard_url(const std::string& endpoint) {
    std::string ep = wh::trim_ws(endpoint);
    if (ep.empty()) return {};
    size_t scheme_end = ep.find("://");
    if (scheme_end == std::string::npos) return {};
    std::string scheme = lower_copy(ep.substr(0, scheme_end));
    if (scheme != "http" && scheme != "https") return {};
    size_t auth_start = scheme_end + 3;
    size_t path_pos   = ep.find('/', auth_start);
    std::string base  = (path_pos == std::string::npos) ? ep : ep.substr(0, path_pos);
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (base.size() <= auth_start) return {};
    return base + "/dashboard";
}

std::string extract_endpoint_port(const std::string& endpoint) {
    size_t scheme_end = endpoint.find("://");
    size_t auth_start = (scheme_end == std::string::npos) ? 0 : (scheme_end + 3);
    size_t path_pos   = endpoint.find('/', auth_start);
    std::string auth  = (path_pos == std::string::npos)
                            ? endpoint.substr(auth_start)
                            : endpoint.substr(auth_start, path_pos - auth_start);
    size_t colon = auth.rfind(':');
    if (colon != std::string::npos && colon + 1 < auth.size()) {
        std::string port = auth.substr(colon + 1);
        bool all_digits = !port.empty();
        for (char c : port) {
            if (!std::isdigit(static_cast<unsigned char>(c))) { all_digits = false; break; }
        }
        if (all_digits) return port;
    }
    return "8080";
}

bool is_loopback_http_endpoint(const std::string& endpoint) {
    std::string low = lower_copy(wh::trim_ws(endpoint));
    if (low.rfind("http://", 0) != 0 && low.rfind("https://", 0) != 0) return false;
    return low.find("127.0.0.1") != std::string::npos ||
           low.find("localhost") != std::string::npos ||
           low.find("[::1]") != std::string::npos ||
           low.find("0.0.0.0") != std::string::npos;
}

bool is_lan_or_local_http_endpoint(const std::string& endpoint) {
    if (is_loopback_http_endpoint(endpoint)) return true;
    std::string low = lower_copy(wh::trim_ws(endpoint));
    if (low.rfind("http://", 0) != 0) return false;
    std::string host = low.substr(7);
    size_t slash = host.find('/');
    if (slash != std::string::npos) host.resize(slash);
    size_t colon = host.rfind(':');
    if (colon != std::string::npos) host.resize(colon);
    if (host.rfind("192.168.", 0) == 0 || host.rfind("10.", 0) == 0 ||
        host.rfind("100.", 0) == 0 || host.rfind("172.", 0) == 0 ||
        host.find(".local") != std::string::npos || host.find(".lan") != std::string::npos) {
        return true;
    }
    return false;
}

std::string normalize_manual_server_base_url(const std::string& raw) {
    std::string u = wh::trim_ws(raw);
    if (u.empty()) return {};
    if (u.rfind("http://", 0) != 0 && u.rfind("https://", 0) != 0) {
        u = "http://" + u;
    }
    size_t scheme_end = u.find("://");
    size_t auth_start = scheme_end + 3;
    size_t path_pos   = u.find('/', auth_start);
    std::string auth  = (path_pos == std::string::npos) ? u.substr(auth_start) : u.substr(auth_start, path_pos - auth_start);
    // If bare IPv4/host without :port (e.g. "192.168.0.17"), default to WarpGrid's port 38471
    if (!auth.empty() && auth.front() != '[' && auth.find(':') == std::string::npos) {
        u = u.substr(0, auth_start) + auth + ":38471" +
            (path_pos == std::string::npos ? "" : u.substr(path_pos));
    }
    // Strip trailing /v1 or /v1/chat/completions or /status for canonical base URL
    std::string base = u;
    while (!base.empty() && base.back() == '/') base.pop_back();
    auto strip_suffix = [&](const std::string& suf) {
        if (base.size() > suf.size() && base.compare(base.size() - suf.size(), suf.size(), suf) == 0) {
            base.resize(base.size() - suf.size());
        }
    };
    strip_suffix("/v1/chat/completions");
    strip_suffix("/v1/models");
    strip_suffix("/status");
    strip_suffix("/v1");
    while (!base.empty() && base.back() == '/') base.pop_back();
    return base;
}

std::string find_mako_dash_binary() {
#ifdef _WIN32
    return wh::find_executable_in_path("mako-dash");
#else
    std::string bin = wh::find_executable_in_path("mako-dash");
    if (!bin.empty()) return bin;
    char exe_buf[4096] = {};
    ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (n > 0) {
        exe_buf[n] = '\0';
        std::filesystem::path sib = std::filesystem::path(exe_buf).parent_path() / "mako-dash";
        if (::access(sib.c_str(), X_OK) == 0) return sib.string();
    }
    if (::access("./mako-dash", X_OK) == 0) return "./mako-dash";
    return {};
#endif
}

} // namespace

void LiveTuiRuntime::Impl::init_warpgrid_poller() {
    {
        std::lock_guard<std::mutex> lk(wg_mu);
        wg_target_endpoint = cfg.endpoint.empty() ? "http://127.0.0.1:38471" : cfg.endpoint;
    }
    if (!opts.mock_mode) {
        wg_thread = std::thread([this]() {
            wh::warpgrid::WarpGridTelemetryClient client;
            wh::warpgrid::WarpGridAdvisor advisor;
            int redetect_tick = 0;
            while (!wg_stop.load(std::memory_order_acquire)) {
                std::string ep;
                {
                    std::lock_guard<std::mutex> lk(wg_mu);
                    ep = wg_target_endpoint;
                }
                wh::warpgrid::WarpGridSnapshot snap;
                std::string err;
                bool online = false;
                if (!ep.empty() && (is_local_warpgrid_endpoint(ep, wh::ProfileKind::OpenAICompat) ||
                                    is_lan_or_local_http_endpoint(ep))) {
                    const int poll_timeout = is_loopback_http_endpoint(ep) ? 250 : 600;
                    online = client.fetch_status(ep, snap, err, poll_timeout);
                    // If configured local loopback WarpGrid port is offline, dynamically scan for a live
                    // WarpGrid on ANY local port (e.g. 38471 or custom --port) every ~2s!
                    if (!online && is_loopback_http_endpoint(ep) && !opts.explicit_endpoint && (++redetect_tick % 2 == 1)) {
                        auto denv = wh::make_default_discovery_env(cfg.workspace_dir);
                        const auto live_wg = wh::discover_live_warpgrid(denv);
                        if (live_wg.online && live_wg.endpoint != ep) {
                            if (client.fetch_status(live_wg.endpoint, snap, err, 250)) {
                                online = true;
                                std::lock_guard<std::mutex> lk(wg_mu);
                                wg_target_endpoint = live_wg.endpoint;
                            }
                        }
                    }
                }
                if (!online) snap.online = false;
                wh::warpgrid::AdvisorActions actions = advisor.evaluate(snap);
                {
                    std::lock_guard<std::mutex> lk(wg_mu);
                    wg_cached_snap    = std::move(snap);
                    wg_cached_actions = std::move(actions);
                    ++wg_cached_seq;
                }
                for (int slice = 0; slice < 20 && !wg_stop.load(std::memory_order_acquire); ++slice) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
            }
        });
    }
}

bool LiveTuiRuntime::Impl::active_pane_uses_local_warpgrid() {
    std::string pid = space_mgr.active_pane_id();
    auto eit = pane_engines.find(pid);
    if (eit == pane_engines.end() || !eit->second) return false;
    wh::ProfileKind pk = wh::ProfileKind::WarpGrid;
    auto pit = pane_profile_kinds.find(pid);
    if (pit != pane_profile_kinds.end()) pk = pit->second;
    return is_local_warpgrid_endpoint(eit->second->config().endpoint, pk);
}

void LiveTuiRuntime::Impl::update_wg_target_for_active_pane() {
    if (auto* eng = active_engine()) {
        if (active_pane_uses_local_warpgrid()) {
            std::lock_guard<std::mutex> lk(wg_mu);
            wg_target_endpoint = eng->config().endpoint;
        }
    }
}

std::string LiveTuiRuntime::Impl::format_warpgrid_status_text(const wh::warpgrid::WarpGridSnapshot& snap,
                                                              const wh::warpgrid::AdvisorActions& actions,
                                                              const std::string& ep) const {
    const std::string dash_url = build_warpgrid_dashboard_url(ep);
    char buf[1024];
    if (snap.online) {
        std::snprintf(
            buf, sizeof(buf),
            "WarpGrid ONLINE (%s%s%s%s%s)\n"
            "  Decode: %.1f tok/s | Prefill: %.1f tok/s | TTFT p50: %.0f ms (p95: %.0f ms)\n"
            "  Tokens: Prefill %llu | Decode %llu | Cache %llu (%.1f%%) | Total %llu\n"
            "  Ult Req: Prompt %llu (cache %llu) | Decode %llu | Reqs: %llu/%u ativo (%llu tot, %llu err)\n"
            "  VRAM: %llu MiB | Temp: %.0f°C | KV Cache: %.1f%% (%llu/%llu blk)\n"
            "  Advisor: %s\n"
            "  Dashboard: %s",
            ep.c_str(),
            snap.model_name.empty() ? "" : " · ",
            snap.model_name.c_str(),
            snap.tc_dtype.empty() ? "" : " · ",
            snap.tc_dtype.c_str(),
            static_cast<double>(snap.decode_tps),
            static_cast<double>(snap.prefill_tps),
            static_cast<double>(snap.ttft_ms_p50),
            static_cast<double>(snap.ttft_ms_p95),
            static_cast<unsigned long long>(snap.prompt_tokens_total),
            static_cast<unsigned long long>(snap.generated_tokens_total),
            static_cast<unsigned long long>(snap.cached_tokens_total),
            static_cast<double>(snap.prefix_cache_hit_rate * 100.0f),
            static_cast<unsigned long long>(snap.total_tokens()),
            static_cast<unsigned long long>(snap.last_prompt_tokens),
            static_cast<unsigned long long>(snap.last_cached_tokens),
            static_cast<unsigned long long>(snap.last_completion_tokens),
            static_cast<unsigned long long>(snap.requests_active),
            snap.max_slots > 0 ? snap.max_slots : 1u,
            static_cast<unsigned long long>(snap.requests_total),
            static_cast<unsigned long long>(snap.requests_error),
            static_cast<unsigned long long>(snap.vram_used_mib),
            static_cast<double>(snap.gpu_temp_c),
            static_cast<double>(snap.kv_usage_pct()),
            static_cast<unsigned long long>(snap.kv_blocks_used),
            static_cast<unsigned long long>(snap.kv_blocks_total),
            actions.is_noop() ? "OK (nominal)" : actions.reason.c_str(),
            dash_url.empty() ? "(n/a)" : dash_url.c_str());
    } else {
        std::snprintf(
            buf, sizeof(buf),
            "WarpGrid OFFLINE (%s)\n"
            "  Dashboard: %s",
            ep.empty() ? "(sem endpoint)" : ep.c_str(),
            dash_url.empty() ? "(n/a)" : dash_url.c_str());
    }
    return std::string(buf);
}

void LiveTuiRuntime::Impl::enrich_cockpit_snapshot(wh::CockpitSnapshot& snap,
                                                   const std::string& ws_dir,
                                                   const std::string& branch,
                                                   const std::string& git_remote,
                                                   const std::string& endpoint,
                                                   wh::ProfileKind pk) {
    wh::AgentExecutionMode mode_copy = wh::AgentExecutionMode::Manual;
    {
        std::lock_guard<std::mutex> mlk(state_meta_mu_);
        mode_copy = current_exec_mode;
    }
    snap.approval_mode       = wh::execution_mode_name(mode_copy);
    snap.cwd                 = ws_dir;
    snap.git_branch          = branch;
    snap.git_remote          = git_remote;
    snap.collie_listening    = collie_server.running() || collie_external_active;
    snap.collie_phone_active = collie_server.is_phone_active();
    snap.collie_socket_path  = collie_bound_desc;

    const bool local_wg = is_local_warpgrid_endpoint(endpoint, pk) ||
                          (pk == wh::ProfileKind::WarpGrid && is_lan_or_local_http_endpoint(endpoint));
    const bool show_dash =
        local_wg ||
        ((pk == wh::ProfileKind::Mock || pk == wh::ProfileKind::OpenAICompat) &&
         is_lan_or_local_http_endpoint(endpoint));
    if (show_dash) {
        snap.dashboard_url = build_warpgrid_dashboard_url(endpoint);
    } else {
        snap.dashboard_url.clear();
    }

    if (local_wg) {
        std::lock_guard<std::mutex> lk(wg_mu);
        if (wg_cached_snap.online) {
            snap.warpgrid_connected = true;
            if (snap.backend_name.empty()) {
                snap.backend_name = wg_cached_snap.tc_dtype.empty()
                                        ? "warpgrid"
                                        : ("warpgrid/" + wg_cached_snap.tc_dtype);
            }
            snap.kv_blocks_used  = static_cast<uint32_t>(wg_cached_snap.kv_blocks_used);
            snap.kv_blocks_total = static_cast<uint32_t>(wg_cached_snap.kv_blocks_total);
            snap.kv_usage_pct    = wg_cached_snap.kv_usage_pct();
            snap.vram_used_mib   = wg_cached_snap.vram_used_mib;
            snap.gpu_temp_c      = wg_cached_snap.gpu_temp_c;
            snap.ttft_ms_p50     = wg_cached_snap.ttft_ms_p50;
            if (wg_cached_snap.decode_tps > 0.05f) {
                snap.decode_tok_s = wg_cached_snap.decode_tps;
            }
            if (wg_cached_snap.prefix_cache_hit_rate > 0.0f) {
                snap.cache_hit_pct = wg_cached_snap.prefix_cache_hit_rate * 100.0f;
            }
            if (wg_cached_snap.nvme_reads > 0) {
                snap.ssd_cache_enabled = true;
            }
        }
    }
}

void LiveTuiRuntime::Impl::set_cockpit_ctx_tokens(wh::CockpitSnapshot& cs, uint64_t used) {
    if (used == 0 || cs.ctx_hard_limit == 0) return;
    cs.ctx_used_tokens   = static_cast<uint32_t>(std::min<uint64_t>(used, cs.ctx_hard_limit));
    const float used_f   = static_cast<float>(cs.ctx_used_tokens);
    const uint32_t eff_l = std::max<uint32_t>(1u, cs.ctx_effective_limit);
    cs.ctx_pct           = std::min(100.0f, 100.0f * used_f / static_cast<float>(cs.ctx_hard_limit));
    cs.effective_ctx_pct = std::min(100.0f, 100.0f * used_f / static_cast<float>(eff_l));
    if (cs.effective_ctx_pct >= 90.0f)      cs.zone = wh::Zone::Red;
    else if (cs.effective_ctx_pct >= 75.0f) cs.zone = wh::Zone::Orange;
    else if (cs.effective_ctx_pct >= 60.0f) cs.zone = wh::Zone::Yellow;
    else                                    cs.zone = wh::Zone::Green;
}

void LiveTuiRuntime::Impl::merge_warpgrid_into_cockpit(wh::CockpitSnapshot& cs,
                                                       const wh::warpgrid::WarpGridSnapshot& wg,
                                                       bool live_active,
                                                       uint64_t live_tokens,
                                                       uint32_t base_ctx_tokens) {
    if (!wg.online) return;
    cs.warpgrid_connected = true;
    if (cs.backend_name.empty()) {
        cs.backend_name = wg.tc_dtype.empty() ? "warpgrid" : ("warpgrid/" + wg.tc_dtype);
    }
    cs.kv_blocks_used  = static_cast<uint32_t>(wg.kv_blocks_used);
    cs.kv_blocks_total = static_cast<uint32_t>(wg.kv_blocks_total);
    cs.kv_usage_pct    = wg.kv_usage_pct();
    cs.hicache_max_slots          = (wg.max_slots > 0) ? wg.max_slots : 1u;
    cs.hicache_token_capacity     = static_cast<uint32_t>(wg.hicache_token_capacity());
    cs.hicache_slot_token_budget  = static_cast<uint32_t>(wg.hicache_slot_token_budget());
    cs.hicache_tokens_used        = static_cast<uint32_t>(wg.kv_blocks_used * 64ULL);
    cs.hicache_usage_pct          = wg.kv_usage_pct();
    cs.hicache_safe_token_limit   = static_cast<uint32_t>(
        static_cast<double>(cs.hicache_slot_token_budget) * 0.80);
    cs.hicache_prefix_snapshots   = wg.prefix_snapshots;
    cs.hicache_kv_total_mib       = wg.kv_total_mib;
    cs.hicache_kv_bytes_per_token = wg.kv_bytes_per_token;
    cs.hicache_kv_compression     = wg.kv_compression_ratio;
    cs.hicache_kv_format          = wg.kv_format;
    cs.hicache_tier               = wg.hicache_tier_label();
    if (cs.hicache_usage_pct >= 80.0f ||
        (cs.hicache_safe_token_limit > 0 && cs.ctx_used_tokens >= cs.hicache_safe_token_limit)) {
        cs.hicache_pressure = 2;
    } else if (cs.hicache_usage_pct >= 70.0f) {
        cs.hicache_pressure = 1;
    } else {
        cs.hicache_pressure = 0;
    }
    cs.vram_used_mib   = wg.vram_used_mib;
    cs.gpu_temp_c      = wg.gpu_temp_c;
    cs.ttft_ms_p50     = wg.ttft_ms_p50;
    if (wg.decode_tps > 0.05f)  cs.decode_tok_s  = wg.decode_tps;
    if (wg.prefill_tps > 0.05f) cs.prefill_tok_s = wg.prefill_tps;
    if (wg.prefix_cache_hit_rate > 0.0f) {
        cs.cache_hit_pct = wg.prefix_cache_hit_rate * 100.0f;
    }
    if (wg.ssd_cache_enabled || wg.nvme_reads > 0) {
        cs.ssd_cache_enabled = true;
    }
    // Sync real server max_seq_len & HiCache safe slot budget so CTX/EFF bars match reality!
    if (wg.max_seq_len >= 2048u && cs.ctx_hard_limit != wg.max_seq_len) {
        cs.ctx_hard_limit = static_cast<uint32_t>(wg.max_seq_len);
        const uint32_t eff_cap = std::max<uint32_t>(2048u, (cs.ctx_hard_limit * 3u) / 4u);
        if (cs.ctx_effective_limit == 0 || cs.ctx_effective_limit > eff_cap) {
            cs.ctx_effective_limit = eff_cap;
        }
    }
    if (cs.hicache_safe_token_limit >= 2048u && cs.hicache_safe_token_limit < cs.ctx_effective_limit) {
        cs.ctx_effective_limit = cs.hicache_safe_token_limit;
    }
    // Compute live context tokens idempotently from immutable engine base_ctx_tokens
    // (NEVER accumulate live_tokens onto cs.ctx_used_tokens across UI ticks!).
    uint32_t live_ctx = base_ctx_tokens;
    if (live_active && live_tokens > 0) {
        const uint64_t cap = (cs.ctx_hard_limit > 0) ? static_cast<uint64_t>(cs.ctx_hard_limit) : 131072u;
        live_ctx = static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(live_ctx) + live_tokens, cap));
    }
    if (wg.slot_active && wg.slot_pos > live_ctx) {
        const uint64_t cap = (cs.ctx_hard_limit > 0) ? static_cast<uint64_t>(cs.ctx_hard_limit) : 131072u;
        live_ctx = static_cast<uint32_t>(std::min<uint64_t>(wg.slot_pos, cap));
    } else if (wg.kv_blocks_used > 0 && live_ctx < static_cast<uint32_t>(wg.kv_blocks_used * 64u) &&
               base_ctx_tokens <= 512u) {
        // Reflect active KV residency on local WarpGrid when session just attached or turned
        const uint64_t cap = (cs.ctx_hard_limit > 0) ? static_cast<uint64_t>(cs.ctx_hard_limit) : 131072u;
        live_ctx = static_cast<uint32_t>(std::min<uint64_t>(wg.kv_blocks_used * 64u, cap));
    }
    set_cockpit_ctx_tokens(cs, live_ctx);
    // wg.*_total counters span the server's lifetime and every client, so session totals stay
    // with the engine (record_turn_usage).
}

// Single source for the live cockpit: engine snapshot, then tokens still streaming, then WarpGrid.
// CockpitEngine locks internally, so this is safe while the turn worker runs.
wh::CockpitSnapshot LiveTuiRuntime::Impl::build_live_cockpit(
    wh::AgentEngine& eng, const std::string& pid, const std::string& ws_dir,
    const std::string& branch, const std::string& remote) {
    const auto& live = app.state().live;
    wh::CockpitSnapshot snap = eng.cockpit().snapshot();
    wh::ProfileKind pk = wh::ProfileKind::WarpGrid;
    if (auto pit = pane_profile_kinds.find(pid); pit != pane_profile_kinds.end()) pk = pit->second;
    enrich_cockpit_snapshot(snap, ws_dir, branch, remote, eng.config().endpoint, pk);

    const uint64_t streaming = (live.active && pid == live_turn_pid_) ? live.uncommitted_tokens : 0;
    snap.total_output_tokens += streaming;
    wh::warpgrid::WarpGridSnapshot wg;
    if (is_local_warpgrid_endpoint(eng.config().endpoint, pk)) {
        std::lock_guard<std::mutex> lk(wg_mu);
        wg = wg_cached_snap;
    }
    if (wg.online) {
        merge_warpgrid_into_cockpit(snap, wg, live.active, streaming, snap.ctx_used_tokens);
    } else if (streaming > 0) {
        set_cockpit_ctx_tokens(snap, snap.ctx_used_tokens + streaming);
    }
    return snap;
}

void LiveTuiRuntime::Impl::sync_mcp_runtime_status_into_integrations() {
    wh::AgentEngine* eng = active_engine();
    wh::McpRuntimeManager* mcp_mgr = eng ? eng->tools().mcp_manager() : nullptr;
    if (!mcp_mgr) return;
    const auto all_tools = mcp_mgr->all_discovered_tools();
    for (auto& ig : app.state().integrations) {
        if (ig.kind != "mcp") continue;
        const bool conn = mcp_mgr->is_connected(ig.name);
        ig.enabled   = true;
        ig.connected = conn;
        if (conn) {
            size_t cnt = 0;
            for (const auto& t : all_tools) {
                if (t.server == ig.name) ++cnt;
            }
            ig.status_text = "ativo (" + std::to_string(cnt) + " tools)";
            mcp_last_errors_.erase(ig.name);
        } else if (auto eit = mcp_last_errors_.find(ig.name); eit != mcp_last_errors_.end()) {
            ig.status_text = "erro ([h] ajuda IA)";
        } else {
            ig.status_text = ig.enabled ? "pronto" : "desativado";
        }
    }
}

void LiveTuiRuntime::Impl::connect_or_toggle_mcp_server(const std::string& id_or_name) {
    std::string sname = id_or_name;
    if (sname.rfind("mcp:", 0) == 0) sname = sname.substr(4);
    wh::AgentEngine* eng = active_engine();
    wh::McpRuntimeManager* mcp_mgr = eng ? eng->tools().mcp_manager() : nullptr;
    if (!mcp_mgr) {
        app.state().status_flash = "MCP runtime indisponivel na pane ativa";
        return;
    }
    if (mcp_mgr->is_connected(sname)) {
        mcp_mgr->disconnect_server(sname);
        mcp_last_errors_.erase(sname);
        sync_mcp_runtime_status_into_integrations();
        app.state().status_flash = "Desconectado MCP: " + sname;
        app.state().terminal_logs.push_back("[mcp] desconectado: " + sname);
        sync_state();
        return;
    }
    // User explicitly clicked/pressed Enter -> grant trust if repo-local
    (void)mcp_mgr->set_server_trusted(sname, true);
    std::string merr;
    const bool ok = mcp_mgr->connect_server(sname, 5000, &merr);
    if (ok) {
        size_t cnt = 0;
        for (const auto& t : mcp_mgr->all_discovered_tools()) {
            if (t.server == sname) ++cnt;
        }
        mcp_last_errors_.erase(sname);
        sync_mcp_runtime_status_into_integrations();
        std::string msg = "✓ MCP '" + sname + "' conectado (" + std::to_string(cnt) + " tools prontas!)";
        app.state().status_flash = msg;
        app.state().terminal_logs.push_back("[mcp] " + msg);
    } else {
        if (merr.empty()) merr = "falha de conexao ou autenticacao necessaria";
        mcp_last_errors_[sname] = merr;
        sync_mcp_runtime_status_into_integrations();
        std::string short_err = merr.size() > 72 ? (merr.substr(0, 72) + "...") : merr;
        app.state().status_flash = "Falha em " + sname + " ([h] IA ajudar): " + short_err;
        app.state().terminal_logs.push_back("[mcp] falha ao conectar '" + sname + "': " + merr);
    }
    sync_state();
}

void LiveTuiRuntime::Impl::refresh_integrations() {
    refresh_local_profile_readiness();
    auto denv = wh::make_default_discovery_env(
        app.state().workspace_dir.empty() ? cfg.workspace_dir : app.state().workspace_dir);
    app.state().integrations = wh::discover_integrations(
        denv, collie_server.running() || collie_external_active, collie_bound_desc);
    sync_mcp_runtime_status_into_integrations();
}

const wh::AccountProfile* LiveTuiRuntime::Impl::find_profile_for_preset(const std::string& /*preset*/) {
    return profile_mgr.get(profile_mgr.default_profile_id());
}

void LiveTuiRuntime::Impl::apply_profile_to_pane(const std::string& pid, const wh::AccountProfile& prof) {
    auto it = pane_engines.find(pid);
    if (it == pane_engines.end() || !it->second) return;
    profile_mgr.bind_pane(pid, prof.id);
    pane_profile_kinds[pid] = prof.kind;
    it->second->config() = wh::apply_profile_to_config(it->second->config(), prof);
    it->second->set_execution_mode(current_exec_mode);
    auto bplan = it->second->apply_model_token_budget(prof.ctx_hard_limit, prof.ctx_effective_limit);
    if (!opts.mock_mode) {
        it->second->set_provider(wh::create_provider_for_profile(prof));
    }
    const wh::BillingMode bm =
        (prof.kind == wh::ProfileKind::WarpGrid || prof.kind == wh::ProfileKind::Mock)
            ? wh::BillingMode::LocalFree
            : wh::BillingMode::PayPerTokenApi;
    it->second->cockpit().set_profile_info(
        prof.id,
        prof.label.empty() ? prof.id : prof.label,
        bm,
        "",
        wh::profile_kind_name(prof.kind),
        it->second->config().model_name);
    space_mgr.mutate_pane(pid, [&](wh::PaneSession& ps) {
        ps.agent_kind = wh::profile_kind_name(prof.kind);
        ps.model_name = it->second->config().model_name;
    });
    update_wg_target_for_active_pane();
    app.state().terminal_logs.push_back(
        "[profile] " + pid + " -> " + prof.label + " (" + it->second->config().model_name +
        ", ctx " + std::to_string(bplan.hard_ctx / 1024u) + "K / sweet " +
        std::to_string(bplan.effective_ctx / 1024u) + "K)");
}

bool LiveTuiRuntime::Impl::probe_endpoint_tcp_fast(const std::string& endpoint, int timeout_ms, std::string& host_port_out) {
    host_port_out.clear();
    if (endpoint.empty()) return false;
    std::string s = endpoint;
    size_t pos = s.find("://");
    if (pos != std::string::npos) s = s.substr(pos + 3);
    size_t slash = s.find('/');
    if (slash != std::string::npos) s = s.substr(0, slash);
    size_t colon = s.rfind(':');
    std::string host = (colon != std::string::npos) ? s.substr(0, colon) : s;
    int port = 80;
    if (colon != std::string::npos) {
        try { port = std::stoi(s.substr(colon + 1)); } catch (...) { return false; }
    }
    if (host.empty() || port <= 0 || port > 65535) return false;
    if (host != "127.0.0.1" && host != "localhost" && host != "::1") return false;
    host_port_out = host + ":" + std::to_string(port);
#ifdef _WIN32
    auto resp = wh::http_get("http://127.0.0.1:" + std::to_string(port) + "/status", std::max(80, timeout_ms));
    return resp.status_code > 0;
#else
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(static_cast<uint16_t>(port));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    bool ok = false;
    if (rc == 0) {
        ok = true;
    } else if (errno == EINPROGRESS) {
        struct pollfd pfd{};
        pfd.fd     = fd;
        pfd.events = POLLOUT;
        if (::poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLOUT)) {
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                ok = true;
            }
        }
    }
    ::close(fd);
    return ok;
#endif
}

void LiveTuiRuntime::Impl::refresh_local_profile_readiness() {
    auto denv = wh::make_default_discovery_env(
        app.state().workspace_dir.empty() ? cfg.workspace_dir : app.state().workspace_dir);
    const wh::LiveWarpGridInfo live_wg = opts.mock_mode ? wh::LiveWarpGridInfo{} : wh::discover_live_warpgrid(denv);

    auto profs = profile_mgr.list();
    for (auto p : profs) {
        if (p.kind != wh::ProfileKind::WarpGrid &&
            !(p.kind == wh::ProfileKind::OpenAICompat && is_loopback_endpoint_url(p.endpoint))) {
            continue;
        }
        std::string ep = p.endpoint.empty() ? live_wg.endpoint : p.endpoint;
        std::string hp;
        bool up = probe_endpoint_tcp_fast(ep, 80, hp);

        // Auto-rebind offline WarpGrid profile to the live WarpGrid instance on any local port!
        if (!up && p.kind == wh::ProfileKind::WarpGrid && live_wg.online && !opts.explicit_endpoint) {
            p.endpoint = live_wg.endpoint;
            ep         = live_wg.endpoint;
            hp         = live_wg.host + ":" + std::to_string(live_wg.port);
            up         = true;
        }
        if (up && p.kind == wh::ProfileKind::WarpGrid && !live_wg.model.empty()) {
            p.model = live_wg.model;
        }

        p.detected_ready = up;
        if (!hp.empty()) {
            size_t col = hp.rfind(':');
            std::string port_sfx = (col != std::string::npos) ? hp.substr(col) : (":" + hp);
            p.status_hint = up ? ("Ativo " + port_sfx)
                               : ("Offline " + port_sfx);
        }
        profile_mgr.add_or_update(p);
    }

    // If the active pane is targeting an offline WarpGrid endpoint while a live WarpGrid is running,
    // seamlessly rebind the active engine + Cockpit telemetry poller to the live WarpGrid!
    if (live_wg.online && !opts.mock_mode && !opts.explicit_endpoint) {
        const std::string pid = space_mgr.active_pane_id();
        auto eit = pane_engines.find(pid);
        if (eit != pane_engines.end() && eit->second) {
            auto pkit = pane_profile_kinds.find(pid);
            if (pkit != pane_profile_kinds.end() && pkit->second == wh::ProfileKind::WarpGrid) {
                std::string cur_hp;
                if (!probe_endpoint_tcp_fast(eit->second->config().endpoint, 60, cur_hp)) {
                    const std::string active_pid_prof = eit->second->cockpit().snapshot().active_profile_id;
                    if (const auto* np = profile_mgr.get(active_pid_prof.empty()
                                                             ? profile_mgr.default_profile_id()
                                                             : active_pid_prof)) {
                        apply_profile_to_pane(pid, *np);
                    }
                }
            }
        }
    }
}

std::string LiveTuiRuntime::Impl::short_model_pane_name(const std::string& model_id) {
    size_t sl = model_id.rfind('/');
    std::string tail = (sl == std::string::npos) ? model_id : model_id.substr(sl + 1);
    if (tail.size() > 16) tail = tail.substr(0, 16);
    return tail.empty() ? "Model" : tail;
}

std::string LiveTuiRuntime::Impl::badge_for_model(const std::string& model_id, wh::ProfileKind pk, bool vision_hint) {
    if (pk == wh::ProfileKind::ClaudeCli || pk == wh::ProfileKind::CodexCli || pk == wh::ProfileKind::AgyCli) {
        return "CLI";
    }
    auto mok = wh::infer_model_output_kind(model_id);
    if (mok == wh::MediaOutputKind::Image) return "IMG";
    if (mok == wh::MediaOutputKind::Video) return "VID";
    if (vision_hint) return "VIS";
    return "TXT";
}

void LiveTuiRuntime::Impl::refresh_model_picker_items(bool probe_remote) {
    std::vector<wh::tui::ModelPickerItem> items;
    std::set<std::string> seen_key;
    auto push_item = [&](const wh::tui::ModelPickerItem& it) {
        std::string k = it.profile_id + "|" + it.model_id;
        if (seen_key.insert(k).second) items.push_back(it);
    };

    auto profiles = profile_mgr.list();
    if (probe_remote) {
        live_remote_models_cache.clear();
        for (const auto& p : profiles) {
            if (p.kind == wh::ProfileKind::ClaudeCli || p.kind == wh::ProfileKind::CodexCli ||
                p.kind == wh::ProfileKind::AgyCli) continue;
            if (!p.detected_ready) continue;
            std::string ep = p.endpoint;
            if (ep.empty() && p.kind == wh::ProfileKind::OpenRouter) ep = wh::kDefaultOpenRouterEndpoint;
            if (ep.empty() && p.kind == wh::ProfileKind::DeepInfra)  ep = wh::kDefaultDeepInfraEndpoint;
            if (ep.empty()) continue;
            std::string key = wh::resolve_profile_api_key(p);
            auto pr = wh::probe_remote_models(ep, key, p.id, p.label.empty() ? p.id : p.label, 1500);
            if (pr.ok) {
                size_t cap = std::min<size_t>(pr.models.size(), 60);
                for (size_t i = 0; i < cap; ++i) {
                    const auto& rm = pr.models[i];
                    live_remote_models_cache.push_back({
                        p.id, p.label.empty() ? p.id : p.label, rm.id,
                        badge_for_model(rm.id, p.kind, rm.supports_vision),
                        true, rm.context_length
                    });
                }
            }
        }
    }
    for (const auto& lm : live_remote_models_cache) push_item(lm);

    auto normalize_catalog_model = [](const std::string& prof_id, const std::string& raw_id) -> std::string {
        if (prof_id == "nuvem-aistudio" && raw_id.rfind("google/", 0) == 0) {
            return raw_id.substr(7);
        }
        if (prof_id == "nuvem-anthropic" && raw_id.rfind("anthropic/", 0) == 0) {
            return raw_id.substr(10);
        }
        if (prof_id == "nuvem-openai" && raw_id.rfind("openai/", 0) == 0) {
            return raw_id.substr(7);
        }
        return raw_id;
    };

    for (const auto& p : profiles) {
        std::string mid = normalize_catalog_model(p.id, p.model.empty() ? "auto" : p.model);
        push_item({p.id, p.label.empty() ? p.id : p.label, mid,
                   badge_for_model(mid, p.kind), p.detected_ready, p.ctx_hard_limit});
    }

    const wh::AccountProfile* p_di = profile_mgr.get("nuvem-deepinfra");
    const wh::AccountProfile* p_or = profile_mgr.get("nuvem-openrouter");
    const wh::AccountProfile* p_ai = profile_mgr.get("nuvem-aistudio");
    const wh::AccountProfile* p_an = profile_mgr.get("nuvem-anthropic");
    const wh::AccountProfile* p_oa = profile_mgr.get("nuvem-openai");
    for (const auto& spec : wh::builtin_model_catalog()) {
        if (spec.provider_hint == "deepinfra" && p_di) {
            push_item({p_di->id, p_di->label, spec.id, badge_for_model(spec.id, p_di->kind),
                       p_di->detected_ready, spec.context_window});
        } else if (spec.provider_hint == "openrouter" && p_or) {
            push_item({p_or->id, p_or->label, spec.id, badge_for_model(spec.id, p_or->kind),
                       p_or->detected_ready, spec.context_window});
        } else if (spec.provider_hint == "google" && p_ai) {
            std::string mid = normalize_catalog_model(p_ai->id, spec.id);
            push_item({p_ai->id, p_ai->label, mid, badge_for_model(mid, p_ai->kind),
                       p_ai->detected_ready, spec.context_window});
        } else if (spec.provider_hint == "anthropic" && p_an) {
            std::string mid = normalize_catalog_model(p_an->id, spec.id);
            push_item({p_an->id, p_an->label, mid, badge_for_model(mid, p_an->kind),
                       p_an->detected_ready, spec.context_window});
        } else if (spec.provider_hint == "openai" && p_oa) {
            std::string mid = normalize_catalog_model(p_oa->id, spec.id);
            push_item({p_oa->id, p_oa->label, mid, badge_for_model(mid, p_oa->kind),
                       p_oa->detected_ready, spec.context_window});
        }
    }
    if (p_di) {
        push_item({p_di->id, p_di->label, "black-forest-labs/FLUX-1-schnell", "IMG", p_di->detected_ready, 0});
        push_item({p_di->id, p_di->label, "black-forest-labs/FLUX-1.1-pro", "IMG", p_di->detected_ready, 0});
        push_item({p_di->id, p_di->label, "Wan-AI/Wan2.2-T2V-A14B", "VID", p_di->detected_ready, 0});
    }
    if (p_or) {
        push_item({p_or->id, p_or->label, "deepseek/deepseek-r1", "TXT", p_or->detected_ready, 163840});
        push_item({p_or->id, p_or->label, "google/gemini-2.5-flash-image-preview", "IMG", p_or->detected_ready, 32768});
        push_item({p_or->id, p_or->label, "openai/gpt-image-1", "IMG", p_or->detected_ready, 0});
    }

    // Always put READY (authenticated) models FIRST, with the currently active model on top!
    const std::string active_model = app.state().model_label;
    const std::string active_prof  = app.state().cockpit.active_profile_id;
    std::stable_sort(items.begin(), items.end(), [&](const auto& a, const auto& b) {
        const bool a_cur = (!active_model.empty() && a.model_id == active_model &&
                            (active_prof.empty() || a.profile_id == active_prof));
        const bool b_cur = (!active_model.empty() && b.model_id == active_model &&
                            (active_prof.empty() || b.profile_id == active_prof));
        if (a_cur != b_cur) return a_cur;
        if (a.ready != b.ready) return a.ready;
        return false;
    });

    app.state().model_picker_items = std::move(items);
}

bool LiveTuiRuntime::Impl::handle_dashboard_command(const std::string& active_pid, const std::string& trimmed,
                                                    const std::string& rest, wh::AgentEngine* eng) {
    append_chat_message(active_pid, wh::Role::User, trimmed);
    std::string sub = lower_copy(rest);
    std::string ep = eng ? eng->config().endpoint : cfg.endpoint;
    if (ep.empty()) ep = "http://127.0.0.1:8080";
    const std::string dash_url = build_warpgrid_dashboard_url(ep);
    const std::string port_str = extract_endpoint_port(ep);

    wh::warpgrid::WarpGridSnapshot wg_snap;
    wh::warpgrid::AdvisorActions   wg_act;
    {
        std::lock_guard<std::mutex> lk(wg_mu);
        wg_snap = wg_cached_snap;
        wg_act  = wg_cached_actions;
    }
    if (!opts.mock_mode && !wg_snap.online && is_loopback_http_endpoint(ep)) {
        wh::warpgrid::WarpGridTelemetryClient cli;
        std::string ferr;
        if (cli.fetch_status(ep, wg_snap, ferr, 250)) {
            wh::warpgrid::WarpGridAdvisor adv;
            wg_act = adv.evaluate(wg_snap);
            std::lock_guard<std::mutex> lk(wg_mu);
            wg_cached_snap    = wg_snap;
            wg_cached_actions = wg_act;
            ++wg_cached_seq;
        }
    }

    if (sub == "gui") {
        const char* disp = std::getenv("DISPLAY");
        const char* wayl = std::getenv("WAYLAND_DISPLAY");
        const bool has_gui = (disp && disp[0] != '\0') || (wayl && wayl[0] != '\0');
        const std::string dash_bin = find_mako_dash_binary();
        if (!has_gui) {
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "[dash gui] Sessao headless (DISPLAY/WAYLAND_DISPLAY ausente).\n"
                "  Dashboard Web: " + (dash_url.empty() ? "(n/a)" : dash_url) + "\n"
                "  SSH Tunnel:    ssh -L " + port_str + ":127.0.0.1:" + port_str + " <host>\n"
                "  Dica: use /dash tui para ver o painel ASCII/Unicode no chat.");
            return true;
        }
        if (dash_bin.empty()) {
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "[dash gui] Binario 'mako-dash' nao encontrado no PATH.\n"
                "  Dashboard Web: " + (dash_url.empty() ? "(n/a)" : dash_url) + "\n"
                "  Dica: use /dash tui para o painel no chat ou compile mako-dash.");
            return true;
        }
        if (spawn_detached_process(dash_bin, {"--endpoint", ep})) {
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "[dash gui] Lancado " + dash_bin + " --endpoint " + ep +
                "\n  Dashboard Web: " + (dash_url.empty() ? "(n/a)" : dash_url));
        } else {
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "[dash gui] Falha ao iniciar " + dash_bin + ". Use /dash tui ou abra " + dash_url);
        }
        return true;
    }

    if (sub == "tui") {
        const auto& ck = app.state().cockpit;
        const float kv_pct = wg_snap.online ? wg_snap.kv_usage_pct() : ck.kv_usage_pct;
        const float hit_pct = wg_snap.online ? (wg_snap.prefix_cache_hit_rate * 100.0f) : ck.cache_hit_pct;
        const float dec_tps = wg_snap.online ? wg_snap.decode_tps : ck.decode_tok_s;
        const uint64_t vram = wg_snap.online ? wg_snap.vram_used_mib : ck.vram_used_mib;
        const float temp_c  = wg_snap.online ? wg_snap.gpu_temp_c : ck.gpu_temp_c;
        const float ttft50  = wg_snap.online ? wg_snap.ttft_ms_p50 : ck.ttft_ms_p50;

        char card[1024];
        std::snprintf(
            card, sizeof(card),
            "┌─────────────── MAKO / WARPGRID LIVE DASHBOARD ───────────────┐\n"
            "│ Status: %-7s · Mode: %-6s · Collie: %-18s │\n"
            "│ CTX  %s %5.1f%%  │ EFF %s %5.1f%% │\n"
            "│ KV   %s %5.1f%%  │ HIT %s %5.1f%% │\n"
            "│ Decode: %6.1f tok/s · TTFT p50: %4.0f ms · VRAM: %5llu MiB │\n"
            "│ GPU: %3.0f°C · Spark: %-12s · Advisor: %-18s │\n"
            "│ URL: %-55s │\n"
            "└──────────────────────────────────────────────────────────────┘",
            wg_snap.online ? "ONLINE" : "OFFLINE",
            wh::execution_mode_name(current_exec_mode),
            collie_server.running()
                ? (collie_server.is_phone_active() ? "● phone active" : "○ listening")
                : "off",
            wh::tui::render_progress_bar(ck.ctx_pct, 12).c_str(),
            static_cast<double>(ck.ctx_pct),
            wh::tui::render_progress_bar(ck.effective_ctx_pct, 12).c_str(),
            static_cast<double>(ck.effective_ctx_pct),
            wh::tui::render_progress_bar(kv_pct, 12).c_str(),
            static_cast<double>(kv_pct),
            wh::tui::render_progress_bar(hit_pct, 12).c_str(),
            static_cast<double>(hit_pct),
            static_cast<double>(dec_tps),
            static_cast<double>(ttft50),
            static_cast<unsigned long long>(vram),
            static_cast<double>(temp_c),
            wh::tui::render_sparkline(ck.burn_sparkline, 12).c_str(),
            wg_act.is_noop() ? "OK (nominal)" : compact_snippet(wg_act.reason, 18).c_str(),
            dash_url.empty() ? "(n/a)" : compact_snippet(dash_url, 55).c_str());
        append_chat_message(active_pid, wh::Role::Assistant, card);
        return true;
    }

    // Default: /dash or /dash status
    std::ostringstream oss;
    oss << format_warpgrid_status_text(wg_snap, wg_act, ep) << "\n";
    oss << "  SSH Tunnel: ssh -L " << port_str << ":127.0.0.1:" << port_str << " <host>\n";
#ifdef _WIN32
    oss << "  Daemon:     standalone (Windows)\n";
#else
    oss << "  Daemon:     " << (daemon_client.is_connected() ? "attached (online)" : "standalone") << "\n";
#endif
    oss << "  Collie:     ";
    if (collie_server.running()) {
        oss << (collie_server.is_phone_active() ? "● active (" : "○ listening (")
            << collie_bound_desc << ")";
    } else {
        oss << "offline (inicie com --collie)";
    }
    oss << "\n  Comandos:   /dash status | /dash tui | /dash gui";
    append_chat_message(active_pid, wh::Role::Assistant, oss.str());
    return true;
}

void LiveTuiRuntime::Impl::wire_model_callbacks() {
    app.on_open_model_pane = [this](const std::string& profile_id, const std::string& raw_model_id) {
        std::string chosen_prof = profile_id;
        if (chosen_prof.empty()) {
            for (const char* pref : {"nuvem-aistudio", "nuvem-deepinfra", "nuvem-openrouter", "dgx-spark"}) {
                if (const auto* p = profile_mgr.get(pref)) {
                    if (p->detected_ready) { chosen_prof = p->id; break; }
                }
            }
            if (chosen_prof.empty()) chosen_prof = profile_mgr.default_profile_id();
        }

        const wh::AccountProfile* base_prof = profile_mgr.get(chosen_prof);
        if (base_prof && !base_prof->detected_ready && !opts.mock_mode &&
            base_prof->kind != wh::ProfileKind::Mock &&
            base_prof->kind != wh::ProfileKind::WarpGrid) {
            std::string lbl = base_prof->label.empty() ? base_prof->id : base_prof->label;
            app.state().status_flash = "Conta '" + lbl + "' sem API key — pressione [k] para configurar";
            app.state().terminal_logs.push_back(
                "[modelo] " + lbl + " precisa de API key (" + base_prof->status_hint + ") — abrindo Setup (F4)");
            // Jump straight to Setup modal highlighted on that profile so the user can enter the key
            app.open_setup_modal();
            for (size_t i = 0; i < app.state().available_profiles.size(); ++i) {
                if (app.state().available_profiles[i].id == base_prof->id) {
                    app.state().setup_modal_sel = static_cast<int>(i);
                    break;
                }
            }
            return;
        }

        std::string model_id = raw_model_id;
        if (chosen_prof == "nuvem-aistudio" && model_id.rfind("google/", 0) == 0) {
            model_id = model_id.substr(7);
        } else if (chosen_prof == "nuvem-anthropic" && model_id.rfind("anthropic/", 0) == 0) {
            model_id = model_id.substr(10);
        } else if (chosen_prof == "nuvem-openai" && model_id.rfind("openai/", 0) == 0) {
            model_id = model_id.substr(7);
        }

        // Switch the ACTIVE pane's model & provider in-place (keeps your conversation intact!)
        std::string pid = space_mgr.active_pane_id();
        if (pid.empty() || pane_engines.find(pid) == pane_engines.end()) {
            std::string target_sid;
            auto sps = space_mgr.snapshot_spaces();
            if (!sps.empty()) target_sid = sps.front().id;
            if (target_sid.empty()) return;
            pid = spawn_pane_for_space(target_sid, short_model_pane_name(model_id), chosen_prof);
        }
        if (pid.empty()) return;

        if (base_prof) {
            wh::AccountProfile eff_prof = *base_prof;
            if (!model_id.empty()) eff_prof.model = model_id;
            auto spec = wh::lookup_model_spec(raw_model_id);
            if (spec.context_window == 0) spec = wh::lookup_model_spec(model_id);
            if (spec.context_window > 0) {
                eff_prof.ctx_hard_limit      = spec.context_window;
                eff_prof.ctx_effective_limit = spec.effective_sweet_spot;
            }
            apply_profile_to_pane(pid, eff_prof);
        }

        if (auto eit = pane_engines.find(pid); eit != pane_engines.end() && eit->second && !model_id.empty()) {
            eit->second->config().model_name = model_id;
            auto spec = wh::lookup_model_spec(raw_model_id);
            if (spec.context_window == 0) spec = wh::lookup_model_spec(model_id);
            if (spec.context_window > 0) {
                eit->second->apply_model_token_budget(spec.context_window, spec.effective_sweet_spot);
            }
            space_mgr.mutate_pane(pid, [&](wh::PaneSession& ps) {
                ps.model_name = model_id;
            });
        }

        std::string plbl = base_prof ? (base_prof->label.empty() ? base_prof->id : base_prof->label) : chosen_prof;
        if (base_prof) {
            profile_mgr.set_default(base_prof->id);
            if (!opts.mock_mode && !opts.demo_mode && !opts.snapshot_mode && !opts.resolved_toml.empty()) {
                wh::AccountProfile to_save = *base_prof;
                if (!model_id.empty()) to_save.model = model_id;
                (void)save_default_profile_preserving_toml(opts.resolved_toml, to_save);
            }
        }
        refresh_local_profile_readiness();
        app.state().model_label  = model_id;
        app.state().focused_pane = 3;
        app.state().status_flash = "✓ Modelo ativo: " + model_id + " (" + plbl + ")";
        app.state().terminal_logs.push_back(
            "[modelo] ativo -> " + model_id + " (" + plbl + ")");
        refresh_model_picker_items(false);
        sync_state();
    };
    app.on_refresh_remote_models = [this]() {
        refresh_model_picker_items(true);
        app.state().terminal_logs.push_back(
            "[+Modelo] /v1/models atualizado (" + std::to_string(app.state().model_picker_items.size()) + " modelos)");
    };
    app.on_save_profile_api_key = [this](const std::string& prof_id, const std::string& api_key) {
        if (prof_id.empty() || api_key.empty()) return;
        const auto* existing = profile_mgr.get(prof_id);
        wh::AccountProfile prof = existing ? *existing : wh::AccountProfile{};
        prof.id = prof_id;
        if (prof.label.empty()) prof.label = prof_id;
        if (prof_id == "nuvem-openrouter") {
            prof.kind = wh::ProfileKind::OpenRouter;
            if (prof.endpoint.empty()) prof.endpoint = wh::kDefaultOpenRouterEndpoint;
            if (prof.model.empty()) prof.model = wh::kDefaultOpenRouterModel;
        } else if (prof_id == "nuvem-deepinfra") {
            prof.kind = wh::ProfileKind::DeepInfra;
            if (prof.endpoint.empty()) prof.endpoint = wh::kDefaultDeepInfraEndpoint;
            if (prof.model.empty()) prof.model = wh::kDefaultDeepInfraModel;
        }
        prof.api_key = api_key;
        prof.detected_ready = true;
        bool saved = wh::save_user_connection_profile(prof);
        auto denv = wh::make_default_discovery_env(cfg.workspace_dir);
        disc = wh::run_auto_discovery(denv);
        profile_mgr.merge_discovered_profiles(
            disc.profiles, disc.recommended_default_id, disc.single_account_auto_default);
        refresh_model_picker_items(false);
        app.state().terminal_logs.push_back(
            saved ? ("[setup] API Key salva (chmod 0600) para " + prof.label + " — pronto para usar!")
                  : ("[setup] erro ao salvar API Key para " + prof.label));
        sync_state();
    };
    app.on_add_remote_server = [this](const std::string& raw_url) {
        std::string url = wh::trim_ws(raw_url);
        if (url.empty()) return;
        bool bad_url = false;
        for (char c : url) {
            if (std::isspace(static_cast<unsigned char>(c)) || static_cast<unsigned char>(c) < 0x20) {
                bad_url = true;
                break;
            }
        }
        if (bad_url || (url.find('.') == std::string::npos && url.find(':') == std::string::npos &&
                        url.find("localhost") == std::string::npos)) {
            app.state().status_flash = "IP/URL invalido (use ex: 192.168.0.17:38471 ou http://host:38471)";
            app.state().terminal_logs.push_back("[setup] URL rejeitada (formato invalido): " + url);
            return;
        }
        const std::string base_url = normalize_manual_server_base_url(url);
        std::string host_port = base_url;
        if (host_port.rfind("http://", 0) == 0) host_port = host_port.substr(7);
        else if (host_port.rfind("https://", 0) == 0) host_port = host_port.substr(8);

        // 1. Probe native WarpGrid /status first (detects LAN WarpGrid servers like 192.168.0.17:38471!)
        wh::warpgrid::WarpGridTelemetryClient wg_cli;
        wh::warpgrid::WarpGridSnapshot wg_snap;
        std::string wg_err;
        const bool is_wg_live = wg_cli.fetch_status(base_url, wg_snap, wg_err, 2500);
        const bool looks_like_wg = is_wg_live || extract_endpoint_port(base_url) == "38471";

        std::string pid = make_server_slug(base_url);
        std::string label = (pid == "dgx-spark")
                                ? "DGX Spark"
                                : (looks_like_wg ? ("WarpGrid (" + host_port + ")")
                                                 : ("Servidor " + host_port));
        auto pr = wh::probe_remote_models(base_url, "", pid, label, 4500);

        wh::AccountProfile prof;
        prof.id       = pid;
        prof.label    = label;
        prof.category = (pid == "dgx-spark") ? "DGX Spark" : (looks_like_wg ? "Local/LAN" : "Servidor");
        prof.kind     = looks_like_wg ? wh::ProfileKind::WarpGrid : wh::ProfileKind::OpenAICompat;
        prof.endpoint = looks_like_wg
                            ? base_url
                            : (pr.normalized_chat_endpoint.empty() ? wh::server_chat_url(base_url) : pr.normalized_chat_endpoint);
        if (!wg_snap.model_name.empty()) {
            prof.model = wg_snap.model_name;
        } else if (!pr.models.empty()) {
            prof.model = pr.models.front().id;
        } else {
            prof.model = looks_like_wg ? "Qwen4-35B-A3B" : "auto";
        }
        if (wg_snap.max_seq_len >= 2048u) {
            prof.ctx_hard_limit      = static_cast<uint32_t>(wg_snap.max_seq_len);
            prof.ctx_effective_limit = std::max<uint32_t>(2048u, (prof.ctx_hard_limit * 3u) / 4u);
        }
        prof.detected_ready = true;
        if (is_wg_live) {
            prof.status_hint = "WarpGrid LAN Online (" + prof.model + " · " + host_port + ")";
        } else if (pr.ok) {
            prof.status_hint = "Conectado (" + (pr.detected_engine.empty() ? "openai-compat" : pr.detected_engine) +
                               ", " + std::to_string(pr.models.size()) + " modelos)";
        } else {
            prof.status_hint = "Salvo (" + base_url + " — offline agora)";
        }
        (void)wh::save_user_connection_profile(prof);

        for (const auto& rm : pr.models) {
            live_remote_models_cache.push_back({
                pid, label, rm.id,
                badge_for_model(rm.id, prof.kind, rm.supports_vision),
                true, rm.context_length
            });
        }
        auto denv = wh::make_default_discovery_env(cfg.workspace_dir);
        disc = wh::run_auto_discovery(denv);
        profile_mgr.merge_discovered_profiles(
            disc.profiles, disc.recommended_default_id, disc.single_account_auto_default);
        refresh_model_picker_items(false);

        // Immediately point WarpGrid poller + active pane + default profile to the newly added server!
        if (looks_like_wg || is_wg_live) {
            std::lock_guard<std::mutex> lk(wg_mu);
            wg_target_endpoint = base_url;
            if (is_wg_live) {
                wg_cached_snap = wg_snap;
                ++wg_cached_seq;
            }
        }
        if (app.on_set_default_profile) {
            app.on_set_default_profile(prof.id);
        }
        std::string ok_msg = "✓ " + label + " · " + prof.model +
                             (is_wg_live ? " (ONLINE!)" : (pr.ok ? " (conectado)" : " (salvo — verifique IP/porta)"));
        app.show_toast(ok_msg, 2400);
        app.state().terminal_logs.push_back("[setup] " + ok_msg);
        sync_state();
    };
}

void LiveTuiRuntime::Impl::wire_integration_callbacks() {
    app.on_set_default_profile = [this](const std::string& prof_id) {
        refresh_local_profile_readiness();
        if (profile_mgr.set_default(prof_id)) {
            if (const auto* np = profile_mgr.get(prof_id)) {
                apply_profile_to_pane(space_mgr.active_pane_id(), *np);
                if (!opts.mock_mode && !opts.demo_mode && !opts.snapshot_mode && !opts.resolved_toml.empty()) {
                    (void)save_default_profile_preserving_toml(opts.resolved_toml, *np);
                }
                if (!np->detected_ready && !opts.mock_mode &&
                    np->kind != wh::ProfileKind::Mock) {
                    std::string ep = np->endpoint.empty() ? "local" : np->endpoint;
                    app.state().status_flash = "✓ Default salvo: " + np->label + " (offline em " + ep + " — rode 'mako qwen')";
                    app.state().terminal_logs.push_back(
                        "[setup] ✓ Default salvo -> " + np->label + " (offline em " + ep +
                        "; inicie o WarpGrid com 'mako qwen').");
                } else {
                    app.state().status_flash = "✓ Default salvo: " + np->label;
                    app.state().terminal_logs.push_back("[setup] ✓ Default global salvo -> " + np->label);
                }
                refresh_model_picker_items(false);
                sync_state();
            }
        }
    };
    app.on_assign_pane_profile = [this](const std::string& prof_id) {
        if (const auto* np = profile_mgr.get(prof_id)) {
            apply_profile_to_pane(space_mgr.active_pane_id(), *np);
            sync_state();
        }
    };
    app.on_assign_space_profile = [this](const std::string& prof_id) {
        const auto* np = profile_mgr.get(prof_id);
        if (!np) return;
        wh::PaneSession active_ps;
        if (!space_mgr.get_pane(space_mgr.active_pane_id(), active_ps)) return;
        profile_mgr.bind_space(active_ps.space_id, np->id);
        wh::Space sp;
        if (space_mgr.get_space(active_ps.space_id, sp)) {
            for (const auto& p : sp.panes) {
                apply_profile_to_pane(p.id, *np);
            }
            app.state().terminal_logs.push_back("[setup] Space '" + sp.name + "' -> " + np->label);
        }
        sync_state();
    };
    app.on_rediscover_connections = [this]() {
        auto denv = wh::make_default_discovery_env(cfg.workspace_dir);
        disc = wh::run_auto_discovery(denv);
        profile_mgr.merge_discovered_profiles(
            disc.profiles, disc.recommended_default_id, disc.single_account_auto_default);
        refresh_integrations();
        refresh_model_picker_items(false);
        if (const auto* dp = profile_mgr.get(profile_mgr.default_profile_id());
            dp != nullptr && dp->detected_ready) {
            app.state().status_flash = "✓ Conectado: " + dp->label + " (" + dp->status_hint + ")";
            app.state().terminal_logs.push_back(
                "[setup] Auto-descoberta: " + dp->label + " " + dp->status_hint + " (" + dp->model + ")");
        } else {
            app.state().terminal_logs.push_back("[setup] Auto-descoberta: " + disc.summary);
        }
        sync_state();
    };
    app.on_toggle_integration = [this](const std::string& id) {
        connect_or_toggle_mcp_server(id);
    };
    app.on_mcp_connect_all = [this]() {
        wh::AgentEngine* eng = active_engine();
        wh::McpRuntimeManager* mcp_mgr = eng ? eng->tools().mcp_manager() : nullptr;
        if (!mcp_mgr) return;
        size_t ok_n = 0;
        size_t fail_n = 0;
        for (const auto& srv : mcp_mgr->servers()) {
            if (!srv.trusted || srv.command.empty()) continue; // local stdio MCPs first
            if (mcp_mgr->is_connected(srv.name)) { ++ok_n; continue; }
            std::string merr;
            if (mcp_mgr->connect_server(srv.name, 4000, &merr)) {
                ++ok_n;
                mcp_last_errors_.erase(srv.name);
            } else {
                ++fail_n;
                mcp_last_errors_[srv.name] = merr;
            }
        }
        sync_mcp_runtime_status_into_integrations();
        std::string note = "MCPs locais conectados: " + std::to_string(ok_n) +
                           " ok" + (fail_n > 0 ? (", " + std::to_string(fail_n) + " com erro") : "");
        app.state().status_flash = note;
        app.state().terminal_logs.push_back("[mcp] " + note);
        sync_state();
    };
    app.on_mcp_assist_server = [this](const std::string& sname) {
        const std::string active_pid = space_mgr.active_pane_id();
        std::string target_info;
        std::string source_info;
        for (const auto& ig : app.state().integrations) {
            if (ig.name == sname) {
                target_info = ig.command_or_target;
                source_info = ig.source;
                break;
            }
        }
        std::string last_err;
        if (auto it = mcp_last_errors_.find(sname); it != mcp_last_errors_.end()) {
            last_err = it->second;
        }
        std::string prompt =
            "Ajude a conectar e configurar o servidor MCP '" + sname + "'" +
            (source_info.empty() ? "" : (" (origem: " + source_info + ")")) +
            (target_info.empty() ? "" : (" destino: " + target_info)) + "." +
            (last_err.empty() ? "" : (" Erro ao conectar: " + last_err + ".")) +
            " Explique o que falta (token/OAuth/comando) e resolva de forma objetiva.";
        start_async_llm_turn(active_pid, prompt);
    };
    app.on_toggle_agentcenter = [this](bool open) {
        if (open) {
            refresh_agentcenter_on_demand();
            app.state().terminal_logs.push_back("[agentcenter] Mini aberto (coleta sob demanda ativa)");
        } else {
            app.state().terminal_logs.push_back("[agentcenter] Fechado (0% CPU em background)");
        }
    };
    app.on_cycle_profile = [this]() {
        std::string pid = space_mgr.active_pane_id();
        wh::AgentEngine* eng = active_engine();
        if (!eng || pid.empty()) return;
        std::string cur_prof = eng->cockpit().snapshot().active_profile_id;
        std::string next_id  = profile_mgr.cycle_profile_id(cur_prof);
        if (const auto* np = profile_mgr.get(next_id)) {
            apply_profile_to_pane(pid, *np);
            sync_state();
        }
    };
}

void LiveTuiRuntime::Impl::sync_warpgrid_telemetry(wh::tui::WorkbenchState& st) {
    // 3. Merge live WarpGrid telemetry ONLY when active pane targets local/WarpGrid!
    st.live.phase_detail.clear();
    const bool waiting_on_model = st.live.phase != "tool" && st.live.phase != "aguardando aprovacao" &&
                                  st.live.phase.rfind("agente:", 0) != 0;
    const bool local_wg = active_pane_uses_local_warpgrid();
    if (local_wg) {
        wh::warpgrid::WarpGridSnapshot snap_copy;
        wh::warpgrid::AdvisorActions   act_copy;
        uint64_t seq_copy = 0;
        {
            std::lock_guard<std::mutex> lk(wg_mu);
            snap_copy = wg_cached_snap;
            act_copy  = wg_cached_actions;
            seq_copy  = wg_cached_seq;
        }
        if (seq_copy != wg_applied_seq) {
            const bool prev_wg = st.cockpit.warpgrid_connected;
            if (snap_copy.online != prev_wg) {
                refresh_local_profile_readiness();
                refresh_model_picker_items(false);
                st.available_profiles = profile_mgr.list();
                const std::string def_id = profile_mgr.default_profile_id();
                std::stable_sort(st.available_profiles.begin(), st.available_profiles.end(),
                                 [&](const wh::AccountProfile& a, const wh::AccountProfile& b) {
                                     const bool a_def = (!def_id.empty() && a.id == def_id);
                                     const bool b_def = (!def_id.empty() && b.id == def_id);
                                     if (a_def != b_def) return a_def;
                                     if (a.detected_ready != b.detected_ready) return a.detected_ready;
                                     return false;
                                 });
            }
        }
        if (seq_copy > 0 && snap_copy.online) {
            if (st.live.active) {
                if (snap_copy.live_decode_tps > 0.05f && st.live.live_tok_s < 0.05f) {
                    st.live.live_tok_s = snap_copy.live_decode_tps;
                }
                // While a tool runs or an approval waits, the slot data is from the previous round.
                wh::tui::LiveSlotStats slot;
                slot.active         = snap_copy.slot_active && waiting_on_model;
                slot.parse_mode     = snap_copy.slot_parse_mode;
                slot.pos            = snap_copy.slot_pos;
                slot.generated      = snap_copy.slot_generated;
                slot.cached_tokens  = snap_copy.slot_cached_tokens;
                slot.tool_buf_bytes = snap_copy.slot_tool_buf_bytes;
                slot.decode_tok_s   = snap_copy.live_decode_tps;
                wh::tui::apply_live_slot_stats(st.live, slot);
            }
            if (seq_copy != wg_applied_seq) {
                wg_applied_seq = seq_copy;
                // Only surface genuinely user-actionable alerts (loop pause or KV>85% pressure);
                // keep routine local tier/concurrency telemetry silent so the chat never gets spammed.
                std::string user_alert;
                if (act_copy.immediate_l4_loop_pause) {
                    user_alert = "WarpGrid detectou repeticao em loop — turno pausado";
                } else if (act_copy.trigger_microcompact_n0 && act_copy.kv_usage_pct > 85.0f) {
                    user_alert = "KV cache alto (" + std::to_string(static_cast<int>(act_copy.kv_usage_pct)) +
                                 "%) — compactacao automatica recomendada (/handoff)";
                }
                if (!user_alert.empty()) {
                    if (user_alert != last_wg_advisor_reason_) {
                        last_wg_advisor_reason_ = user_alert;
                        st.status_flash = user_alert;
                        st.terminal_logs.push_back("[warpgrid] " + user_alert);
                    }
                } else {
                    last_wg_advisor_reason_.clear();
                }
            }
        }
    }
}

} // namespace wh::cli
