// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDL_GPU presenter's test hooks. d3d_presenter_sdl_gpu.cpp includes this
   after its internals, whose shader table it uses; it sits in its own file to
   keep that one under public-export.json's file size limit. Hooks only SDL_GPU
   has are declared in d3d_presenter_sdl_gpu_test.h. */
#include "d3d_presenter_sdl_gpu_test.h"

unsigned d3d_backend_draw_shader_count(RecompD3dPresenter *presenter)
{
    // Joining here leaves destroy nothing to join and no compile in flight.
    if (presenter->precompile.joinable()) presenter->precompile.join();
    std::lock_guard<std::mutex> lock(presenter->shader_lock);
    return static_cast<unsigned>(presenter->shaders.size());
}

void d3d_backend_join_precompile(RecompD3dPresenter *presenter)
{
    if (presenter->precompile.joinable()) presenter->precompile.join();
}

void d3d_backend_wait_upscales(RecompD3dPresenter *presenter)
{
    presenter->upscaler.wait();
}

uint32_t d3d_backend_texture_scale(const RecompD3dPresenter *presenter, uint32_t data)
{
    const auto range = presenter->texture_index.equal_range(data);
    return range.first != range.second ? presenter->textures[range.first->second].scale : 0u;
}

uint64_t d3d_backend_upscale_jobs(const RecompD3dPresenter *presenter)
{
    return presenter->upscaler.submitted();
}

bool d3d_backend_hdr_allowed(const RecompD3dPresenter *presenter)
{
    return presenter->hdr.allowed;
}

bool d3d_backend_motion_probe(RecompD3dPresenter *presenter, uint32_t x, uint32_t y, float vector[2])
{
    if (presenter == nullptr || presenter->motion_texture == nullptr ||
        x >= presenter->motion_width || y >= presenter->motion_height) return false;
    SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, 4u, 0};
    SDL_GPUTransferBuffer *download = SDL_CreateGPUTransferBuffer(presenter->device, &info);
    if (download == nullptr) return false;
    flushSegment(presenter);
    SDL_GPUCommandBuffer *commands = commandBuffer(presenter);
    if (SDL_GPUCopyPass *pass = SDL_BeginGPUCopyPass(commands)) {
        const SDL_GPUTextureRegion region{presenter->motion_texture, 0u, 0u, x, y, 0u, 1u, 1u, 1u};
        const SDL_GPUTextureTransferInfo destination{download, 0u, 0u, 0u};
        SDL_DownloadFromGPUTexture(pass, &region, &destination);
        SDL_EndGPUCopyPass(pass);
    }
    bool read = false;
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    presenter->command_buffer = nullptr;
    if (fence != nullptr) {
        SDL_WaitForGPUFences(presenter->device, true, &fence, 1u);
        SDL_ReleaseGPUFence(presenter->device, fence);
        if (const auto *halves = static_cast<const uint16_t *>(
                SDL_MapGPUTransferBuffer(presenter->device, download, false))) {
            vector[0] = recomp_motion_half(halves[0]);
            vector[1] = recomp_motion_half(halves[1]);
            SDL_UnmapGPUTransferBuffer(presenter->device, download);
            read = true;
        }
    }
    SDL_ReleaseGPUTransferBuffer(presenter->device, download);
    return read;
}

void d3d_backend_replay_counts(uint64_t counts[5])
{
    static_assert(kReplayCounts == 5u, "d3d_backend_replay_counts reports the five replay counters");
    for (unsigned i = 0u; i < kReplayCounts; ++i) counts[i] = replay_totals[i].load(std::memory_order_relaxed);
}
