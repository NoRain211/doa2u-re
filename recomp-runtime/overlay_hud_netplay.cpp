/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_hud_draw.h"

#include <algorithm>
#include <cfloat>
#include <cstdio>

namespace {

/* Clear traffic-light latency ramp: green <= 60ms, amber <= 120ms, red > 120ms. */
ImU32 pingColor(const RecompOverlayNetplayStats &ns)
{
    if (!ns.ping_known || ns.loopback) return IM_COL32(170, 182, 196, 225);
    if (ns.stalled || ns.ping_ms > 120u) return IM_COL32(255, 92, 92, 255);
    if (ns.ping_ms > 60u || ns.jitter_ms > 15u) return IM_COL32(255, 198, 72, 255);
    return IM_COL32(68, 224, 128, 255);
}

ImU32 rollbackColor(uint32_t frames)
{
    if (frames == 0u) return IM_COL32(226, 234, 242, 240);
    if (frames <= 2u) return IM_COL32(82, 220, 148, 255);
    if (frames <= 4u) return IM_COL32(255, 198, 72, 255);
    return IM_COL32(255, 92, 92, 255);
}

unsigned signalBars(const RecompOverlayNetplayStats &ns)
{
    if (ns.loopback) return 4u;
    if (ns.stalled) return 1u;
    if (!ns.ping_known) return 0u;
    if (ns.ping_ms <= 60u && ns.jitter_ms <= 10u) return 4u;
    if (ns.ping_ms <= 100u && ns.jitter_ms <= 20u) return 3u;
    if (ns.ping_ms <= 140u) return 2u;
    return 1u;
}

}  // namespace

