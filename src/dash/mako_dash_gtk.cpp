// MAKO Harness v4 — Wave 7: Ultra-Lightweight Native GTK4 Ephemeral Dashboard (`mako-dash`).
// Separate optional binary linking against GTK4 + libmako_warpgrid.a + libmako_core.a.
// Automatically falls back via execvp() to `mako dashboard` TUI on headless servers
// (when both $DISPLAY and $WAYLAND_DISPLAY are unset/empty) or when --tui is passed.

#include "warpgrid/telemetry_client.hpp"

#include <gtk/gtk.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits.h>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <cerrno>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

constexpr const char* kDashVersion = "4.0.0";
constexpr size_t      kSparklineMaxSamples = 60;

struct DashConfig {
    std::string endpoint      = "http://127.0.0.1:38471";
    int         interval_ms   = 500;
    std::string daemon_socket;
    std::string collie_socket;
    std::string mako_bin;
    bool        force_tui     = false;
};

constexpr const char* kDarkCss = R"CSS(
window.mako-dash-window {
    background-color: #0b1120;
    color: #e2e8f0;
}
headerbar.mako-header {
    background-color: #0f172a;
    border-bottom: 1px solid #1e293b;
    color: #f8fafc;
    min-height: 40px;
}
.title-main {
    font-weight: 700;
    font-size: 13px;
    color: #38bdf8;
    letter-spacing: 0.4px;
}
.pill {
    border-radius: 999px;
    padding: 2px 10px;
    font-size: 11px;
    font-weight: 700;
    letter-spacing: 0.5px;
}
.pill-online {
    background-color: rgba(34, 197, 94, 0.18);
    color: #4ade80;
    border: 1px solid rgba(34, 197, 94, 0.45);
}
.pill-offline {
    background-color: rgba(239, 68, 68, 0.18);
    color: #f87171;
    border: 1px solid rgba(239, 68, 68, 0.45);
}
.pill-dtype {
    background-color: rgba(56, 189, 248, 0.14);
    color: #7dd3fc;
    border: 1px solid rgba(56, 189, 248, 0.35);
    font-family: monospace;
    font-size: 11px;
    border-radius: 6px;
    padding: 2px 8px;
}
.card {
    background-color: #111c32;
    border: 1px solid #1e293b;
    border-radius: 10px;
    padding: 10px 12px;
}
.hero-tps {
    font-size: 28px;
    font-weight: 800;
    color: #38bdf8;
    font-family: monospace;
}
.hero-unit {
    font-size: 12px;
    font-weight: 600;
    color: #94a3b8;
}
.hero-sub {
    font-size: 11px;
    color: #64748b;
    font-family: monospace;
}
.section-label {
    font-size: 11px;
    font-weight: 700;
    color: #94a3b8;
    letter-spacing: 0.4px;
}
.metric-key {
    font-size: 11px;
    color: #94a3b8;
}
.metric-val {
    font-size: 12px;
    font-weight: 700;
    color: #f1f5f9;
    font-family: monospace;
}
.advisor-ok {
    color: #4ade80;
}
.advisor-warn {
    color: #fbbf24;
}
.advisor-dim {
    color: #64748b;
}
progressbar.mako-bar trough {
    background-color: #0f172a;
    border: 1px solid #1e293b;
    border-radius: 6px;
    min-height: 16px;
}
progressbar.mako-bar progress {
    border-radius: 5px;
    min-height: 14px;
    background-color: #38bdf8;
}
progressbar.mako-bar.bar-ok progress {
    background-color: #22c55e;
}
progressbar.mako-bar.bar-warn progress {
    background-color: #f59e0b;
}
progressbar.mako-bar.bar-crit progress {
    background-color: #ef4444;
}
progressbar.mako-bar text {
    color: #f8fafc;
    font-size: 11px;
    font-weight: 700;
    font-family: monospace;
}
.url-label {
    font-size: 11px;
    font-family: monospace;
    color: #7dd3fc;
}
button.mako-btn {
    background-color: #1e293b;
    color: #e2e8f0;
    border: 1px solid #334155;
    border-radius: 6px;
    padding: 4px 10px;
    font-size: 11px;
    font-weight: 600;
}
button.mako-btn:hover {
    background-color: #334155;
    color: #ffffff;
}
button.mako-btn-close {
    background-color: rgba(239, 68, 68, 0.16);
    color: #fca5a5;
    border: 1px solid rgba(239, 68, 68, 0.35);
    border-radius: 6px;
    padding: 4px 10px;
    font-size: 11px;
    font-weight: 600;
}
button.mako-btn-close:hover {
    background-color: rgba(239, 68, 68, 0.30);
    color: #ffffff;
}
)CSS";

std::string runtime_base_dir() {
    const char* xdg = std::getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0] != '\0') {
        std::string s(xdg);
        while (s.size() > 1 && s.back() == '/') s.pop_back();
        return s;
    }
    return "/run/user/" + std::to_string(static_cast<unsigned long>(::geteuid()));
}

std::string default_daemon_socket_path() {
    return runtime_base_dir() + "/mako/daemon.sock";
}

std::string default_collie_socket_path() {
    if (const char* env_sock = std::getenv("COLLIE_DURABLE_SOCKET"); env_sock && env_sock[0] != '\0') {
        return std::string(env_sock);
    }
    return runtime_base_dir() + "/mako/collie.sock";
}

