#include "tui/widgets.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace wh::tui {

namespace {

std::string strip_http_scheme_compact(const std::string& url, int max_width = 0) {
    std::string out = url;
    if (out.rfind("http://", 0) == 0)  out = out.substr(7);
    else if (out.rfind("https://", 0) == 0) out = out.substr(8);
    if (max_width > 0 && static_cast<int>(out.size()) > max_width) {
        if (out.rfind("127.0.0.1:", 0) == 0) {
            out = out.substr(9); // ":38471/dashboard" fits cleanly inside narrow sidebar!
        } else if (out.rfind("localhost:", 0) == 0) {
            out = out.substr(9);
        }
    }
    return out;
}

// Longest variant that fits inside a bar of `w` cells: "76K/262K 29%" -> "76K 29%" -> "29%".
std::string format_ctx_label(uint32_t used, uint32_t limit, float pct, int w) {
    char pbuf[16];
    if (pct > 0.0f && pct < 1.0f) std::snprintf(pbuf, sizeof(pbuf), "<1%%");
    else                          std::snprintf(pbuf, sizeof(pbuf), "%.0f%%", pct);
    if (used > 0 && limit > 0) {
        const std::string u = format_tokens_tight(used);
        const std::string full = u + "/" + format_tokens_tight(limit) + " " + pbuf;
        if (utf8_display_width(full) <= w) return full;
        const std::string mid = u + " " + pbuf;
        if (utf8_display_width(mid) <= w) return mid;
    }
    return pbuf;
}

// Dark or light text, whichever reads better on `bg`.
Rgb ink_on(Rgb bg) {
    const int luma = (299 * bg.r + 587 * bg.g + 114 * bg.b) / 1000;
    return luma >= 110 ? Rgb{16, 16, 16} : Rgb{255, 255, 255};
}

// CTX / EFF / TOT rows shared by the docked sidebar and the full box.
int draw_token_bars(Screen& scr, const Theme& t, const CockpitSnapshot& c, int ix, int y, int iw, int y_end) {
    const int bw = iw - 4;
    const Rgb zc = zone_color(c.zone, t);
    const uint64_t total = c.total_input_tokens + c.total_output_tokens;
    struct Row { const char* name; float pct; std::string label; Rgb fill; };
    const Row rows[] = {
        {"CTX ", c.ctx_pct, format_ctx_label(c.ctx_used_tokens, c.ctx_hard_limit, c.ctx_pct, bw), zc},
        {"EFF ", c.effective_ctx_pct,
         format_ctx_label(c.ctx_used_tokens, c.ctx_effective_limit, c.effective_ctx_pct, bw), zc},
        {"TOT ", session_total_fill_pct(total), format_session_total_label(c, bw), t.cyan},
    };
    for (const auto& row : rows) {
        if (y >= y_end) break;
        scr.draw_text(ix, y, iw, row.name, t.fg_bright, t.bg_sidebar, true);
        draw_labeled_bar(scr, ix + 4, y, bw, row.pct, row.label, row.fill, ink_on(row.fill),
                         t.bg_selection, t.fg_bright);
        ++y;
    }
    return y;
}

} // namespace

void draw_labeled_bar(Screen& scr, int x, int y, int w, float pct, const std::string& label_inside,
                      Rgb fill_bg, Rgb fill_fg, Rgb track_bg, Rgb track_fg) {
    if (w <= 0) return;
    const float p = std::isfinite(pct) ? std::clamp(pct, 0.0f, 100.0f) : 0.0f;
    int filled = static_cast<int>(std::lround(p * static_cast<float>(w) / 100.0f));
    if (p > 0.0f) filled = std::max(filled, 1); // "some" never looks like "none"
    if (filled > 0) scr.fill_rect(x, y, filled, 1, fill_bg, fill_fg);
    if (filled < w) scr.fill_rect(x + filled, y, w - filled, 1, track_bg, track_fg);

    const std::string label = utf8_truncate(label_inside, w);
    int cx = x + (w - utf8_display_width(label)) / 2;
    for (size_t pos = 0; pos < label.size();) {
        uint32_t cp = 0;
        const size_t adv = utf8_next_codepoint(label, pos, cp);
        if (adv == 0) break;
        const bool on_fill = cx < x + filled;
        cx += scr.draw_text(cx, y, x + w - cx, label.substr(pos, adv),
                            on_fill ? fill_fg : track_fg, on_fill ? fill_bg : track_bg, true);
        pos += adv;
    }
}

std::string format_session_total_label(const CockpitSnapshot& c, int max_w) {
    const uint64_t total = c.total_input_tokens + c.total_output_tokens;
    const std::string head = (total < 1000000ULL) ? format_tokens_compact(total) : format_tokens_tight(total);
    const uint64_t cached = std::min(c.total_cached_tokens, c.total_input_tokens);
    const std::string full = head + " (" +
        (cached > 0 ? format_tokens_tight(total - cached) + " new)"
                    : format_tokens_tight(c.total_output_tokens) + " out)");
    return (utf8_display_width(full) <= max_w) ? full : head;
}

// There is no session token cap to measure against, so the bar grows on a log scale:
// 1K ~ 8%, 48K ~ 42%, 1M ~ 75%, 10M+ full.
float session_total_fill_pct(uint64_t total_tokens) {
    const double k = static_cast<double>(total_tokens) / 1000.0;
    return static_cast<float>(std::min(100.0, 100.0 * std::log10(1.0 + k) / std::log10(1.0 + 10000.0)));
}