void recomp_overlay_hud_draw_netplay(ImDrawList *dl, const RecompOverlayImgui &state,
    const RecompOverlayNetplayStats &ns, const RecompOverlayHudLayout &layout)
{
    if (!ns.visible || !layout.netplay.valid) return;

    const float x0 = layout.netplay.x0;
    const float y0 = layout.netplay.y0;
    const float x1 = layout.netplay.x1;
    const float y1 = layout.netplay.y1;
    const float card_w = layout.netplay.width();
    const float card_h = layout.netplay.height();
    const float s = card_w / 276.0f;

    ImFont *f_body = state.font_body;
    ImFont *f_small = state.font_small;
    const float body_sz = std::max(8.5f, 15.5f * s);
    const float small_sz = std::max(7.0f, 11.5f * s);

    const float hdr_h = card_h * 0.23f;
    const float metrics_h = card_h * 0.43f;
    const float pad_x = 10.0f * s;
    const float pad_b = 7.0f * s;

    /* Translucent charcoal glass card matching DOA6 Frame Data aesthetic. */
    const float rounding = 3.0f * s;
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(17, 21, 28, 214), rounding);
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y0 + hdr_h), IM_COL32(11, 14, 19, 232),
        rounding, ImDrawFlags_RoundCornersTop);
    const ImU32 border_col = ns.fallback == 1u ? IM_COL32(255, 88, 76, 185)
        : (ns.fallback != 0u || ns.stalled) ? IM_COL32(255, 196, 72, 170)
        : IM_COL32(220, 232, 246, 62);
    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), border_col, rounding, 0, std::max(1.0f, 1.1f * s));
    recomp_overlay_hud_draw_faded_hline(dl, x0 + 2.0f * s, x1 - 2.0f * s, y0 + hdr_h, std::max(1.0f, 1.0f * s),
        IM_COL32(220, 232, 246, 85), IM_COL32(220, 232, 246, 12), 0.14f);

    /* Header: LED dot + NETPLAY | Route pill + Stall/Fallback badge + 4-bar signal. */
    const float hdr_mid_y = y0 + hdr_h * 0.5f;
    const ImU32 led_col = ns.loopback ? IM_COL32(118, 178, 255, 255)
        : ns.fallback == 1u ? IM_COL32(255, 88, 76, 255)
        : ns.fallback != 0u ? IM_COL32(255, 196, 72, 255)
        : ns.stalled ? IM_COL32(255, 88, 76, 255)
        : IM_COL32(62, 224, 124, 255);
    dl->AddCircleFilled(ImVec2(x0 + pad_x + 3.2f * s, hdr_mid_y), 3.2f * s, led_col);
    recomp_overlay_hud_draw_italic_text(dl, f_small, small_sz * 1.02f,
        ImVec2(x0 + pad_x + 10.5f * s, hdr_mid_y - small_sz * 0.52f),
        IM_COL32(242, 246, 252, 250), "NETPLAY", s, 0.18f);

    const unsigned bars = signalBars(ns);
    const float bar_w = 2.8f * s;
    const float bar_gap = 1.8f * s;
    const float bars_total_w = 4.0f * bar_w + 3.0f * bar_gap;
    const float bars_x0 = x1 - pad_x - bars_total_w;
    const float bars_bottom = hdr_mid_y + 5.2f * s;
    const ImU32 bar_lit_col = bars >= 4u ? IM_COL32(68, 224, 128, 255)
        : bars == 3u ? IM_COL32(158, 224, 92, 255)
        : bars == 2u ? IM_COL32(255, 198, 72, 255)
        : IM_COL32(255, 92, 92, 255);
    for (unsigned b = 0u; b < 4u; ++b) {
        const float bh = (3.2f + static_cast<float>(b) * 2.4f) * s;
        const float bx = bars_x0 + static_cast<float>(b) * (bar_w + bar_gap);
        dl->AddRectFilled(ImVec2(bx, bars_bottom - bh), ImVec2(bx + bar_w, bars_bottom),
            b < bars ? bar_lit_col : IM_COL32(90, 102, 118, 105), 0.7f * s);
    }

    float right_cursor = bars_x0 - 6.5f * s;
    const float pill_sz = small_sz * 0.84f;
    static const struct { const char *text; ImU32 bg, bd, fg; } kRoutes[3] = {
        {"P2P", IM_COL32(36, 175, 118, 66), IM_COL32(72, 224, 148, 155), IM_COL32(138, 242, 182, 255)},
        {"RELAY", IM_COL32(215, 148, 36, 72), IM_COL32(255, 196, 72, 170), IM_COL32(255, 216, 128, 255)},
        {"TEST", IM_COL32(60, 110, 185, 72), IM_COL32(120, 180, 255, 160), IM_COL32(172, 212, 255, 255)},
    };
    const auto &route = kRoutes[ns.loopback ? 2 : ns.relay ? 1 : 0];
    const ImVec2 route_tsz = f_small->CalcTextSizeA(pill_sz, FLT_MAX, 0.0f, route.text);
    right_cursor -= route_tsz.x + 10.0f * s;
    recomp_overlay_hud_draw_pill(dl, f_small, pill_sz,
        ImVec2(right_cursor, hdr_mid_y - (pill_sz + 3.2f * s) * 0.5f),
        route.text, s, route.bg, route.bd, route.fg);

    if (ns.fallback == 1u) {
        const ImVec2 st_tsz = f_small->CalcTextSizeA(pill_sz, FLT_MAX, 0.0f, "DESYNC");
        right_cursor -= st_tsz.x + 10.0f * s + 4.5f * s;
        recomp_overlay_hud_draw_pill(dl, f_small, pill_sz,
            ImVec2(right_cursor, hdr_mid_y - (pill_sz + 3.2f * s) * 0.5f),
            "DESYNC", s, IM_COL32(220, 52, 52, 115), IM_COL32(255, 108, 92, 215),
            IM_COL32(255, 214, 206, 255));
    } else if (ns.fallback != 0u) {
        const ImVec2 st_tsz = f_small->CalcTextSizeA(pill_sz, FLT_MAX, 0.0f, "FALLBACK");
        right_cursor -= st_tsz.x + 10.0f * s + 4.5f * s;
        recomp_overlay_hud_draw_pill(dl, f_small, pill_sz,
            ImVec2(right_cursor, hdr_mid_y - (pill_sz + 3.2f * s) * 0.5f),
            "FALLBACK", s, IM_COL32(215, 148, 36, 92), IM_COL32(255, 196, 72, 200),
            IM_COL32(255, 224, 148, 255));
    } else if (ns.stalled) {
        const ImVec2 st_tsz = f_small->CalcTextSizeA(pill_sz, FLT_MAX, 0.0f, "STALL");
        right_cursor -= st_tsz.x + 10.0f * s + 4.5f * s;
        recomp_overlay_hud_draw_pill(dl, f_small, pill_sz,
            ImVec2(right_cursor, hdr_mid_y - (pill_sz + 3.2f * s) * 0.5f),
            "STALL", s, IM_COL32(220, 52, 52, 115), IM_COL32(255, 108, 92, 215),
            IM_COL32(255, 214, 206, 255));
    }

    /* 3-column metrics strip. */
    const float met_y0 = y0 + hdr_h;
    const float col_w = card_w / 3.0f;
    for (int c = 1; c < 3; ++c) {
        recomp_overlay_hud_draw_faded_vline(dl, x0 + col_w * static_cast<float>(c),
            met_y0 + 4.0f * s, met_y0 + metrics_h - 4.0f * s,
            std::max(1.0f, 1.0f * s), IM_COL32(215, 225, 238, 68), IM_COL32(215, 225, 238, 8));
    }

    auto drawStatCell = [&](int idx, const char *label, const char *main_val, ImU32 main_col,
        const char *sub_val, ImU32 sub_col) {
        const float cx = x0 + col_w * (static_cast<float>(idx) + 0.5f);
        const float cell_max = col_w - 6.0f * s;
        const float lbl_sz = small_sz * 0.78f;
        const ImVec2 lsz = f_small->CalcTextSizeA(lbl_sz, FLT_MAX, 0.0f, label);
        ImVec2 vsz{}, ssz{};
        const float fit_val = recomp_overlay_hud_fit_font_size(f_body, body_sz * 0.98f, 0.75f, cell_max, main_val, &vsz);
        const float fit_sub = recomp_overlay_hud_fit_font_size(f_small, small_sz * 0.78f, 0.75f, cell_max, sub_val, &ssz);
        const float y_lbl = met_y0 + 4.0f * s;
        const float y_val = y_lbl + lsz.y + 1.5f * s;
        const float y_sub = y_val + vsz.y + 1.0f * s;
        recomp_overlay_hud_draw_shadow_text(dl, f_small, lbl_sz, ImVec2(cx - lsz.x * 0.5f, y_lbl),
            IM_COL32(158, 170, 186, 220), label, s);
        recomp_overlay_hud_draw_shadow_text(dl, f_body, fit_val, ImVec2(cx - vsz.x * 0.5f, y_val), main_col, main_val, s);
        recomp_overlay_hud_draw_shadow_text(dl, f_small, fit_sub, ImVec2(cx - ssz.x * 0.5f, y_sub), sub_col, sub_val, s);
    };

    char ping_main[24], ping_sub[24];
    if (ns.ping_known && !ns.loopback) {
        std::snprintf(ping_main, sizeof ping_main, "%u ms", ns.ping_ms);
        if (ns.jitter_ms > 0u) std::snprintf(ping_sub, sizeof ping_sub, "+/-%u ms", ns.jitter_ms);
        else std::snprintf(ping_sub, sizeof ping_sub, "STEADY");
    } else {
        std::snprintf(ping_main, sizeof ping_main, "--");
        std::snprintf(ping_sub, sizeof ping_sub, ns.loopback ? "LOCAL" : "MEASURING");
    }
    drawStatCell(0, "PING", ping_main, pingColor(ns), ping_sub, IM_COL32(174, 186, 200, 210));

    char delay_main[24], delay_sub[24];
    if (ns.window != 0u) {
        std::snprintf(delay_main, sizeof delay_main, "%uF", ns.delay);
        std::snprintf(delay_sub, sizeof delay_sub, "WIN %uF", ns.window);
    } else {
        std::snprintf(delay_main, sizeof delay_main, "LOCKSTEP");
        std::snprintf(delay_sub, sizeof delay_sub, "WIN 0F");
    }
    drawStatCell(1, "DELAY", delay_main, IM_COL32(242, 246, 252, 255),
        delay_sub, IM_COL32(174, 186, 200, 210));

    char rb_main[24], rb_sub[24];
    std::snprintf(rb_main, sizeof rb_main, "%uF", ns.rollback_last);
    std::snprintf(rb_sub, sizeof rb_sub, "1S MAX %uF", ns.rollback_max_1s);
    const uint32_t worst_rb = std::max(ns.rollback_last, ns.rollback_max_1s);
    drawStatCell(2, "ROLLBACK", rb_main, rollbackColor(ns.rollback_last),
        rb_sub, worst_rb >= 3u ? rollbackColor(worst_rb) : IM_COL32(174, 186, 200, 210));

    /* Rolling 6-second telemetry graph (ping line + rollback ticks + stall bands). */
    const float gx0 = x0 + pad_x;
    const float gx1 = x1 - pad_x;
    const float gy0 = met_y0 + metrics_h + 1.0f * s;
    const float gy1 = y1 - pad_b;
    dl->AddRectFilled(ImVec2(gx0, gy0), ImVec2(gx1, gy1), IM_COL32(8, 11, 16, 178), 2.0f * s);
    dl->AddRect(ImVec2(gx0, gy0), ImVec2(gx1, gy1), IM_COL32(255, 255, 255, 24), 2.0f * s);

    if (ns.loopback) {
        const char *msg = "LOOPBACK TEST (LOCAL)";
        const float msg_sz = small_sz * 0.76f;
        const ImVec2 msz = f_small->CalcTextSizeA(msg_sz, FLT_MAX, 0.0f, msg);
        dl->AddText(f_small, msg_sz,
            ImVec2((gx0 + gx1 - msz.x) * 0.5f, (gy0 + gy1 - msz.y) * 0.5f),
            IM_COL32(142, 168, 204, 195), msg);
        return;
    }

    uint32_t peak_ping = 100u;
    for (unsigned i = 0u; i < ns.history_count; ++i) {
        if (ns.history[i].ping_known != 0u && ns.history[i].ping_ms > peak_ping) peak_ping = ns.history[i].ping_ms;
    }
    const float inner_x0 = gx0 + 2.0f * s;
    const float inner_w = std::max(4.0f, (gx1 - 2.0f * s) - inner_x0);
    const float inner_y0 = gy0 + 2.0f * s;
    const float inner_y1 = gy1 - 2.0f * s;
    const float inner_h = std::max(4.0f, inner_y1 - inner_y0);
    const float slot_w = inner_w / static_cast<float>(RECOMP_OVERLAY_NETPLAY_HISTORY);
    const unsigned offset = RECOMP_OVERLAY_NETPLAY_HISTORY - ns.history_count;

    for (unsigned i = 0u; i < ns.history_count; ++i) {
        const RecompOverlayNetplayPoint &pt = ns.history[i];
        const float bx0 = inner_x0 + static_cast<float>(offset + i) * slot_w;
        const float bx1 = bx0 + std::max(1.2f, slot_w - 0.6f);
        if (pt.stalled != 0u) {
            dl->AddRectFilled(ImVec2(bx0, inner_y0), ImVec2(bx1, inner_y1), IM_COL32(255, 68, 68, 128));
        }
        if (pt.rollback > 0u) {
            const float tick_frac = std::clamp(static_cast<float>(pt.rollback) / 6.0f, 0.22f, 0.85f);
            const ImU32 tick_col = pt.rollback >= 4u ? IM_COL32(255, 96, 82, 235)
                : IM_COL32(255, 198, 72, 225);
            dl->AddRectFilled(ImVec2(bx0, inner_y1 - inner_h * tick_frac), ImVec2(bx1, inner_y1), tick_col);
        }
    }

    if (ns.ping_known && ns.history_count >= 2u) {
        ImVec2 prev{};
        bool have_prev = false;
        for (unsigned i = 0u; i < ns.history_count; ++i) {
            /* Buckets from before ping was measured are gaps, not 0 ms. */
            if (ns.history[i].ping_known == 0u) {
                have_prev = false;
                continue;
            }
            const float px = inner_x0 + (static_cast<float>(offset + i) + 0.5f) * slot_w;
            const float frac = std::clamp(static_cast<float>(ns.history[i].ping_ms) / static_cast<float>(peak_ping),
                0.06f, 0.96f);
            const ImVec2 cur(px, inner_y1 - inner_h * frac);
            if (have_prev) {
                dl->AddLine(prev, cur, IM_COL32(92, 228, 178, 225), std::max(1.2f, 1.4f * s));
            }
            prev = cur;
            have_prev = true;
        }
    }

    const float cap_sz = small_sz * 0.66f;
    dl->AddText(f_small, cap_sz, ImVec2(gx0 + 3.5f * s, gy0 + 1.0f * s),
        IM_COL32(160, 174, 192, 165), "6S");
    char peak_buf[16];
    std::snprintf(peak_buf, sizeof peak_buf, "%ums", peak_ping);
    const ImVec2 psz = f_small->CalcTextSizeA(cap_sz, FLT_MAX, 0.0f, peak_buf);
    dl->AddText(f_small, cap_sz, ImVec2(gx1 - 3.5f * s - psz.x, gy0 + 1.0f * s),
        IM_COL32(160, 174, 192, 155), peak_buf);
}