bool probe_unix_socket_online(const std::string& path, int timeout_ms = 80) {
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) {
        return false;
    }
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0 || !S_ISSOCK(st.st_mode)) {
        return false;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

    const int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    if (rc == 0) {
        ::close(fd);
        return true;
    }
    if (errno == EINPROGRESS || errno == EAGAIN) {
        struct pollfd pfd{};
        pfd.fd     = fd;
        pfd.events = POLLOUT;
        const int prc = ::poll(&pfd, 1, std::max(10, timeout_ms));
        if (prc > 0) {
            int so_err = 0;
            socklen_t len = sizeof(so_err);
            const bool ok = (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0);
            ::close(fd);
            return ok;
        }
    }
    ::close(fd);
    return false;
}

bool is_headless_env() {
    const char* disp = std::getenv("DISPLAY");
    const char* wayl = std::getenv("WAYLAND_DISPLAY");
    const bool has_x11     = (disp != nullptr && disp[0] != '\0');
    const bool has_wayland = (wayl != nullptr && wayl[0] != '\0');
    return !has_x11 && !has_wayland;
}

std::string make_web_url(const std::string& endpoint) {
    std::string base = endpoint.empty() ? "http://127.0.0.1:38471" : endpoint;
    while (!base.empty() && base.back() == '/') base.pop_back();
    return base + "/dashboard";
}

std::string resolve_mako_binary(const std::string& explicit_bin) {
    if (!explicit_bin.empty()) return explicit_bin;
    char self_buf[PATH_MAX]{};
    const ssize_t n = ::readlink("/proc/self/exe", self_buf, sizeof(self_buf) - 1);
    if (n > 0) {
        self_buf[n] = '\0';
        std::string p(self_buf);
        const size_t slash = p.rfind('/');
        if (slash != std::string::npos) {
            std::string sibling = p.substr(0, slash + 1) + "mako";
            if (::access(sibling.c_str(), X_OK) == 0) {
                return sibling;
            }
        }
    }
    return "mako";
}

int exec_tui_fallback(const DashConfig& cfg) {
    const std::string mako_path = resolve_mako_binary(cfg.mako_bin);
    std::vector<std::string> storage;
    storage.push_back(mako_path);
    storage.push_back("dashboard");
    storage.push_back("--endpoint");
    storage.push_back(cfg.endpoint);
    storage.push_back("--interval-ms");
    storage.push_back(std::to_string(cfg.interval_ms));
    if (!cfg.daemon_socket.empty()) {
        storage.push_back("--daemon-socket");
        storage.push_back(cfg.daemon_socket);
    }
    if (!cfg.collie_socket.empty()) {
        storage.push_back("--collie-socket");
        storage.push_back(cfg.collie_socket);
    }

    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (std::string& s : storage) {
        argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    ::execvp(mako_path.c_str(), argv.data());
    std::fprintf(stderr, "mako-dash: failed to exec TUI fallback '%s dashboard': %s\n",
                 mako_path.c_str(), std::strerror(errno));
    return 127;
}

uint64_t estimate_vram_ceiling_mib(uint64_t used_mib) {
    static constexpr uint64_t kTiers[] = {
        6144, 8192, 12288, 16384, 24576, 32768, 49152, 65536, 81920, 98304, 131072
    };
    if (used_mib == 0) return 8192;
    for (uint64_t t : kTiers) {
        if (used_mib <= t) return t;
    }
    return used_mib;
}

std::string format_double(double v, int prec = 1) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    return oss.str();
}

std::string format_commas(uint64_t n) {
    const std::string raw = std::to_string(n);
    std::string out;
    out.reserve(raw.size() + raw.size() / 3);
    const size_t len = raw.size();
    for (size_t i = 0; i < len; ++i) {
        if (i > 0 && ((len - i) % 3) == 0) out.push_back(',');
        out.push_back(raw[i]);
    }
    return out;
}

std::string format_advisor_text(const wh::AdvisorActions& adv) {
    if (!adv.online) {
        return adv.reason.empty() ? "OFFLINE (noop)" : adv.reason;
    }
    if (adv.is_noop()) {
        return adv.reason.empty() ? "OK (noop)" : ("OK — " + adv.reason);
    }
    std::string s;
    auto append = [&](const std::string& tok) {
        if (!s.empty()) s += " | ";
        s += tok;
    };
    if (adv.trigger_microcompact_n0) append("MICROCOMPACT_N0");
    if (adv.throttle_local_concurrency) {
        append("THROTTLE(max=" + std::to_string(adv.max_concurrent_local) + ")");
    }
    if (adv.immediate_l4_loop_pause) {
        append("L4_LOOP_PAUSE(+" + std::to_string(adv.loop_stop_delta) + ")");
    }
    if (!adv.reason.empty()) s += " — " + adv.reason;
    return s;
}

void set_pill_state(GtkWidget* pill, bool online, const char* label_on, const char* label_off) {
    gtk_label_set_text(GTK_LABEL(pill), online ? label_on : label_off);
    gtk_widget_remove_css_class(pill, online ? "pill-offline" : "pill-online");
    gtk_widget_add_css_class(pill, online ? "pill-online" : "pill-offline");
}

void set_bar_severity(GtkWidget* bar, double frac) {
    gtk_widget_remove_css_class(bar, "bar-ok");
    gtk_widget_remove_css_class(bar, "bar-warn");
    gtk_widget_remove_css_class(bar, "bar-crit");
    if (frac >= 0.85) {
        gtk_widget_add_css_class(bar, "bar-crit");
    } else if (frac >= 0.65) {
        gtk_widget_add_css_class(bar, "bar-warn");
    } else {
        gtk_widget_add_css_class(bar, "bar-ok");
    }
}

struct DashAppState {
    DashConfig cfg;
    std::string web_url;
    std::string daemon_sock;
    std::string collie_sock;

