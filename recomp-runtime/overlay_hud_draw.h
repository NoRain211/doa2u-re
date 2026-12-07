/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_OVERLAY_HUD_DRAW_H
#define DOA2U_RECOMP_OVERLAY_HUD_DRAW_H

#include "overlay_hud.h"
#include "overlay_imgui_panel.h"

#include "imgui.h"

/* Pure layout geometry computed for the DOA6 Frame Data bar, offline Frame
   Meter, and Netplay Data card inside the active game picture rectangle. */
struct RecompOverlayHudRect {
    bool valid = false;
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    float width() const { return x1 - x0; }
    float height() const { return y1 - y0; }
};

struct RecompOverlayHudLayout {
    RecompOverlayHudRect picture; /* active fitted game picture (inside pillarbox/letterbox) */
    RecompOverlayHudRect hud;     /* 16:9 HUD frame on ultrawide, else picture */
    RecompOverlayHudRect skill;   /* DOA6 Skill Info bar */
    RecompOverlayHudRect meter;   /* top offline Frame Meter */
    RecompOverlayHudRect netplay; /* Netplay telemetry card */
    float scale = 1.0f;           /* vertical HUD scale (hud.height() / 720) */
    float font_scale = 1.0f;      /* aspect-clamped font scale to prevent 4:3 overflow */
};

RecompOverlayHudLayout recomp_overlay_hud_compute_layout(
    float window_width, float window_height, float display_aspect,
    bool frame_visible, bool frame_online, bool meter_visible, bool netplay_visible);

/* Shared ImGui 2D drawing primitives used by the Frame Data and Netplay HUDs. */
float recomp_overlay_hud_fit_font_size(ImFont *font, float base_size, float min_ratio,
    float max_width, const char *text, ImVec2 *out_size = nullptr);
void recomp_overlay_hud_draw_shadow_text(ImDrawList *dl, ImFont *font, float font_size,
    ImVec2 pos, ImU32 col, const char *text, float scale);
void recomp_overlay_hud_draw_fitted_text(ImDrawList *dl, ImFont *font, float font_size,
    float row_mid_y, float x, float max_width, ImU32 col, const char *text, float scale);
void recomp_overlay_hud_draw_italic_text(ImDrawList *dl, ImFont *font, float font_size,
    ImVec2 pos, ImU32 col, const char *text, float scale, float skew = 0.20f);
void recomp_overlay_hud_draw_faded_hline(ImDrawList *dl, float x0, float x1, float y,
    float thickness, ImU32 mid_col, ImU32 edge_col, float fade_frac = 0.16f);
void recomp_overlay_hud_draw_faded_vline(ImDrawList *dl, float x, float y0, float y1,
    float thickness, ImU32 mid_col, ImU32 edge_col);
void recomp_overlay_hud_draw_pill(ImDrawList *dl, ImFont *font, float font_size, ImVec2 pos,
    const char *label, float s, ImU32 bg_col, ImU32 border_col, ImU32 text_col,
    float pad_x = 5.0f, float pad_y = 1.6f, float rounding = 2.5f, float *out_width = nullptr);

/* Fight HUD renderers called from overlay_imgui_panel.cpp. */
void recomp_overlay_hud_draw_frame_data(ImDrawList *dl, const RecompOverlayImgui &state,
    const RecompOverlayFrameData &fd, const RecompOverlayHudLayout &layout);
void recomp_overlay_hud_draw_netplay(ImDrawList *dl, const RecompOverlayImgui &state,
    const RecompOverlayNetplayStats &ns, const RecompOverlayHudLayout &layout);

#endif
