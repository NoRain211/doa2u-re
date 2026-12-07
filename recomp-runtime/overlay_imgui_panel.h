/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_OVERLAY_IMGUI_PANEL_H
#define DOA2U_RECOMP_OVERLAY_IMGUI_PANEL_H

#include "overlay_text.h"

#include <cstdint>

struct ImDrawData;
struct ImGuiContext;

/* Shared Dear ImGui lifecycle for the overlay backends: context creation and
   destruction, target-height scaling with 16 px resize hysteresis, timing,
   and panel layout. Each graphics backend supplies only its device/draw calls. */
struct RecompOverlayImgui {
    ImGuiContext *context = nullptr;
    bool ready = false;
    bool failed = false;
    uint32_t styled_height = 0u;
    double last_ms = 0.0;
};

bool recomp_overlay_imgui_has_content(const RecompOverlayText *text);
bool recomp_overlay_imgui_start(RecompOverlayImgui &state, uint32_t height,
    bool (*init_backend)(void *), void *user);
ImDrawData *recomp_overlay_imgui_render(RecompOverlayImgui &state, uint32_t width, uint32_t height,
    const RecompOverlayText *text, void (*invalidate_fonts)(void *), void (*new_frame)(void *),
    void *user);
void recomp_overlay_imgui_shutdown(RecompOverlayImgui &state, void (*shutdown_backend)(void *),
    void *user);

#endif