    std::atomic<bool> stop{false};
    std::atomic<bool> alive{false};
    std::atomic<bool> ui_update_pending{false};
    std::thread       worker;

    // Shared telemetry state (guarded by mu)
    std::mutex           mu;
    wh::WarpGridSnapshot snap{};
    wh::AdvisorActions   adv{};
    std::vector<double>  tps_history;
    bool                 daemon_online = false;
    bool                 collie_online = false;

    // GTK widgets (accessed only on main thread while alive == true)
    GtkWidget* window       = nullptr;
    GtkWidget* status_pill  = nullptr;
    GtkWidget* dtype_pill   = nullptr;
    GtkWidget* tps_value    = nullptr;
    GtkWidget* tps_sub      = nullptr;
    GtkWidget* spark_area   = nullptr;
    GtkWidget* vram_bar       = nullptr;
    GtkWidget* kv_bar         = nullptr;
    GtkWidget* model_val      = nullptr;
    GtkWidget* prefill_val    = nullptr;
    GtkWidget* decode_tok_val = nullptr;
    GtkWidget* cache_tok_val  = nullptr;
    GtkWidget* req_val        = nullptr;
    GtkWidget* ram_val        = nullptr;
    GtkWidget* ttft_val       = nullptr;
    GtkWidget* prefix_val     = nullptr;
    GtkWidget* advisor_val    = nullptr;
    GtkWidget* daemon_pill  = nullptr;
    GtkWidget* collie_pill  = nullptr;
    GtkWidget* copy_btn     = nullptr;
    guint      copy_timer   = 0;

    void stop_worker() {
        stop.store(true);
        if (worker.joinable()) {
            worker.join();
        }
    }

    ~DashAppState() {
        stop_worker();
    }
};

struct IdlePayload {
    std::weak_ptr<DashAppState> state;
};

void draw_sparkline_cb(GtkDrawingArea* /*area*/, cairo_t* cr, int width, int height, gpointer user_data) {
    auto* state = static_cast<DashAppState*>(user_data);
    if (!state || width <= 4 || height <= 4) return;

    std::vector<double> hist;
    {
        std::lock_guard<std::mutex> lk(state->mu);
        hist = state->tps_history;
    }

    const double w = static_cast<double>(width);
    const double h = static_cast<double>(height);
    const double pad_x = 4.0;
    const double pad_y = 6.0;
    const double plot_w = std::max(1.0, w - 2.0 * pad_x);
    const double plot_h = std::max(1.0, h - 2.0 * pad_y);

    // Background panel
    cairo_set_source_rgba(cr, 0.055, 0.086, 0.165, 1.0);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_fill(cr);

    // Subtle horizontal gridlines
    cairo_set_source_rgba(cr, 0.20, 0.28, 0.42, 0.45);
    cairo_set_line_width(cr, 1.0);
    for (int g = 1; g <= 3; ++g) {
        const double y = pad_y + (plot_h * static_cast<double>(g)) / 4.0;
        cairo_move_to(cr, pad_x, y);
        cairo_line_to(cr, w - pad_x, y);
    }
    cairo_stroke(cr);

    if (hist.empty()) {
        return;
    }

    double max_val = 1.0;
    for (double v : hist) {
        if (v > max_val) max_val = v;
    }
    // Slight headroom so peak doesn't touch top border
    const double y_max = max_val * 1.12;

    const size_t n = hist.size();
    const size_t denom = (n > 1) ? (n - 1) : 1;

    auto pt_x = [&](size_t idx) -> double {
        if (n == 1) return pad_x + plot_w;
        return pad_x + (plot_w * static_cast<double>(idx)) / static_cast<double>(denom);
    };
    auto pt_y = [&](double v) -> double {
        const double norm = std::clamp(v / y_max, 0.0, 1.0);
        return pad_y + plot_h * (1.0 - norm);
    };

    // Translucent area fill beneath curve
    cairo_pattern_t* grad = cairo_pattern_create_linear(0.0, pad_y, 0.0, h - pad_y);
    cairo_pattern_add_color_stop_rgba(grad, 0.0, 0.22, 0.74, 0.97, 0.34);
    cairo_pattern_add_color_stop_rgba(grad, 1.0, 0.22, 0.74, 0.97, 0.02);

    cairo_move_to(cr, pt_x(0), h - pad_y);
    for (size_t i = 0; i < n; ++i) {
        cairo_line_to(cr, pt_x(i), pt_y(hist[i]));
    }
    cairo_line_to(cr, pt_x(n - 1), h - pad_y);
    cairo_close_path(cr);
    cairo_set_source(cr, grad);
    cairo_fill(cr);
    cairo_pattern_destroy(grad);

    // Crisp cyan polyline
    cairo_set_source_rgba(cr, 0.22, 0.74, 0.97, 0.96);
    cairo_set_line_width(cr, 2.0);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    if (n == 1) {
        cairo_move_to(cr, pad_x, pt_y(hist[0]));
        cairo_line_to(cr, w - pad_x, pt_y(hist[0]));
    } else {
        cairo_move_to(cr, pt_x(0), pt_y(hist[0]));
        for (size_t i = 1; i < n; ++i) {
            cairo_line_to(cr, pt_x(i), pt_y(hist[i]));
        }
    }
    cairo_stroke(cr);

    // Highlight latest point dot
    const double lx = pt_x(n - 1);
    const double ly = pt_y(hist.back());
    cairo_set_source_rgba(cr, 0.49, 0.87, 1.0, 1.0);
    cairo_arc(cr, lx, ly, 3.0, 0.0, 2.0 * M_PI);
    cairo_fill(cr);
}

