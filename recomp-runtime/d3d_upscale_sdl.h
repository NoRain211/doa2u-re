// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDL_GPU presenter's xBRZ copy swap, included inside its anonymous
   namespace after the helpers it reuses. */
#ifndef DOA2U_RECOMP_D3D_UPSCALE_SDL_H
#define DOA2U_RECOMP_D3D_UPSCALE_SDL_H

/* Swaps in a texture's xBRZ copy once the upscaler has drawn it. The copy keeps
   a mip chain, so art drawn smaller than it stays smooth. */
void swapUpscaled(RecompD3dPresenter *presenter, TextureEntry &entry)
{
    std::vector<uint8_t> larger;
    try {
        if (!presenter->upscaler.take(entry.upscale_job, larger)) return;
    } catch (const std::bad_alloc &) {
        entry.upscale_job = 0u;
        return;
    }
    entry.upscale_job = 0u;
    const uint32_t width = entry.width * entry.scale, height = entry.height * entry.scale;
    SDL_GPUTexture *texture = larger.empty() ? nullptr : createTexture(presenter, SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
        width, height, 1u, mipLevels(width, height));
    if (texture == nullptr) return;
    if (!uploadTexture(presenter, texture, larger.data(), static_cast<uint32_t>(larger.size()), 0u, width, height)) {
        SDL_ReleaseGPUTexture(presenter->device, texture);
        return;
    }
    SDL_GenerateMipmapsForGPUTexture(commandBuffer(presenter), texture);
    retireTexture(presenter, entry.texture);  // deferred by RetireGuard while submitDraw/queued draws still sample it
    entry.texture = texture;
}

#endif