std::string render_sparkline(const std::vector<float>& vals, int max_width) {
    static const char* const kBlocks[8] = {"▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
    if (max_width <= 0) return {};
    if (vals.empty()) {
        std::string empty_line;
        for (int i = 0; i < std::min(max_width, 8); ++i) empty_line += kBlocks[0];
        return empty_line;
    }

    size_t start = vals.size() > static_cast<size_t>(max_width)
                       ? vals.size() - static_cast<size_t>(max_width)
                       : 0;
    float min_v = vals[start];
    float max_v = vals[start];
    for (size_t i = start; i < vals.size(); ++i) {
        min_v = std::min(min_v, vals[i]);
        max_v = std::max(max_v, vals[i]);
    }

    std::string out;
    out.reserve((vals.size() - start) * 3);
    float span = max_v - min_v;
    for (size_t i = start; i < vals.size(); ++i) {
        int lvl = 0;
        if (span > 1e-6f) {
            float norm = (vals[i] - min_v) / span;
            lvl = std::clamp(static_cast<int>(std::lround(norm * 7.0f)), 0, 7);
        } else if (max_v > 0.0f) {
            lvl = 3;
        }
        out += kBlocks[lvl];
    }
    return out;
}

void render_left_bottom_cockpit(Screen& scr, const WorkbenchState& st, const Rect& r) {
    if (r.w < 10 || r.h < 4) return;
    const Theme& t = st.theme;
    const CockpitSnapshot& c = st.cockpit;
    bool focused = (st.focused_pane == 2);

    int ix = r.x;
    int iw = r.w;
    int y  = r.y;
    int y_end = r.y + r.h;

    // Header divider
    scr.draw_hline(ix, y, iw, "─", focused ? t.border_focus : t.border, t.bg_sidebar);
    scr.draw_text(ix + 1, y, std::max(0, iw - 2), " COCKPIT (LIVE) ",
                  focused ? t.fg_bright : t.cyan, t.bg_sidebar, true);
    ++y;

    const Rgb zc = zone_color(c.zone, t);
    const Rgb vc = verdict_color(c.verdict, t);
    char buf[128];

    // Rows 1-3: CTX / EFF / TOT, each a full-width bar with its numbers inside
    y = draw_token_bars(scr, t, c, ix, y, iw, y_end);

    // Row 4: Verdict (OK / COMPACTAR / HANDOFF / LOOP! (Nx)) + Zone badge
    if (y < y_end) {
        std::string vstr = format_verdict_badge(c);
        std::string zstr = zone_name(c.zone);
        if (c.verdict == CockpitVerdict::Loop) {
            scr.fill_rect(ix, y, iw, 1, t.bg_diff_del, t.red);
            int cx = ix;
            cx += scr.draw_text(cx, y, iw, "Verdict: ", t.fg_bright, t.bg_diff_del, true);
            cx += scr.draw_text(cx, y, iw - (cx - ix), vstr, t.red, t.bg_diff_del, true);
            int zw = utf8_display_width(zstr);
            if (cx + 1 + zw <= ix + iw) {
                scr.draw_text(ix + iw - zw, y, zw, zstr, zc, t.bg_diff_del, true);
            }
        } else {
            int cx = ix;
            cx += scr.draw_text(cx, y, iw, "Verdict: ", t.fg_dim, t.bg_sidebar);
            cx += scr.draw_text(cx, y, iw - (cx - ix), vstr, vc, t.bg_sidebar, true);
            int zw = utf8_display_width(zstr);
            if (cx + 1 + zw <= ix + iw) {
                scr.draw_text(ix + iw - zw, y, zw, zstr, zc, t.bg_sidebar, true);
            }
        }
        ++y;
    }

    // Row 5: Critical Cache Break alert (in compact mode) OR Payback/Handoffs OR Live Prefill/Decode Token Totals
    if (y < y_end) {
        if (c.prefix_mutations > 0 && r.h <= 8) {
            std::string alert = "CACHE BREAK @ blk " + std::to_string(std::max(0, c.last_mutation_block));
            scr.fill_rect(ix, y, iw, 1, t.bg_diff_del, t.red);
            scr.draw_text(ix, y, iw, alert, t.red, t.bg_diff_del, true);
        } else if (r.h <= 8 && !c.dashboard_url.empty() &&
                   c.payback_turns <= 0.0f && c.handoff_count == 0 && c.artifacts_pruned == 0 &&
                   c.total_input_tokens == 0 && c.total_output_tokens == 0) {
            std::string dline = "Dash: " + strip_http_scheme_compact(c.dashboard_url, iw - 6);
            scr.draw_text(ix, y, iw, dline, t.cyan, t.bg_sidebar);
        } else if (c.payback_turns > 0.0f) {
            int cx = ix;
            std::snprintf(buf, sizeof(buf), "Payback: %.1ft", c.payback_turns);
            cx += scr.draw_text(cx, y, iw, buf, t.yellow, t.bg_sidebar, true);
            std::string hpart = " | Handoffs:" + std::to_string(c.handoff_count);
            if (cx + utf8_display_width(hpart) > ix + iw) {
                hpart = " Handoffs:" + std::to_string(c.handoff_count);
            }
            scr.draw_text(cx, y, iw - (cx - ix), hpart, c.handoff_count > 0 ? t.purple : t.fg_dim, t.bg_sidebar);
        } else if (c.total_input_tokens > 0 || c.total_output_tokens > 0) {
            std::string line = "In " + format_tokens_tight(c.total_input_tokens) +
                               " | Out " + format_tokens_tight(c.total_output_tokens);
            if (c.handoff_count > 0 || c.artifacts_pruned > 0) {
                line += " | H:" + std::to_string(c.handoff_count) + " P:" + std::to_string(c.artifacts_pruned);
            }
            scr.draw_text(ix, y, iw, line, t.cyan, t.bg_sidebar);
        } else {
            std::snprintf(buf, sizeof(buf), "Handoffs: %u | Pruned: %u", c.handoff_count, c.artifacts_pruned);
            scr.draw_text(ix, y, iw, buf, c.handoff_count > 0 ? t.purple : t.fg_dim, t.bg_sidebar);
        }
        ++y;
    }

    // Row 6: In compact mode (r.h <= 8), show Hit % | Collie ● cleanly; when expanded, show Hit | Reread | 30m
    if (y < y_end) {
        Rgb hit_fg = (c.cache_hit_pct >= 85.0f)
                         ? t.green
                         : ((c.cache_hit_pct >= 60.0f)
                                ? t.yellow
                                : ((c.warpgrid_connected && c.prefix_mutations == 0 && c.cache_hit_pct < 0.5f)
                                       ? t.fg_dim
                                       : t.red));
        if (r.h <= 8) {
            std::snprintf(buf, sizeof(buf), "Hit %.0f%%", c.cache_hit_pct);
            int cx = ix;
            cx += scr.draw_text(cx, y, iw, buf, hit_fg, t.bg_sidebar);
            std::string ctag = (c.collie_phone_active || c.collie_listening) ? " | Collie ●" : " | Collie -";
            Rgb cfg = c.collie_phone_active ? t.green : (c.collie_listening ? t.cyan : t.fg_dim);
            cx += scr.draw_text(cx, y, iw - (cx - ix), ctag, cfg, t.bg_sidebar, c.collie_phone_active || c.collie_listening);
            if (iw - (cx - ix) >= 8) {
                scr.draw_text(cx, y, iw - (cx - ix), " · F5", t.fg_dim, t.bg_sidebar);
            }
        } else {
            std::string s30 = format_tokens_tight(c.spend_30m_weighted);
            if (iw >= 30) {
                std::snprintf(buf, sizeof(buf), "Hit %.0f%% | Reread %.0f%% | 30m %s",
                              c.cache_hit_pct, c.reread_share_pct, s30.c_str());
            } else {
                std::snprintf(buf, sizeof(buf), "Hit %.0f%%|Reread %.0f%%|30m %s",
                              c.cache_hit_pct, c.reread_share_pct, s30.c_str());
            }
            scr.draw_text(ix, y, iw, buf, hit_fg, t.bg_sidebar);
        }
        ++y;
    }

    // Row 7: Sparkline | Burn/m
    if (y < y_end) {
        std::string burn = " | Burn " + format_tokens_compact(static_cast<uint64_t>(std::max(0.0f, c.burn_tok_per_min))) + "/m";
        int bw = utf8_display_width(burn);
        int sw = std::clamp(iw - 7 - bw, 4, 10);
        std::string sp = render_sparkline(c.burn_sparkline, sw);
        int cx = ix;
        cx += scr.draw_text(cx, y, iw, "Spark: ", t.fg_dim, t.bg_sidebar);
        cx += scr.draw_text(cx, y, iw - (cx - ix), sp, zc, t.bg_sidebar);
        scr.draw_text(cx, y, iw - (cx - ix), burn, t.cyan, t.bg_sidebar);
        ++y;
    }

    // Row 8: Machine Health (RAM + VRAM when GPU online, else RAM + PSI)
    if (y < y_end) {
        Rgb psi_fg = t.green;
        if (c.vram_used_mib > 0 && c.machine.mem_total_bytes > 0 && c.machine.pressure_level < 2) {
            const uint64_t used_b = (c.machine.mem_total_bytes > c.machine.mem_avail_bytes)
                                        ? (c.machine.mem_total_bytes - c.machine.mem_avail_bytes)
                                        : 0;
            constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
            std::snprintf(buf, sizeof(buf), "RAM %.0f/%.0fG | VRAM %.1fG",
                          static_cast<double>(used_b) / kGiB,
                          static_cast<double>(c.machine.mem_total_bytes) / kGiB,
                          static_cast<double>(c.vram_used_mib) / 1024.0);
            scr.draw_text(ix, y, iw, buf, t.fg_bright, t.bg_sidebar);
        } else {
            std::string mstr = format_machine_health(c.machine, psi_fg, t);
            scr.draw_text(ix, y, iw, mstr, psi_fg, t.bg_sidebar, c.machine.pressure_level >= 2);
        }
        ++y;
    }

    // Row 9: Prefix Cache Break alert OR WG tok/s (Decode/Prefill) | Mut:0 | Collie ●
    if (y < y_end) {
        if (c.prefix_mutations > 0) {
            std::string alert = "CACHE BREAK @ blk " + std::to_string(std::max(0, c.last_mutation_block));
            scr.fill_rect(ix, y, iw, 1, t.bg_diff_del, t.red);
            scr.draw_text(ix, y, iw, alert, t.red, t.bg_diff_del, true);
            ++y;
        } else {
            int cx = ix;
            if (c.warpgrid_connected) {
                std::snprintf(buf, sizeof(buf), "WG %.0ft/s", c.decode_tok_s);
                cx += scr.draw_text(cx, y, iw, buf, t.green, t.bg_sidebar, true);
            } else {
                cx += scr.draw_text(cx, y, iw, "WG off", t.fg_dim, t.bg_sidebar);
            }
            cx += scr.draw_text(cx, y, iw - (cx - ix), " | Mut:0", t.green, t.bg_sidebar);
            std::string ctag = (c.collie_phone_active || c.collie_listening) ? " | Collie ●" : " | Collie -";
            Rgb cfg = c.collie_phone_active ? t.green : (c.collie_listening ? t.cyan : t.fg_dim);
            scr.draw_text(cx, y, iw - (cx - ix), ctag, cfg, t.bg_sidebar, c.collie_phone_active || c.collie_listening);
            ++y;
        }
    }

    // Row 10 (when height allows): WarpGrid HiCache tier/usage/cap OR Frontier Token/$ Savings
    if (y < y_end) {
        if (c.prefix_mutations > 0) {
            int cx = ix;
            std::snprintf(buf, sizeof(buf), "WG %.0ft/s", c.decode_tok_s);
            cx += scr.draw_text(cx, y, iw, c.warpgrid_connected ? buf : "WG off",
                                c.warpgrid_connected ? t.green : t.fg_dim, t.bg_sidebar);
            std::string ctag = (c.collie_phone_active || c.collie_listening) ? " | Collie ●" : " | Collie -";
            Rgb cfg = c.collie_phone_active ? t.green : (c.collie_listening ? t.cyan : t.fg_dim);
            scr.draw_text(cx, y, iw - (cx - ix), ctag, cfg, t.bg_sidebar, c.collie_phone_active || c.collie_listening);
            ++y;
        } else if (c.warpgrid_connected && c.kv_blocks_total > 0) {
            const float hcp = (c.hicache_usage_pct > 0.0f) ? c.hicache_usage_pct : c.kv_usage_pct;
            const uint32_t cap_toks = (c.hicache_token_capacity > 0)
                                          ? c.hicache_token_capacity
                                          : (c.kv_blocks_total * 64u);
            const std::string tier = c.hicache_tier.empty() ? "HiC" : c.hicache_tier;
            const std::string cap_s = format_tokens_tight(cap_toks);
            if (iw >= 28) {
                std::snprintf(buf, sizeof(buf), "HiC %s %.0f%% %u/%u %s",
                              tier.c_str(), hcp, c.kv_blocks_used, c.kv_blocks_total, cap_s.c_str());
            } else {
                std::snprintf(buf, sizeof(buf), "HiC %.0f%% %u/%u %s",
                              hcp, c.kv_blocks_used, c.kv_blocks_total, cap_s.c_str());
            }
            Rgb hc_fg = (c.hicache_pressure >= 2 || hcp >= 80.0f)
                            ? t.red
                            : ((c.hicache_pressure == 1 || hcp >= 70.0f) ? t.orange : t.cyan);
            scr.draw_text(ix, y, iw, buf, hc_fg, t.bg_sidebar, c.hicache_pressure >= 1);
            ++y;
        } else if (c.tokens_saved_cache + c.tokens_saved_compaction > 0) {
            const uint64_t tot_saved = c.tokens_saved_cache + c.tokens_saved_compaction;
            std::string sline = "Saved " + format_tokens_tight(tot_saved);
            if (c.usd_saved_total >= 0.0005) {
                char ubuf[24];
                if (c.usd_saved_total < 0.01) std::snprintf(ubuf, sizeof(ubuf), "$%.4f", c.usd_saved_total);
                else if (c.usd_saved_total < 10.0) std::snprintf(ubuf, sizeof(ubuf), "$%.3f", c.usd_saved_total);
                else std::snprintf(ubuf, sizeof(ubuf), "$%.2f", c.usd_saved_total);
                sline += " (";
                sline += ubuf;
                sline += ")";
            }
            scr.draw_text(ix, y, iw, sline, t.green, t.bg_sidebar, true);
            ++y;
        } else {
            if (c.prefill_tok_s > 0.5f) {
                std::snprintf(buf, sizeof(buf), "KV %u/%u | PF %.0ft/s",
                              c.kv_blocks_used, c.kv_blocks_total, c.prefill_tok_s);
            } else if (c.ttft_ms_p50 > 0.5f) {
                std::snprintf(buf, sizeof(buf), "KV %u/%u | TTFT %.1fs",
                              c.kv_blocks_used, c.kv_blocks_total, c.ttft_ms_p50 / 1000.0f);
            } else {
                std::snprintf(buf, sizeof(buf), "KV %u/%u | SSD %s",
                              c.kv_blocks_used, c.kv_blocks_total,
                              c.ssd_cache_enabled ? "ON" : "OFF");
            }
            scr.draw_text(ix, y, iw, buf, t.fg_dim, t.bg_sidebar);
            ++y;
        }
    }

    // Row 11 (when height allows and WarpGrid dashboard URL is active)
    if (y < y_end && !c.dashboard_url.empty()) {
        std::string dline = "Dash: " + strip_http_scheme_compact(c.dashboard_url, iw - 6);
        scr.draw_text(ix, y, iw, dline, t.cyan, t.bg_sidebar);
        ++y;
    }
}

void render_right_cockpit(Screen& scr, const WorkbenchState& st, const Rect& r) {
    if (r.w < 10 || r.h < 5) return;
    const Theme& t = st.theme;
    const CockpitSnapshot& c = st.cockpit;
    bool focused = (st.focused_pane == 2);
    Rgb bfg = focused ? t.border_focus : t.border;
    Rgb tfg = focused ? t.fg_bright : t.cyan;

    scr.draw_box(r.x, r.y, r.w, r.h, "COCKPIT (LIVE)", bfg, tfg, t.bg_sidebar, true);

    int ix = r.x + 1;
    int iw = r.w - 2;
    int y  = r.y + 1;
    int y_end = r.y + r.h - 1;
    if (iw <= 0 || y >= y_end) return;

    const bool spacious = (y_end - y) >= 26;
    const Rgb zc = zone_color(c.zone, t);
    const Rgb vc = verdict_color(c.verdict, t);
    char buf[96];

    auto draw_kv = [&](const std::string& k, const std::string& v, Rgb vfg, bool vbold = false) {
        if (y >= y_end) return;
        scr.draw_text(ix, y, iw, k, t.fg_dim, t.bg_sidebar);
        int vw = utf8_display_width(v);
        int vx = std::max(ix + utf8_display_width(k) + 1, ix + iw - vw);
        scr.draw_text(vx, y, ix + iw - vx, v, vfg, t.bg_sidebar, vbold);
        ++y;
    };

    // 1. CTX, EFF & TOT bars + Zone + Verdict + Payback
    y = draw_token_bars(scr, t, c, ix, y, iw, y_end);
    if (y < y_end) {
        std::snprintf(buf, sizeof(buf), "%s (auto@%.0f%%)", zone_name(c.zone), st.auto_handoff_pct);
        int cx = ix;
        cx += scr.draw_text(cx, y, iw, "Zone: ", t.fg_dim, t.bg_sidebar);
        scr.draw_text(cx, y, iw - (cx - ix), buf, zc, t.bg_sidebar, true);
        ++y;
    }
    if (y < y_end) {
        std::string vstr = format_verdict_badge(c);
        if (c.verdict == CockpitVerdict::Loop) {
            scr.fill_rect(ix, y, iw, 1, t.bg_diff_del, t.red);
            int cx = ix;
            cx += scr.draw_text(cx, y, iw, "Verdict: ", t.fg_bright, t.bg_diff_del, true);
            scr.draw_text(cx, y, iw - (cx - ix), vstr, t.red, t.bg_diff_del, true);
            ++y;
        } else {
            draw_kv("Verdict:", vstr, vc, true);
        }
    }
    if (c.payback_turns > 0.0f) {
        std::snprintf(buf, sizeof(buf), "%.1ft", c.payback_turns);
        draw_kv("Payback:", buf, t.yellow, true);
    }

    if (spacious && y < y_end) {
        scr.draw_hline(ix, y++, iw, "─", t.border, t.bg_sidebar);
    }

    // 2. Cache Hit / Input / Reread / Cached / 30m Spend / Burn / Sparkline
    {
        std::snprintf(buf, sizeof(buf), "%.1f%%", c.cache_hit_pct);
        Rgb hit_fg = (c.cache_hit_pct >= 85.0f)
                         ? t.green
                         : ((c.cache_hit_pct >= 60.0f)
                                ? t.yellow
                                : ((c.warpgrid_connected && c.prefix_mutations == 0 && c.cache_hit_pct < 0.5f)
                                       ? t.fg_dim
                                       : t.red));
        draw_kv("Cache Hit:", buf, hit_fg, true);
    }
    draw_kv("Input:",  format_tokens_compact(c.total_input_tokens)  + " tok", t.fg);
    draw_kv("Reread:", format_tokens_compact(c.total_reread_tokens) + " tok",
            c.total_reread_tokens > 0 ? t.orange : t.fg_dim);
    draw_kv("Cached:", format_tokens_compact(c.total_cached_tokens) + " tok", t.green);
    if (c.tokens_saved_cache + c.tokens_saved_compaction > 0) {
        const uint64_t tot_saved = c.tokens_saved_cache + c.tokens_saved_compaction;
        std::string sv = format_tokens_compact(tot_saved) + " tok";
        if (c.usd_saved_total >= 0.0005) {
            char ubuf[24];
            if (c.usd_saved_total < 0.01) std::snprintf(ubuf, sizeof(ubuf), "$%.4f", c.usd_saved_total);
            else if (c.usd_saved_total < 10.0) std::snprintf(ubuf, sizeof(ubuf), "$%.3f", c.usd_saved_total);
            else std::snprintf(ubuf, sizeof(ubuf), "$%.2f", c.usd_saved_total);
            sv += " (";
            sv += ubuf;
            sv += ")";
        }
        draw_kv("Saved:", sv, t.green, true);
    }
    {
        std::snprintf(buf, sizeof(buf), "%s (%.0f%% rr)",
                      format_tokens_compact(c.spend_30m_weighted).c_str(), c.reread_share_pct);
        draw_kv("30m Spend:", buf, t.cyan);
    }
    {
        std::string burn = format_tokens_compact(static_cast<uint64_t>(std::max(0.0f, c.burn_tok_per_min))) + " tok/m";
        draw_kv("Burn:", burn, t.cyan);
    }
    if (y < y_end) {
        int sw = std::max(4, iw - 7);
        std::string sp = render_sparkline(c.burn_sparkline, sw);
        int cx = ix;
        cx += scr.draw_text(cx, y, iw, "Spark: ", t.fg_dim, t.bg_sidebar);
        scr.draw_text(cx, y, iw - (cx - ix), sp, zc, t.bg_sidebar);
        ++y;
    }

    if (spacious && y < y_end) {
        scr.draw_hline(ix, y++, iw, "─", t.border, t.bg_sidebar);
    }

    // 3. Live WarpGrid /status
    if (y < y_end) {
        scr.draw_text(ix, y++, iw,
                      c.warpgrid_connected ? "WarpGrid /status" : "WarpGrid (offline)",
                      c.warpgrid_connected ? t.cyan : t.fg_dim, t.bg_sidebar, true);
    }
    {
        std::snprintf(buf, sizeof(buf), "KV %u/%u", c.kv_blocks_used, c.kv_blocks_total);
        draw_kv("Slot #" + std::to_string(c.active_slot_id), buf, t.fg);
    }
    if (c.kv_blocks_total > 0) {
        const float hcp = (c.hicache_usage_pct > 0.0f) ? c.hicache_usage_pct : c.kv_usage_pct;
        const uint32_t cap_toks = (c.hicache_token_capacity > 0)
                                      ? c.hicache_token_capacity
                                      : (c.kv_blocks_total * 64u);
        const std::string tier = c.hicache_tier.empty() ? "T1-VRAM" : c.hicache_tier;
        std::snprintf(buf, sizeof(buf), "%s %.0f%% (%s)",
                      tier.c_str(), hcp, format_tokens_tight(cap_toks).c_str());
        Rgb hc_fg = (c.hicache_pressure >= 2 || hcp >= 80.0f)
                        ? t.red
                        : ((c.hicache_pressure == 1 || hcp >= 70.0f) ? t.orange : t.green);
        draw_kv("HiCache:", buf, hc_fg, true);
    }
    {
        std::snprintf(buf, sizeof(buf), "%.1f tok/s", c.decode_tok_s);
        draw_kv("Decode:", buf, t.green, true);
    }
    {
        std::snprintf(buf, sizeof(buf), "%.0f tok/s", c.prefill_tok_s);
        draw_kv("Prefill:", buf, t.cyan);
    }
    draw_kv("SSD Cache:", c.ssd_cache_enabled ? "ON (HIT)" : "OFF",
            c.ssd_cache_enabled ? t.green : t.fg_dim, c.ssd_cache_enabled);
    if (!c.dashboard_url.empty()) {
        draw_kv("Dash:", strip_http_scheme_compact(c.dashboard_url), t.cyan);
    }

    if (spacious && y < y_end) {
        scr.draw_hline(ix, y++, iw, "─", t.border, t.bg_sidebar);
    }

    // 4. MachineHealth & Collie
    if (y < y_end) {
        Rgb psi_fg = t.green;
        std::string mstr = format_machine_health(c.machine, psi_fg, t);
        scr.draw_text(ix, y++, iw, mstr, psi_fg, t.bg_sidebar, c.machine.pressure_level >= 2);
    }
    {
        std::string cval = c.collie_phone_active ? "● active"
                           : (c.collie_listening ? "○ listen" : "off");
        Rgb cfg = c.collie_phone_active ? t.green : (c.collie_listening ? t.cyan : t.fg_dim);
        draw_kv("Collie:", cval, cfg, c.collie_phone_active);
    }

    // 5. Compaction & Prefix Cache Guardian
    draw_kv("Artifacts:", std::to_string(c.artifacts_pruned) + " pruned", t.fg);
    draw_kv("Handoffs:",  std::to_string(c.handoff_count),
            c.handoff_count > 0 ? t.purple : t.fg_dim);

    if (y < y_end) {
        if (c.prefix_mutations == 0) {
            draw_kv("Mutations:", "0 (OK)", t.green, true);
        } else {
            std::string alert = "CACHE BREAK @ blk " + std::to_string(std::max(0, c.last_mutation_block));
            scr.fill_rect(ix, y, iw, 1, t.bg_diff_del, t.red);
            scr.draw_text(ix, y, iw, alert, t.red, t.bg_diff_del, true);
            ++y;
        }
    }
}

void render_bottom_cockpit_strip(Screen& scr, const WorkbenchState& st, const Rect& r) {
    if (r.w < 16 || r.h < 1) return;
    const Theme& t = st.theme;
    const CockpitSnapshot& c = st.cockpit;
    const Rgb zc = zone_color(c.zone, t);
    const Rgb vc = verdict_color(c.verdict, t);
    char buf[160];

    int y = r.y;
    int y_end = r.y + r.h;

    // Strip Row 0: COCKPIT | CTX bar | EFF bar | Verdict | Payback | Zone
    if (y < y_end) {
        int cx = r.x;
        int end_x = r.x + r.w;
        cx += scr.draw_text(cx, y, end_x - cx, "COCKPIT ", t.cyan, t.bg_panel, true);
        int bw = std::clamp(r.w / 10, 4, 10);
        std::snprintf(buf, sizeof(buf), " %.0f%% ", c.ctx_pct);
        cx += scr.draw_text(cx, y, end_x - cx, "CTX ", t.fg_bright, t.bg_panel, true);
        cx += scr.draw_text(cx, y, end_x - cx, render_progress_bar(c.ctx_pct, bw), zc, t.bg_panel);
        cx += scr.draw_text(cx, y, end_x - cx, buf, zc, t.bg_panel, true);

        std::snprintf(buf, sizeof(buf), " %.0f%% ", c.effective_ctx_pct);
        cx += scr.draw_text(cx, y, end_x - cx, "EFF ", t.fg_bright, t.bg_panel, true);
        cx += scr.draw_text(cx, y, end_x - cx, render_progress_bar(c.effective_ctx_pct, bw), zc, t.bg_panel);
        cx += scr.draw_text(cx, y, end_x - cx, buf, zc, t.bg_panel, true);

        std::string vstr = format_verdict_badge(c);
        if (c.verdict == CockpitVerdict::Loop) {
            cx += scr.draw_text(cx, y, end_x - cx, " Verdict: " + vstr + " ", t.red, t.bg_diff_del, true);
        } else {
            cx += scr.draw_text(cx, y, end_x - cx, " Verdict: ", t.fg_dim, t.bg_panel);
            cx += scr.draw_text(cx, y, end_x - cx, vstr, vc, t.bg_panel, true);
        }
        if (c.payback_turns > 0.0f && cx + 14 < end_x) {
            std::snprintf(buf, sizeof(buf), " | Payback: %.1ft", c.payback_turns);
            cx += scr.draw_text(cx, y, end_x - cx, buf, t.yellow, t.bg_panel, true);
        }
        if (cx + 10 < end_x) {
            scr.draw_text(cx, y, end_x - cx, std::string(" | ") + zone_name(c.zone), zc, t.bg_panel, true);
        }
        ++y;
    }

    // Strip Row 1: Hit | Reread | 30m | Burn + Sparkline | WG tok/s
    if (y < y_end) {
        int cx = r.x;
        int end_x = r.x + r.w;
        std::snprintf(buf, sizeof(buf), "Hit %.1f%% | Reread %.1f%% | 30m %s | Burn %s/m ",
                      c.cache_hit_pct, c.reread_share_pct,
                      format_tokens_compact(c.spend_30m_weighted).c_str(),
                      format_tokens_compact(static_cast<uint64_t>(std::max(0.0f, c.burn_tok_per_min))).c_str());
        cx += scr.draw_text(cx, y, end_x - cx, buf, t.fg, t.bg_panel);
        cx += scr.draw_text(cx, y, end_x - cx, render_sparkline(c.burn_sparkline, 8), zc, t.bg_panel);
        if (cx + 12 < end_x) {
            std::snprintf(buf, sizeof(buf), " | WG %.1ft/s", c.decode_tok_s);
            cx += scr.draw_text(cx, y, end_x - cx, c.warpgrid_connected ? buf : " | WG off",
                                c.warpgrid_connected ? t.green : t.fg_dim, t.bg_panel, true);
        }
        if (!c.dashboard_url.empty() && cx + 12 < end_x) {
            std::string dstr = " | Dash: " + strip_http_scheme_compact(c.dashboard_url);
            scr.draw_text(cx, y, end_x - cx, dstr, t.cyan, t.bg_panel);
        }
        ++y;
    }

    // Strip Row 2: MachineHealth | Handoffs | Collie | Mutations / CACHE BREAK
    if (y < y_end) {
        int cx = r.x;
        int end_x = r.x + r.w;
        Rgb psi_fg = t.green;
        std::string mstr = format_machine_health(c.machine, psi_fg, t);
        cx += scr.draw_text(cx, y, end_x - cx, mstr, psi_fg, t.bg_panel, c.machine.pressure_level >= 2);
        std::string hstr = " | Handoffs: " + std::to_string(c.handoff_count);
        cx += scr.draw_text(cx, y, end_x - cx, hstr, c.handoff_count > 0 ? t.purple : t.fg_dim, t.bg_panel);
        std::string ctag = c.collie_phone_active ? " | Collie ●"
                           : (c.collie_listening ? " | Collie ○" : " | Collie -");
        Rgb cfg = c.collie_phone_active ? t.green : (c.collie_listening ? t.cyan : t.fg_dim);
        cx += scr.draw_text(cx, y, end_x - cx, ctag, cfg, t.bg_panel, c.collie_phone_active);
        if (cx + 10 < end_x) {
            if (c.prefix_mutations > 0) {
                std::string alert = " | CACHE BREAK @ blk " + std::to_string(std::max(0, c.last_mutation_block));
                scr.draw_text(cx, y, end_x - cx, alert, t.red, t.bg_diff_del, true);
            } else {
                scr.draw_text(cx, y, end_x - cx, " | Mut:0 (OK)", t.green, t.bg_panel, true);
            }
        }
    }
}

void render_agentcenter_mini(Screen& scr, const WorkbenchState& st, const WorkbenchLayout& L) {
    const Rect& r = L.right_agentcenter;
    if (r.w < 12 || r.h < 6) return;
    const Theme& t = st.theme;
    const CockpitSnapshot& c = st.cockpit;
    bool focused = (st.focused_pane == 2);
    Rgb bfg = focused ? t.border_focus : t.cyan;

    scr.draw_box(r.x, r.y, r.w, r.h, "AGENTCENTER MINI", bfg, t.fg_bright, t.bg_sidebar, true);
    if (!L.agentcenter_close_btn.empty()) {
        scr.draw_text(L.agentcenter_close_btn.x, L.agentcenter_close_btn.y, L.agentcenter_close_btn.w,
                      "[▸]", t.yellow, t.bg_sidebar, true);
    }

    int ix = r.x + 1;
    int iw = r.w - 2;
    int y  = r.y + 1;
    int footer_rows = (!L.ac_handoff_rect.empty() ? 2 : (!L.ac_close_footer_rect.empty() ? 1 : 0));
    int y_end = r.y + r.h - 1 - footer_rows;
    if (iw <= 0 || y >= y_end) return;

    char buf[128];

    // 1. Machine Health: RAM (used/total GB), Load (1m), PSI (OK/WARN/STALL)
    if (y < y_end) {
        scr.draw_text(ix, y++, iw, "SAUDE DA MAQUINA", t.cyan, t.bg_sidebar, true);
    }
    if (y < y_end) {
        if (c.machine.available && c.machine.mem_total_bytes > 0) {
            constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
            uint64_t used_b = (c.machine.mem_total_bytes > c.machine.mem_avail_bytes)
                                  ? (c.machine.mem_total_bytes - c.machine.mem_avail_bytes)
                                  : 0;
            double used_g  = static_cast<double>(used_b) / kGiB;
            double total_g = static_cast<double>(c.machine.mem_total_bytes) / kGiB;
            std::snprintf(buf, sizeof(buf), "RAM %.1f/%.0fGB | Load %.2f",
                          used_g, total_g, c.machine.load_1m);
            Rgb mfg = c.machine.mem_used_pct >= 90.0f ? t.red : (c.machine.mem_used_pct >= 75.0f ? t.yellow : t.green);
            scr.draw_text(ix, y++, iw, buf, mfg, t.bg_sidebar);
        } else {
            scr.draw_text(ix, y++, iw, "RAM --/--GB | Load --", t.fg_dim, t.bg_sidebar);
        }
    }
    if (y < y_end) {
        const char* p_lbl = "OK";
        Rgb pfg = t.green;
        if (c.machine.pressure_level >= 2) { p_lbl = "STALL"; pfg = t.red; }
        else if (c.machine.pressure_level == 1) { p_lbl = "WARN"; pfg = t.yellow; }
        std::snprintf(buf, sizeof(buf), "PSI mem %.1f%% io %.1f%% [%s]",
                      c.machine.psi_mem_some10, c.machine.psi_io_some10, p_lbl);
        scr.draw_text(ix, y++, iw, buf, pfg, t.bg_sidebar, c.machine.pressure_level >= 2);
    }

    if (y < y_end) scr.draw_hline(ix, y++, iw, "─", t.border, t.bg_sidebar);

    // 2. Active Pane Economics
    if (y < y_end) {
        scr.draw_text(ix, y++, iw, "ECONOMIA DA PANE", t.cyan, t.bg_sidebar, true);
    }
    if (y < y_end) {
        std::string vstr = format_verdict_badge(c);
        Rgb vc = verdict_color(c.verdict, t);
        int cx = ix;
        cx += scr.draw_text(cx, y, iw, "Verdict: ", t.fg_dim, t.bg_sidebar);
        cx += scr.draw_text(cx, y, iw - (cx - ix), vstr, vc, t.bg_sidebar, true);
        if (c.payback_turns > 0.0f && cx + 9 < ix + iw) {
            std::snprintf(buf, sizeof(buf), " (%.1ft)", c.payback_turns);
            scr.draw_text(cx, y, iw - (cx - ix), buf, t.yellow, t.bg_sidebar);
        }
        ++y;
    }
    if (y < y_end) {
        std::snprintf(buf, sizeof(buf), "30m %s | Reread %.1f%%",
                      format_tokens_compact(c.spend_30m_weighted).c_str(), c.reread_share_pct);
        scr.draw_text(ix, y++, iw, buf, t.fg, t.bg_sidebar);
    }
    if (y < y_end) {
        std::snprintf(buf, sizeof(buf), "Cache Hit %.1f%% | EFF %.0f%%",
                      c.cache_hit_pct, c.effective_ctx_pct);
        Rgb hfg = c.cache_hit_pct >= 85.0f ? t.green : (c.cache_hit_pct >= 60.0f ? t.yellow : t.red);
        scr.draw_text(ix, y++, iw, buf, hfg, t.bg_sidebar, true);
    }
    if (y < y_end && !c.dashboard_url.empty()) {
        std::string dline = "Dash: " + strip_http_scheme_compact(c.dashboard_url);
        scr.draw_text(ix, y++, iw, dline, t.cyan, t.bg_sidebar);
    }

    if (y < y_end) scr.draw_hline(ix, y++, iw, "─", t.border, t.bg_sidebar);

    // 3. Top Insights (up to 4 findings or "Tudo saudavel")
    if (y < y_end) {
        scr.draw_text(ix, y++, iw, "INSIGHTS (TOP 4)", t.cyan, t.bg_sidebar, true);
    }
    if (st.insights.empty()) {
        if (y < y_end) {
            scr.draw_text(ix, y++, iw, "✓ Tudo saudavel", t.green, t.bg_sidebar, true);
        }
    } else {
        int shown = 0;
        for (const auto& f : st.insights) {
            if (shown >= 4 || y >= y_end) break;
            const char* icon = "· ";
            Rgb ifg = t.cyan;
            if (f.severity == "high")        { icon = "! "; ifg = t.red; }
            else if (f.severity == "medium") { icon = "▲ "; ifg = t.yellow; }
            int cx = ix;
            cx += scr.draw_text(cx, y, iw, icon, ifg, t.bg_sidebar, true);
            scr.draw_text(cx, y, iw - (cx - ix), f.text, t.fg_bright, t.bg_sidebar);
            ++y;
            ++shown;
        }
    }

    if (y < y_end) scr.draw_hline(ix, y++, iw, "─", t.border, t.bg_sidebar);

    // 4. Per-Space/Pane 30m Burn Ranking (Top 4)
    if (y < y_end) {
        scr.draw_text(ix, y++, iw, "RANKING BURN 30m", t.cyan, t.bg_sidebar, true);
    }
    struct BurnItem {
        std::string label;
        uint64_t    spend = 0;
    };
    std::vector<BurnItem> ranking;
    for (const auto& sp : st.spaces) {
        for (const auto& p : sp.panes) {
            ranking.push_back({sp.name + "/" + p.name, p.spend_30m});
        }
    }
    std::stable_sort(ranking.begin(), ranking.end(), [](const BurnItem& a, const BurnItem& b) {
        return a.spend > b.spend;
    });
    for (size_t ri = 0; ri < ranking.size() && ri < 4 && y < y_end; ++ri) {
        std::string s_tok = format_tokens_compact(ranking[ri].spend);
        int tw = utf8_display_width(s_tok);
        std::string lbl = std::to_string(ri + 1) + ". " + ranking[ri].label;
        scr.draw_text(ix, y, std::max(0, iw - tw - 1), lbl, t.fg, t.bg_sidebar);
        if (tw < iw) {
            scr.draw_text(ix + iw - tw, y, tw, s_tok, ri == 0 ? t.yellow : t.cyan, t.bg_sidebar, ri == 0);
        }
        ++y;
    }

    // 5. Clickable Quick Action Hints at bottom
    if (!L.ac_handoff_rect.empty()) {
        scr.fill_rect(L.ac_handoff_rect.x, L.ac_handoff_rect.y, iw, 1, t.bg_input, t.fg);
        scr.draw_text(L.ac_handoff_rect.x, L.ac_handoff_rect.y, L.ac_handoff_rect.w,
                      "[h] Handoff", t.yellow, t.bg_input, true);
        scr.draw_text(L.ac_refresh_rect.x, L.ac_refresh_rect.y, L.ac_refresh_rect.w,
                      "[r] Refresh", t.cyan, t.bg_input, true);
    }
    if (!L.ac_close_footer_rect.empty()) {
        scr.fill_rect(L.ac_close_footer_rect.x, L.ac_close_footer_rect.y,
                      L.ac_close_footer_rect.w, 1, t.bg_panel, t.fg_bright);
        scr.draw_text(L.ac_close_footer_rect.x, L.ac_close_footer_rect.y, L.ac_close_footer_rect.w,
                      "[▸] Fechar (0% CPU)", t.green, t.bg_panel, true);
    }
}

} // namespace wh::tui
