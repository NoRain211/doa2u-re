/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_d3d11.h"
#include "overlay_hud.h"
#include "overlay_imgui_panel.h"

#include "imgui.h"
#include "backends/imgui_impl_dx11.h"

#include <cstdio>

namespace {

RecompOverlayImgui overlay;

struct D3D11Init {
    ID3D11Device *device;
    ID3D11DeviceContext *context;
};

bool initBackend(void *user)
{
    const auto *init = static_cast<const D3D11Init *>(user);
    if (!ImGui_ImplDX11_Init(init->device, init->context)) {
        std::fprintf(stderr, "[overlay] ImGui D3D11 backend failed to start\n");
        return false;
    }
    return true;
}

void invalidateFonts(void *) { ImGui_ImplDX11_InvalidateDeviceObjects(); }
void newFrame(void *) { ImGui_ImplDX11_NewFrame(); }
void shutdownBackend(void *) { ImGui_ImplDX11_Shutdown(); }

}  // namespace

void recomp_overlay_d3d11_draw(ID3D11Device *device, ID3D11DeviceContext *context,
    ID3D11RenderTargetView *target, UINT width, UINT height, float display_aspect,
    const RecompOverlayText *text)
{
    if (device == nullptr || context == nullptr || target == nullptr ||
        width == 0u || height == 0u || text == nullptr ||
        (recomp_overlay_empty(text) && !recomp_overlay_hud_any_visible())) {
        return;
    }
    D3D11Init init{device, context};
    if (!recomp_overlay_imgui_start(overlay, height, initBackend, &init)) return;
    ImDrawData *draw_data = recomp_overlay_imgui_render(overlay, width, height, display_aspect, *text,
        invalidateFonts, newFrame, nullptr);
    if (draw_data == nullptr) return;

    const D3D11_VIEWPORT viewport = {0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    context->OMSetRenderTargets(1u, &target, nullptr);
    context->RSSetViewports(1u, &viewport);
    ImGui_ImplDX11_RenderDrawData(draw_data);
}

void recomp_overlay_d3d11_shutdown(void)
{
    recomp_overlay_imgui_shutdown(overlay, shutdownBackend, nullptr);
}