gboolean on_idle_refresh_ui(gpointer user_data) {
    std::unique_ptr<IdlePayload> payload(static_cast<IdlePayload*>(user_data));
    auto state = payload->state.lock();
    if (!state) return G_SOURCE_REMOVE;

    state->ui_update_pending.store(false);
    if (!state->alive.load() || !state->window) {
        return G_SOURCE_REMOVE;
    }

    wh::WarpGridSnapshot snap{};
    wh::AdvisorActions adv{};
    double peak_tps = 0.0;
    size_t sample_count = 0;
    bool daemon_on = false;
    bool collie_on = false;
    {
        std::lock_guard<std::mutex> lk(state->mu);
        snap          = state->snap;
        adv           = state->adv;
        daemon_on     = state->daemon_online;
        collie_on     = state->collie_online;
        sample_count  = state->tps_history.size();
        for (double v : state->tps_history) {
            if (v > peak_tps) peak_tps = v;
        }
    }

    // Header pills
    set_pill_state(state->status_pill, snap.online, "ONLINE", "OFFLINE");
    gtk_label_set_text(GTK_LABEL(state->dtype_pill),
                       snap.tc_dtype.empty() ? "dtype: N/A" : snap.tc_dtype.c_str());

    // Hero tok/s + peak
    const std::string tps_str = format_double(snap.online ? snap.decode_tps : 0.0, 1);
    gtk_label_set_text(GTK_LABEL(state->tps_value), tps_str.c_str());
    std::string sub_str = "peak " + format_double(peak_tps, 1) + " t/s";
    if (snap.prefill_tps > 0.05f) {
        sub_str += " · prefill " + format_double(snap.prefill_tps, 1) + " t/s";
    }
    sub_str += " · " + std::to_string(sample_count) + "/" + std::to_string(kSparklineMaxSamples);
    gtk_label_set_text(GTK_LABEL(state->tps_sub), sub_str.c_str());
    gtk_widget_queue_draw(state->spark_area);

    // VRAM bar
    const uint64_t vram_ceil = (snap.vram_total_mib > 0)
                                   ? snap.vram_total_mib
                                   : estimate_vram_ceiling_mib(snap.vram_used_mib);
    const double vram_frac = (snap.vram_used_mib == 0 || vram_ceil == 0)
                                 ? 0.0
                                 : std::clamp(static_cast<double>(snap.vram_used_mib) /
                                                  static_cast<double>(vram_ceil),
                                              0.0, 1.0);
    std::string vram_txt = std::to_string(snap.vram_used_mib) + " MiB";
    if (snap.has_separate_vram_used && snap.vram_total_mib > 0) {
        vram_txt += " / " + std::to_string(snap.vram_total_mib) + " MiB";
    }
    if (snap.gpu_temp_c > 0.0f) {
        vram_txt += "  (" + format_double(snap.gpu_temp_c, 0) + " °C)";
    }
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(state->vram_bar), vram_frac);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(state->vram_bar), vram_txt.c_str());
    set_bar_severity(state->vram_bar, vram_frac);

    // KV Cache bar
    const float kv_pct = snap.kv_usage_pct();
    const double kv_frac = std::clamp(static_cast<double>(kv_pct) / 100.0, 0.0, 1.0);
    const std::string kv_txt = std::to_string(snap.kv_blocks_used) + "/" +
                               std::to_string(snap.kv_blocks_total) + " blk  (" +
                               format_double(kv_pct, 1) + "%)";
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(state->kv_bar), kv_frac);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(state->kv_bar), kv_txt.c_str());
    set_bar_severity(state->kv_bar, kv_frac);

    // Telemetry grid
    const std::string model_txt = snap.model_name.empty() ? "—" : snap.model_name;
    gtk_label_set_text(GTK_LABEL(state->model_val), model_txt.c_str());

    std::string prefill_txt = format_commas(snap.prompt_tokens_total) + " tok";
    if (snap.prefill_tps > 0.05f) {
        prefill_txt += " · " + format_double(snap.prefill_tps, 1) + " t/s";
    }
    if (snap.last_prompt_tokens > 0) {
        prefill_txt += " · ult " + format_commas(snap.last_prompt_tokens);
    }
    gtk_label_set_text(GTK_LABEL(state->prefill_val), prefill_txt.c_str());

    std::string decode_tok_txt = format_commas(snap.generated_tokens_total) + " tok";
    if (snap.avg_decode_tps > 0.05f) {
        decode_tok_txt += " · avg " + format_double(snap.avg_decode_tps, 1) + " t/s";
    }
    if (snap.last_completion_tokens > 0) {
        decode_tok_txt += " · ult " + format_commas(snap.last_completion_tokens);
    }
    gtk_label_set_text(GTK_LABEL(state->decode_tok_val), decode_tok_txt.c_str());

    const double prefix_pct = std::clamp(static_cast<double>(snap.prefix_cache_hit_rate) * 100.0, 0.0, 100.0);
    const std::string cache_tok_txt = format_commas(snap.cached_tokens_total) + " tok (" +
                                      format_double(prefix_pct, 1) + "%) · tot " +
                                      format_commas(snap.total_tokens());
    gtk_label_set_text(GTK_LABEL(state->cache_tok_val), cache_tok_txt.c_str());

    std::string req_txt = std::to_string(snap.requests_active) + "/" +
                          std::to_string(snap.max_slots > 0 ? snap.max_slots : 1) +
                          " ativo · " + format_commas(snap.requests_total) + " req";
    if (snap.requests_error > 0) {
        req_txt += " · " + std::to_string(snap.requests_error) + " err";
    }
    if (snap.slot_active) {
        req_txt += " (pos " + format_commas(snap.slot_pos) + ")";
    }
    gtk_label_set_text(GTK_LABEL(state->req_val), req_txt.c_str());

    std::string ram_txt = "—";
    if (snap.host_mem_total_mib > 0) {
        const uint64_t used_mib = snap.host_mem_used_mib();
        const double pct = (100.0 * static_cast<double>(used_mib)) / static_cast<double>(snap.host_mem_total_mib);
        ram_txt = format_double(static_cast<double>(used_mib) / 1024.0, 1) + " / " +
                  format_double(static_cast<double>(snap.host_mem_total_mib) / 1024.0, 1) +
                  " GiB (" + format_double(pct, 0) + "%)";
    }
    gtk_label_set_text(GTK_LABEL(state->ram_val), ram_txt.c_str());

    const std::string ttft_txt = format_double(snap.ttft_ms_p50, 1) + " ms / " +
                                 format_double(snap.ttft_ms_p95, 1) + " ms";
    gtk_label_set_text(GTK_LABEL(state->ttft_val), ttft_txt.c_str());

    const std::string prefix_txt = format_double(prefix_pct, 1) + "%";
    gtk_label_set_text(GTK_LABEL(state->prefix_val), prefix_txt.c_str());

    const std::string adv_txt = format_advisor_text(adv);
    gtk_label_set_text(GTK_LABEL(state->advisor_val), adv_txt.c_str());
    gtk_widget_remove_css_class(state->advisor_val, "advisor-ok");
    gtk_widget_remove_css_class(state->advisor_val, "advisor-warn");
    gtk_widget_remove_css_class(state->advisor_val, "advisor-dim");
    if (!adv.online) {
        gtk_widget_add_css_class(state->advisor_val, "advisor-dim");
    } else if (adv.is_noop()) {
        gtk_widget_add_css_class(state->advisor_val, "advisor-ok");
    } else {
        gtk_widget_add_css_class(state->advisor_val, "advisor-warn");
    }

    // Subsystem pills
    set_pill_state(state->daemon_pill, daemon_on, "ONLINE", "OFFLINE");
    set_pill_state(state->collie_pill, collie_on, "ONLINE", "OFFLINE");

    return G_SOURCE_REMOVE;
}

