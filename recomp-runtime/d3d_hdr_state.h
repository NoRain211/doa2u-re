// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DOA2U_RECOMP_D3D_HDR_STATE_H
#define DOA2U_RECOMP_D3D_HDR_STATE_H

#include <SDL3/SDL_gpu.h>

#include <cstdint>

/* What the SDL_GPU presenter keeps for d3d_hdr_sdl.h's scRGB present. */
struct HdrPresent {
    SDL_GPUSwapchainComposition composition = SDL_GPU_SWAPCHAINCOMPOSITION_SDR;
    SDL_GPUTextureFormat window_format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;  // the SDR swapchain's
    bool allowed = false;  // Vulkan, unless RECOMP_D3D_HDR=0
    bool changed = false;  // SDL reported the window's HDR state or display changing
    float white = 1.0f;    // the window's SDR white level, in scRGB
    SDL_GPUGraphicsPipeline *pipeline = nullptr;
    SDL_GPUTexture *image = nullptr;  // the 8-bit window picture, at the swapchain's size
    uint32_t image_width = 0u, image_height = 0u;
};

#endif
