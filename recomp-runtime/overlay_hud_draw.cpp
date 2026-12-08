/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_hud_draw.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

float safeClamp(float v, float lo, float hi)
{
    return lo > hi ? hi : std::clamp(v, lo, hi);
}

void addSkewedText(ImDrawList *dl, ImFont *font, float font_size, ImVec2 pos,
    ImU32 col, const char *text, float baseline_y, float skew)
{
    const int start = dl->VtxBuffer.Size;
    dl->AddText(font, font_size, pos, col, text);
    for (int i = start; i < dl->VtxBuffer.Size; ++i)
        dl->VtxBuffer[i].pos.x += (baseline_y - dl->VtxBuffer[i].pos.y) * skew;
}

}  // namespace

RecompOverlayHudLayout recomp_overlay_hud_compute_layout(
    float window_width, float window_height, float display_aspect,
    bool frame_visible, bool frame_online, bool meter_visible, bool netplay_visible)
{
    RecompOverlayHudLayout out{};
    if (!(window_width > 0.0f) || !(window_height > 0.0f)) return out;

    const float win_aspect = window_width / window_height;
    const float pic_aspect = (display_aspect > 0.1f && display_aspect < 10.0f) ? display_aspect : win_aspect;

    /* Fit active game picture inside the window (mirrors presenter letterboxing/pillarboxing). */
    float pic_w = window_width, pic_h = window_height;
    float pic_x0 = 0.0f, pic_y0 = 0.0f;
    if (win_aspect > pic_aspect + 0.001f) {
        pic_w = std::clamp(window_height * pic_aspect, 1.0f, window_width);
        pic_x0 = std::floor((window_width - pic_w) * 0.5f);
    } else if (win_aspect < pic_aspect - 0.001f) {
        pic_h = std::clamp(window_width / pic_aspect, 1.0f, window_height);
        pic_y0 = std::floor((window_height - pic_h) * 0.5f);
    }
    out.picture = {true, pic_x0, pic_y0, pic_x0 + pic_w, pic_y0 + pic_h};

    /* HUD frame: keep 16:9 centered on ultrawide, else fill the active game picture. */
    const float max_hud_w = pic_h * (16.0f / 9.0f);
    const float hud_w = pic_w > max_hud_w + 1.0f ? max_hud_w : pic_w;
    const float hud_x0 = std::floor(pic_x0 + (pic_w - hud_w) * 0.5f);
    out.hud = {true, hud_x0, pic_y0, hud_x0 + hud_w, pic_y0 + pic_h};

    const float s = pic_h / 720.0f;
    out.scale = s;

    /* DOA6 Skill Info bar (~78% of HUD width, compact ~62..70/480 height, square corners):
       - Offline Sparring/Training: bottom at 422/480 so Sparring's bottom input
         display (426..468/480) stays uncovered and lifted Hold Feedback (286..320/480)
         stays cleanly above it.
       - Online Live rollback: bottom at 468/480 (no Sparring input display). */
    const float skill_w = safeClamp(hud_w * 0.78f, std::min(260.0f * s, hud_w - 8.0f),
        std::max(1.0f, hud_w - 12.0f * s));
    out.font_scale = std::min(s, skill_w / 920.0f);

    if (frame_visible) {
        const float skill_x0 = std::floor(hud_x0 + (hud_w - skill_w) * 0.5f);
        const float skill_h = std::min(pic_h * (70.0f / 480.0f),
            std::max(pic_h * (62.0f / 480.0f), 108.0f * out.font_scale));
        const float bottom_frac = frame_online ? (468.0f / 480.0f) : (422.0f / 480.0f);
        const float skill_y1 = std::min(pic_y0 + pic_h - 4.0f * s, pic_y0 + pic_h * bottom_frac);
        const float skill_y0 = std::max(pic_y0 + 4.0f * s, skill_y1 - skill_h);
        out.skill = {true, skill_x0, skill_y0, skill_x0 + skill_w, skill_y1};

        if (!frame_online && meter_visible) {
            /* Compact top-docked offline Frame Meter right below Sparring's info bar (~74/480). */
            const float meter_y0 = pic_y0 + pic_h * (76.0f / 480.0f);
            const float meter_h = std::min(pic_h * (26.0f / 480.0f),
                std::max(14.0f, skill_y0 - meter_y0 - 8.0f * s));
            if (meter_y0 + meter_h <= skill_y0 - 4.0f * s) {
                out.meter = {true, skill_x0, meter_y0, skill_x0 + skill_w, meter_y0 + meter_h};
            }
        }
    }

    if (netplay_visible) {
        const float margin = 12.0f * s;
        const float max_card_w = std::max(1.0f, pic_w - margin * 2.0f);
        const float card_w = safeClamp(220.0f * s, std::min(152.0f, max_card_w),
            std::min(max_card_w, pic_w * 0.36f));
        const float card_h = safeClamp(card_w * 0.37f, 54.0f, std::max(1.0f, pic_h - margin * 2.0f));

        float nx1 = out.picture.x1 - margin;
        float nx0 = nx1 - card_w;
        float ny1 = out.picture.y1 - margin;
        float ny0 = ny1 - card_h;

        if (out.skill.valid && nx0 < out.skill.x1 + 8.0f * s) {
            /* Not enough side margin (4:3, 16:10, 16:9): dock cleanly above Skill Info's right edge. */
            nx1 = out.skill.x1;
            nx0 = std::max(out.picture.x0 + margin, nx1 - card_w);
            ny1 = out.skill.y0 - 8.0f * s;
            ny0 = ny1 - card_h;
            if (ny0 < out.picture.y0 + margin) {
                ny0 = out.picture.y0 + margin;
                ny1 = ny0 + card_h;
            }
        }
        out.netplay = {true, std::floor(nx0), std::floor(ny0), std::floor(nx1), std::floor(ny1)};
    }

    return out;
}

