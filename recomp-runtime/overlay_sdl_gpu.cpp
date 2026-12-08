/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_sdl_gpu.h"
#include "overlay_hud.h"
#include "overlay_imgui_panel.h"

#include "imgui.h"
#include "backends/imgui_impl_sdlgpu3.h"

#include <SDL3/SDL_error.h>

#include <cstdio>

namespace {

RecompOverlayImgui overlay;
SDL_GPUDevice *owner;
SDL_GPUTextureFormat started_format;

struct SdlGpuInit {
    SDL_GPUDevice *device;
    SDL_GPUTextureFormat format;
};

bool initBackend(void *user)
{
    const auto *init = static_cast<const SdlGpuInit *>(user);
    ImGui_ImplSDLGPU3_InitInfo info{};
    info.Device = init->device;
    info.ColorTargetFormat = init->format;
    info.MSAASamples = SDL_GPU_SAMPLECOUNT_1;
    if (!ImGui_ImplSDLGPU3_Init(&info)) {
        std::fprintf(stderr, "[overlay] ImGui SDL GPU backend failed to start (format=%d): %s\n",
            static_cast<int>(init->format), SDL_GetError());
        return false;
    }
    owner = init->device;
    started_format = init->format;
    return true;
}

void invalidateFonts(void *) { ImGui_ImplSDLGPU3_DestroyFontsTexture(); }
void newFrame(void *) { ImGui_ImplSDLGPU3_NewFrame(); }

void shutdownBackend(void *)
{
    SDL_WaitForGPUIdle(owner);
    ImGui_ImplSDLGPU3_Shutdown();
    owner = nullptr;
}

}  // namespace

void recomp_overlay_sdl_gpu_draw(SDL_GPUDevice *device, SDL_GPUTextureFormat format,
    SDL_GPUCommandBuffer *command_buffer, SDL_GPUTexture *target,
    Uint32 width, Uint32 height, float display_aspect, const RecompOverlayText *text)
{
    if (device == nullptr || command_buffer == nullptr || target == nullptr ||
        width == 0u || height == 0u || text == nullptr ||
        (recomp_overlay_empty(text) && !recomp_overlay_hud_any_visible())) {
        return;
    }
    // ImGui's pipeline is built for one target format: start over when the window's changes.
    if (overlay.ready && format != started_format) recomp_overlay_sdl_gpu_shutdown();
    SdlGpuInit init{device, format};
    if (!recomp_overlay_imgui_start(overlay, height, initBackend, &init)) return;
    ImDrawData *draw_data = recomp_overlay_imgui_render(overlay, width, height, display_aspect, *text,
        invalidateFonts, newFrame, nullptr);
    if (draw_data == nullptr) return;

    Imgui_ImplSDLGPU3_PrepareDrawData(draw_data, command_buffer);
    SDL_GPUColorTargetInfo color{};
    color.texture = target;
    color.load_op = SDL_GPU_LOADOP_LOAD;
    color.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(command_buffer, &color, 1, nullptr);
    if (pass == nullptr) return;
    ImGui_ImplSDLGPU3_RenderDrawData(draw_data, command_buffer, pass);
    SDL_EndGPURenderPass(pass);
}

void recomp_overlay_sdl_gpu_shutdown(void)
{
    recomp_overlay_imgui_shutdown(overlay, shutdownBackend, nullptr);
}
