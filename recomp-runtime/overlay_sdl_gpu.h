/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_OVERLAY_SDL_GPU_H
#define DOA2U_RECOMP_OVERLAY_SDL_GPU_H

#include <SDL3/SDL_gpu.h>

#include "overlay_text.h"

/* Draws the runtime's overlay text (overlay_text.h) and the Skill Info and
   Netplay HUDs (overlay_hud.h) with Dear ImGui into a colour target of the
   given format, after the game's frame. Created on first use and again when
   the format changes; nothing is drawn while the overlay is empty and no HUD
   is visible. display_aspect is the game picture's width / height, which the
   HUD is placed within. */
void recomp_overlay_sdl_gpu_draw(SDL_GPUDevice *device, SDL_GPUTextureFormat format,
    SDL_GPUCommandBuffer *command_buffer, SDL_GPUTexture *target,
    Uint32 width, Uint32 height, float display_aspect, const RecompOverlayText *text);
void recomp_overlay_sdl_gpu_shutdown(void);

#endif