float recomp_overlay_hud_fit_font_size(ImFont *font, float base_size, float min_ratio,
    float max_width, const char *text, ImVec2 *out_size)
{
    ImVec2 sz = font->CalcTextSizeA(base_size, FLT_MAX, 0.0f, text);
    float fit = base_size;
    if (sz.x > max_width && max_width > 0.0f) {
        fit = std::max(base_size * min_ratio, base_size * (max_width / sz.x));
        sz = font->CalcTextSizeA(fit, FLT_MAX, 0.0f, text);
    }
    if (out_size != nullptr) *out_size = sz;
    return fit;
}

void recomp_overlay_hud_draw_shadow_text(ImDrawList *dl, ImFont *font, float font_size,
    ImVec2 pos, ImU32 col, const char *text, float scale)
{
    const float off = std::max(1.0f, 1.2f * scale);
    const ImU32 shadow = IM_COL32(0, 0, 0, (col >> 24) * 190 / 255);
    dl->AddText(font, font_size, ImVec2(pos.x + off, pos.y + off), shadow, text);
    dl->AddText(font, font_size, pos, col, text);
}

void recomp_overlay_hud_draw_fitted_text(ImDrawList *dl, ImFont *font, float font_size,
    float row_mid_y, float x, float max_width, ImU32 col, const char *text, float scale)
{
    if (text == nullptr || *text == '\0' || max_width <= 4.0f) return;
    ImVec2 sz{};
    const float fit = recomp_overlay_hud_fit_font_size(font, font_size, 0.78f, max_width, text, &sz);
    if (sz.x <= max_width + 0.5f) {
        recomp_overlay_hud_draw_shadow_text(dl, font, fit,
            ImVec2(x, row_mid_y - sz.y * 0.5f), col, text, scale);
        return;
    }
    const float min_size = font_size * 0.78f;
    char buf[96];
    const size_t len = std::strlen(text);
    size_t keep = std::min(len, sizeof(buf) - 4u);
    while (keep > 0u) {
        std::memcpy(buf, text, keep);
        std::memcpy(buf + keep, "...", 4u);
        sz = font->CalcTextSizeA(min_size, FLT_MAX, 0.0f, buf);
        if (sz.x <= max_width) break;
        --keep;
    }
    if (keep == 0u) {
        std::snprintf(buf, sizeof buf, "...");
        sz = font->CalcTextSizeA(min_size, FLT_MAX, 0.0f, buf);
    }
    recomp_overlay_hud_draw_shadow_text(dl, font, min_size,
        ImVec2(x, row_mid_y - sz.y * 0.5f), col, buf, scale);
}

void recomp_overlay_hud_draw_italic_text(ImDrawList *dl, ImFont *font, float font_size,
    ImVec2 pos, ImU32 col, const char *text, float scale, float skew)
{
    const float baseline_y = pos.y + font_size * 0.80f;
    const float off = std::max(1.0f, 1.4f * scale);
    addSkewedText(dl, font, font_size, ImVec2(pos.x + off, pos.y + off),
        IM_COL32(0, 0, 0, 210), text, baseline_y, skew);
    addSkewedText(dl, font, font_size, pos, col, text, baseline_y, skew);
}

void recomp_overlay_hud_draw_faded_hline(ImDrawList *dl, float x0, float x1, float y,
    float thickness, ImU32 mid_col, ImU32 edge_col, float fade_frac)
{
    const float w = x1 - x0;
    if (w <= 0.0f) return;
    const float fw = w * std::clamp(fade_frac, 0.0f, 0.45f);
    const float y1 = y + thickness;
    if (fw > 0.5f) {
        dl->AddRectFilledMultiColor(ImVec2(x0, y), ImVec2(x0 + fw, y1), edge_col, mid_col, mid_col, edge_col);
        dl->AddRectFilled(ImVec2(x0 + fw, y), ImVec2(x1 - fw, y1), mid_col);
        dl->AddRectFilledMultiColor(ImVec2(x1 - fw, y), ImVec2(x1, y1), mid_col, edge_col, edge_col, mid_col);
    } else {
        dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y1), mid_col);
    }
}

void recomp_overlay_hud_draw_faded_vline(ImDrawList *dl, float x, float y0, float y1,
    float thickness, ImU32 mid_col, ImU32 edge_col)
{
    const float h = y1 - y0;
    if (h <= 0.0f) return;
    const float fh = h * 0.18f;
    const float x1 = x + thickness;
    dl->AddRectFilledMultiColor(ImVec2(x, y0), ImVec2(x1, y0 + fh), edge_col, edge_col, mid_col, mid_col);
    dl->AddRectFilled(ImVec2(x, y0 + fh), ImVec2(x1, y1 - fh), mid_col);
    dl->AddRectFilledMultiColor(ImVec2(x, y1 - fh), ImVec2(x1, y1), mid_col, mid_col, edge_col, edge_col);
}

void recomp_overlay_hud_draw_pill(ImDrawList *dl, ImFont *font, float font_size, ImVec2 pos,
    const char *label, float s, ImU32 bg_col, ImU32 border_col, ImU32 text_col,
    float pad_x, float pad_y, float rounding, float *out_width)
{
    const ImVec2 sz = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, label);
    const float px = pad_x * s;
    const float py = pad_y * s;
    const float w = sz.x + px * 2.0f;
    const float h = sz.y + py * 2.0f;
    const float r = rounding * s;
    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), bg_col, r);
    dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h), border_col, r, 0, std::max(1.0f, 1.0f * s));
    dl->AddText(font, font_size, ImVec2(pos.x + px, pos.y + py), text_col, label);
    if (out_width != nullptr) *out_width = w;
}