void poll_worker_loop(std::shared_ptr<DashAppState> state) {
    wh::WarpGridTelemetryClient client;
    wh::WarpGridAdvisor advisor;
    const int interval_ms = std::clamp(state->cfg.interval_ms, 100, 60000);
    const int http_timeout = std::clamp(interval_ms, 300, 1500);

    while (!state->stop.load()) {
        wh::WarpGridSnapshot snap{};
        std::string err;
        const bool ok = client.fetch_status(state->cfg.endpoint, snap, err, http_timeout);
        if (!ok) {
            snap.online = false;
        }
        const wh::AdvisorActions adv = advisor.evaluate(snap);
        const bool daemon_on = probe_unix_socket_online(state->daemon_sock, 80);
        const bool collie_on = probe_unix_socket_online(state->collie_sock, 80);

        {
            std::lock_guard<std::mutex> lk(state->mu);
            state->snap          = snap;
            state->adv           = adv;
            state->daemon_online = daemon_on;
            state->collie_online = collie_on;
            state->tps_history.push_back(snap.online ? static_cast<double>(snap.decode_tps) : 0.0);
            if (state->tps_history.size() > kSparklineMaxSamples) {
                state->tps_history.erase(
                    state->tps_history.begin(),
                    state->tps_history.begin() +
                        static_cast<std::ptrdiff_t>(state->tps_history.size() - kSparklineMaxSamples));
            }
        }

        if (state->alive.load() && !state->ui_update_pending.exchange(true)) {
            auto* payload = new IdlePayload{state};
            g_idle_add(on_idle_refresh_ui, payload);
        }

        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(interval_ms);
        while (!state->stop.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    }
}

gboolean on_reset_copy_label(gpointer user_data) {
    auto* state = static_cast<DashAppState*>(user_data);
    if (state && state->alive.load() && state->copy_btn) {
        gtk_button_set_label(GTK_BUTTON(state->copy_btn), "Copiar URL");
        state->copy_timer = 0;
    }
    return G_SOURCE_REMOVE;
}

void on_copy_url_clicked(GtkButton* /*btn*/, gpointer user_data) {
    auto* state = static_cast<DashAppState*>(user_data);
    if (!state || !state->alive.load()) return;

    GdkDisplay* display = gdk_display_get_default();
    if (display) {
        GdkClipboard* clip = gdk_display_get_clipboard(display);
        if (clip) {
            gdk_clipboard_set_text(clip, state->web_url.c_str());
        }
    }
    if (state->copy_btn) {
        gtk_button_set_label(GTK_BUTTON(state->copy_btn), "Copiado!");
        if (state->copy_timer != 0) {
            g_source_remove(state->copy_timer);
        }
        state->copy_timer = g_timeout_add(1200, on_reset_copy_label, state);
    }
}

void on_close_clicked(GtkButton* /*btn*/, gpointer user_data) {
    auto* win = GTK_WINDOW(user_data);
    if (win) gtk_window_close(win);
}

gboolean on_key_pressed(GtkEventControllerKey* /*ctrl*/,
                        guint keyval,
                        guint /*keycode*/,
                        GdkModifierType /*state*/,
                        gpointer user_data) {
    if (keyval == GDK_KEY_Escape || keyval == GDK_KEY_q || keyval == GDK_KEY_Q) {
        auto* win = GTK_WINDOW(user_data);
        if (win) gtk_window_close(win);
        return TRUE;
    }
    return FALSE;
}

void on_window_destroy(GtkWidget* /*widget*/, gpointer user_data) {
    auto* holder = static_cast<std::shared_ptr<DashAppState>*>(user_data);
    if (holder && *holder) {
        auto& st = *holder;
        st->alive.store(false);
        if (st->copy_timer != 0) {
            g_source_remove(st->copy_timer);
            st->copy_timer = 0;
        }
        st->window = nullptr;
        st->stop_worker();
    }
    delete holder;
}

void on_app_activate(GtkApplication* app, gpointer user_data) {
    const auto* cfg_ptr = static_cast<const DashConfig*>(user_data);
    auto state = std::make_shared<DashAppState>();
    state->cfg         = *cfg_ptr;
    state->web_url     = make_web_url(state->cfg.endpoint);
    state->daemon_sock = state->cfg.daemon_socket.empty()
                             ? default_daemon_socket_path()
                             : state->cfg.daemon_socket;
    state->collie_sock = state->cfg.collie_socket.empty()
                             ? default_collie_socket_path()
                             : state->cfg.collie_socket;
    state->tps_history.reserve(kSparklineMaxSamples + 4);

    // Load embedded dark theme CSS
    GtkCssProvider* css = gtk_css_provider_new();
#if GTK_CHECK_VERSION(4, 12, 0)
    gtk_css_provider_load_from_string(css, kDarkCss);
#else
    gtk_css_provider_load_from_data(css, kDarkCss, -1);
#endif
    if (GdkDisplay* display = gdk_display_get_default()) {
        gtk_style_context_add_provider_for_display(
            display, GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }
    g_object_unref(css);

    // Main window
    GtkWidget* win = gtk_application_window_new(app);
    state->window = win;
    gtk_window_set_title(GTK_WINDOW(win), "WarpGrid + MAKO");
    gtk_window_set_default_size(GTK_WINDOW(win), 520, 540);
    gtk_window_set_resizable(GTK_WINDOW(win), TRUE);
    gtk_widget_add_css_class(win, "mako-dash-window");

    // Header bar: Title + ONLINE/OFFLINE pill + dtype pill
    GtkWidget* header = gtk_header_bar_new();
    gtk_widget_add_css_class(header, "mako-header");
    gtk_header_bar_set_show_title_buttons(GTK_HEADER_BAR(header), TRUE);

    GtkWidget* title_lbl = gtk_label_new("WarpGrid + MAKO");
    gtk_widget_add_css_class(title_lbl, "title-main");
    gtk_header_bar_set_title_widget(GTK_HEADER_BAR(header), title_lbl);

    state->status_pill = gtk_label_new("OFFLINE");
    gtk_widget_add_css_class(state->status_pill, "pill");
    gtk_widget_add_css_class(state->status_pill, "pill-offline");
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), state->status_pill);

    state->dtype_pill = gtk_label_new("dtype: N/A");
    gtk_widget_add_css_class(state->dtype_pill, "pill-dtype");
    gtk_label_set_ellipsize(GTK_LABEL(state->dtype_pill), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(state->dtype_pill), 22);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), state->dtype_pill);

    gtk_window_set_titlebar(GTK_WINDOW(win), header);

    // Root vertical container
    GtkWidget* root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(root, 10);
    gtk_widget_set_margin_bottom(root, 10);
    gtk_widget_set_margin_start(root, 12);
    gtk_widget_set_margin_end(root, 12);
    gtk_window_set_child(GTK_WINDOW(win), root);

    // Card 1: Big tok/s readout + Cairo sparkline
    GtkWidget* hero_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(hero_card, "card");

    GtkWidget* hero_top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    state->tps_value = gtk_label_new("0.0");
    gtk_widget_add_css_class(state->tps_value, "hero-tps");
    gtk_widget_set_halign(state->tps_value, GTK_ALIGN_START);

    GtkWidget* tps_unit = gtk_label_new("tok/s");
    gtk_widget_add_css_class(tps_unit, "hero-unit");
    gtk_widget_set_valign(tps_unit, GTK_ALIGN_BASELINE_CENTER);

    state->tps_sub = gtk_label_new("peak 0.0 tok/s  ·  0/60 samples");
    gtk_widget_add_css_class(state->tps_sub, "hero-sub");
    gtk_widget_set_hexpand(state->tps_sub, TRUE);
    gtk_widget_set_halign(state->tps_sub, GTK_ALIGN_END);
    gtk_widget_set_valign(state->tps_sub, GTK_ALIGN_CENTER);

    gtk_box_append(GTK_BOX(hero_top), state->tps_value);
    gtk_box_append(GTK_BOX(hero_top), tps_unit);
    gtk_box_append(GTK_BOX(hero_top), state->tps_sub);
    gtk_box_append(GTK_BOX(hero_card), hero_top);

    state->spark_area = gtk_drawing_area_new();
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(state->spark_area), 84);
    gtk_widget_set_hexpand(state->spark_area, TRUE);
    gtk_widget_set_vexpand(state->spark_area, TRUE);
    gtk_drawing_area_set_draw_func(
        GTK_DRAWING_AREA(state->spark_area), draw_sparkline_cb, state.get(), nullptr);
    gtk_box_append(GTK_BOX(hero_card), state->spark_area);
    gtk_box_append(GTK_BOX(root), hero_card);

    // Card 2: Native GtkProgressBars for VRAM and KV Cache
    GtkWidget* bars_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(bars_card, "card");

    GtkWidget* vram_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget* vram_lbl = gtk_label_new("VRAM");
    gtk_widget_add_css_class(vram_lbl, "section-label");
    gtk_widget_set_size_request(vram_lbl, 68, -1);
    gtk_label_set_xalign(GTK_LABEL(vram_lbl), 0.0f);
    state->vram_bar = gtk_progress_bar_new();
    gtk_widget_add_css_class(state->vram_bar, "mako-bar");
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(state->vram_bar), TRUE);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(state->vram_bar), "0 MiB");
    gtk_widget_set_hexpand(state->vram_bar, TRUE);
    gtk_box_append(GTK_BOX(vram_row), vram_lbl);
    gtk_box_append(GTK_BOX(vram_row), state->vram_bar);

    GtkWidget* kv_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget* kv_lbl = gtk_label_new("KV Cache");
    gtk_widget_add_css_class(kv_lbl, "section-label");
    gtk_widget_set_size_request(kv_lbl, 68, -1);
    gtk_label_set_xalign(GTK_LABEL(kv_lbl), 0.0f);
    state->kv_bar = gtk_progress_bar_new();
    gtk_widget_add_css_class(state->kv_bar, "mako-bar");
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(state->kv_bar), TRUE);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(state->kv_bar), "0/0 blk (0.0%)");
    gtk_widget_set_hexpand(state->kv_bar, TRUE);
    gtk_box_append(GTK_BOX(kv_row), kv_lbl);
    gtk_box_append(GTK_BOX(kv_row), state->kv_bar);

    gtk_box_append(GTK_BOX(bars_card), vram_row);
    gtk_box_append(GTK_BOX(bars_card), kv_row);
    gtk_box_append(GTK_BOX(root), bars_card);

    // Card 3: Telemetry grid (TTFT p50/p95, Prefix Cache Hit, Advisor status)
    GtkWidget* grid_card = gtk_grid_new();
    gtk_widget_add_css_class(grid_card, "card");
    gtk_grid_set_row_spacing(GTK_GRID(grid_card), 5);
    gtk_grid_set_column_spacing(GTK_GRID(grid_card), 12);

    auto add_metric_row = [&](int row, const char* key, GtkWidget** out_val, const char* init_txt) {
        GtkWidget* k = gtk_label_new(key);
        gtk_widget_add_css_class(k, "metric-key");
        gtk_label_set_xalign(GTK_LABEL(k), 0.0f);
        gtk_grid_attach(GTK_GRID(grid_card), k, 0, row, 1, 1);

        GtkWidget* v = gtk_label_new(init_txt);
        gtk_widget_add_css_class(v, "metric-val");
        gtk_label_set_xalign(GTK_LABEL(v), 1.0f);
        gtk_label_set_ellipsize(GTK_LABEL(v), PANGO_ELLIPSIZE_END);
        gtk_widget_set_hexpand(v, TRUE);
        gtk_grid_attach(GTK_GRID(grid_card), v, 1, row, 1, 1);
        *out_val = v;
    };

    add_metric_row(0, "Modelo", &state->model_val, "—");
    add_metric_row(1, "Prefill (Prompt)", &state->prefill_val, "0 tok");
    add_metric_row(2, "Decode (Gerado)", &state->decode_tok_val, "0 tok");
    add_metric_row(3, "Cache / Total", &state->cache_tok_val, "0 tok (0.0%)");
    add_metric_row(4, "Slots / Reqs", &state->req_val, "0/1 ativo · 0 req");
    add_metric_row(5, "RAM Host", &state->ram_val, "—");
    add_metric_row(6, "TTFT p50 / p95", &state->ttft_val, "0.0 ms / 0.0 ms");
    add_metric_row(7, "Prefix Cache Hit", &state->prefix_val, "0.0%");
    add_metric_row(8, "Advisor", &state->advisor_val, "OFFLINE (noop)");
    gtk_widget_add_css_class(state->advisor_val, "advisor-dim");
    gtk_box_append(GTK_BOX(root), grid_card);

    // Card 4: Subsystem badges (mako-daemon & Collie Bridge)
    GtkWidget* sub_card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(sub_card, "card");

    GtkWidget* daemon_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget* daemon_lbl = gtk_label_new("mako-daemon");
    gtk_widget_add_css_class(daemon_lbl, "metric-key");
    state->daemon_pill = gtk_label_new("OFFLINE");
    gtk_widget_add_css_class(state->daemon_pill, "pill");
    gtk_widget_add_css_class(state->daemon_pill, "pill-offline");
    gtk_box_append(GTK_BOX(daemon_box), daemon_lbl);
    gtk_box_append(GTK_BOX(daemon_box), state->daemon_pill);

    GtkWidget* spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(spacer, TRUE);

    GtkWidget* collie_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget* collie_lbl = gtk_label_new("Collie Bridge");
    gtk_widget_add_css_class(collie_lbl, "metric-key");
    state->collie_pill = gtk_label_new("OFFLINE");
    gtk_widget_add_css_class(state->collie_pill, "pill");
    gtk_widget_add_css_class(state->collie_pill, "pill-offline");
    gtk_box_append(GTK_BOX(collie_box), collie_lbl);
    gtk_box_append(GTK_BOX(collie_box), state->collie_pill);

    gtk_box_append(GTK_BOX(sub_card), daemon_box);
    gtk_box_append(GTK_BOX(sub_card), spacer);
    gtk_box_append(GTK_BOX(sub_card), collie_box);
    gtk_box_append(GTK_BOX(root), sub_card);

    // Footer: Selectable & clickable URL + Copiar URL + Fechar
    GtkWidget* footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gchar* esc_url = g_markup_escape_text(state->web_url.c_str(), -1);
    std::string url_markup = std::string("<a href=\"") + esc_url + "\">" + esc_url + "</a>";
    g_free(esc_url);

    GtkWidget* url_lbl = gtk_label_new(nullptr);
    gtk_label_set_markup(GTK_LABEL(url_lbl), url_markup.c_str());
    gtk_label_set_selectable(GTK_LABEL(url_lbl), TRUE);
    gtk_label_set_ellipsize(GTK_LABEL(url_lbl), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_xalign(GTK_LABEL(url_lbl), 0.0f);
    gtk_widget_set_hexpand(url_lbl, TRUE);
    gtk_widget_add_css_class(url_lbl, "url-label");

    state->copy_btn = gtk_button_new_with_label("Copiar URL");
    gtk_widget_add_css_class(state->copy_btn, "mako-btn");
    g_signal_connect(state->copy_btn, "clicked", G_CALLBACK(on_copy_url_clicked), state.get());

    GtkWidget* close_btn = gtk_button_new_with_label("Fechar");
    gtk_widget_add_css_class(close_btn, "mako-btn-close");
    g_signal_connect(close_btn, "clicked", G_CALLBACK(on_close_clicked), win);

    gtk_box_append(GTK_BOX(footer), url_lbl);
    gtk_box_append(GTK_BOX(footer), state->copy_btn);
    gtk_box_append(GTK_BOX(footer), close_btn);
    gtk_box_append(GTK_BOX(root), footer);

    // Keyboard shortcuts (Esc / q closes cleanly)
    GtkEventController* key_ctrl = gtk_event_controller_key_new();
    g_signal_connect(key_ctrl, "key-pressed", G_CALLBACK(on_key_pressed), win);
    gtk_widget_add_controller(win, key_ctrl);

    // Start background polling thread & bind lifecycle to window destroy
    state->alive.store(true);
    auto* holder = new std::shared_ptr<DashAppState>(state);
    g_signal_connect(win, "destroy", G_CALLBACK(on_window_destroy), holder);

    state->worker = std::thread(poll_worker_loop, state);

    gtk_window_present(GTK_WINDOW(win));
}

void print_help(const char* argv0) {
    std::printf(
        "mako-dash v%s — Ultra-light native GTK4 WarpGrid + MAKO dashboard\n"
        "Usage: %s [options]\n\n"
        "Options:\n"
        "  --endpoint <url>         WarpGrid HTTP endpoint (default: http://127.0.0.1:38471)\n"
        "  --interval-ms <N>        Poll interval in milliseconds (default: 500)\n"
        "  --daemon-socket <path>   Override mako-daemon AF_UNIX socket path\n"
        "  --collie-socket <path>   Override Collie durable AF_UNIX socket path\n"
        "  --mako-bin <path>        Explicit path to `mako` binary for TUI fallback\n"
        "  --tui                    Force terminal TUI fallback (`mako dashboard`)\n"
        "  -v, --version            Show version and exit\n"
        "  -h, --help               Show this help and exit\n\n"
        "Headless behavior:\n"
        "  When both $DISPLAY and $WAYLAND_DISPLAY are unset/empty (e.g. SSH / server),\n"
        "  mako-dash automatically execs `mako dashboard` for a zero-dependency TUI.\n",
        kDashVersion, argv0 ? argv0 : "mako-dash");
}

} // namespace

int main(int argc, char** argv) {
    DashConfig cfg;

    auto parse_int = [](const char* s, int& out) -> bool {
        try {
            std::string str(s);
            size_t pos = 0;
            const int v = std::stoi(str, &pos);
            if (pos != str.size()) return false;
            out = v;
            return true;
        } catch (...) {
            return false;
        }
    };

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            print_help(argv[0]);
            return 0;
        } else if (a == "-v" || a == "--version") {
            std::printf("mako-dash %s (GTK %d.%d.%d)\n",
                        kDashVersion, GTK_MAJOR_VERSION, GTK_MINOR_VERSION, GTK_MICRO_VERSION);
            return 0;
        } else if (a == "--tui") {
            cfg.force_tui = true;
        } else if (a == "--endpoint" && i + 1 < argc) {
            cfg.endpoint = argv[++i];
        } else if (a == "--interval-ms" && i + 1 < argc) {
            int v = 0;
            if (!parse_int(argv[++i], v) || v < 50) {
                std::fprintf(stderr, "mako-dash: invalid --interval-ms (expected integer >= 50)\n");
                return 1;
            }
            cfg.interval_ms = v;
        } else if (a == "--daemon-socket" && i + 1 < argc) {
            cfg.daemon_socket = argv[++i];
        } else if (a == "--collie-socket" && i + 1 < argc) {
            cfg.collie_socket = argv[++i];
        } else if (a == "--mako-bin" && i + 1 < argc) {
            cfg.mako_bin = argv[++i];
        } else {
            std::fprintf(stderr, "mako-dash: unknown option '%s' (try --help)\n", a.c_str());
            return 1;
        }
    }

    // Automatic headless fallback before touching GTK
    if (cfg.force_tui || is_headless_env()) {
        return exec_tui_fallback(cfg);
    }

    GtkApplication* app = gtk_application_new("dev.mako.dashboard", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(on_app_activate), &cfg);
    const int status = g_application_run(G_APPLICATION(app), 0, nullptr);
    g_object_unref(app);
    return status;
}
