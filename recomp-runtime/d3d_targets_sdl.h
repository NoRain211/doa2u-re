// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDL_GPU presenter's render targets: the main target, offscreen
   colour and depth targets and their MSAA, included inside its anonymous
   namespace after the helpers they reuse. */
#ifndef DOA2U_RECOMP_D3D_TARGETS_SDL_H
#define DOA2U_RECOMP_D3D_TARGETS_SDL_H

RecompD3dPresenterError lookupDepthTarget(RecompD3dPresenter *presenter,
    const RecompD3dPresenterTarget &target, uint32_t color_width, uint32_t color_height,
    uint32_t host_width, uint32_t host_height, SDL_GPUTexture *&texture)
{
    texture = nullptr;
    if (target.no_depth) return RECOMP_D3D_PRESENTER_OK;
    const RecompD3dTextureDesc &desc = target.depth;
    const uint32_t width = target.custom_depth ? desc.width : presenter->config.width;
    const uint32_t height = target.custom_depth ? desc.height : presenter->config.height;
    if (width != color_width || height != color_height) {
        std::fprintf(stderr,
            "recomp d3d presenter: target size mismatch "
            "color=0x%08X fmt=0x%02X size=%ux%u "
            "depth=0x%08X fmt=0x%02X size=%ux%u custom_depth=%d\n",
            target.color.data, target.color.format_byte, color_width, color_height,
            desc.data, desc.format_byte, width, height, target.custom_depth ? 1 : 0);
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (!target.custom_depth) {
        texture = presenter->main_depth;
        return RECOMP_D3D_PRESENTER_OK;
    }
    if (!desc.depth || desc.data == 0u || width == 0u || height == 0u ||
        width > kMaxTextureSize || height > kMaxTextureSize ||
        (desc.format_byte != 0x2au && desc.format_byte != 0x2eu)) {
        std::fprintf(stderr,
            "recomp d3d presenter: unsupported depth target data=0x%08X "
            "fmt=0x%02X size=%ux%u depth=%d\n",
            desc.data, desc.format_byte, width, height, desc.depth ? 1 : 0);
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    /* A custom depth bound with the main target must match its host size and samples. */
    const bool host_main = color_width == presenter->config.width &&
        color_height == presenter->config.height &&
        (presenter->scale != 1.0f || presenter->msaa_count > 1u);
    const SDL_GPUSampleCount samples = host_main ? presenter->msaa : SDL_GPU_SAMPLECOUNT_1;
    for (const DepthTargetEntry &entry : presenter->depth_targets) {
        if (entry.desc.data == desc.data && entry.desc.format_byte == desc.format_byte &&
            entry.desc.width == width && entry.desc.height == height &&
            entry.host_main == host_main && entry.host_width == host_width) {
            texture = entry.texture;
            return RECOMP_D3D_PRESENTER_OK;
        }
    }
    // Like the main color target, a main-sized depth is outside the offscreen budget.
    const uint64_t bytes = host_main ? 0u : static_cast<uint64_t>(width) * height * 4u * sampleCount(samples);
    if (bytes > kTargetByteLimit - presenter->target_bytes) {
        std::fprintf(stderr, "recomp d3d presenter: target memory budget exhausted\n");
        return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    }
    texture = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, presenter->depth_format,
        SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET, host_width, host_height, 1u, 1u, samples);
    if (texture == nullptr) {
        std::fprintf(stderr,
            "recomp d3d presenter: depth target create failed data=0x%08X fmt=0x%02X size=%ux%u: %s\n",
            desc.data, desc.format_byte, width, height, SDL_GetError());
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    presenter->depth_targets.push_back({desc, texture, host_main, bytes, host_width});
    presenter->target_bytes += bytes;
    std::fprintf(stderr, "recomp d3d presenter: depth target data=0x%08X fmt=0x%02X size=%ux%u\n",
        desc.data, desc.format_byte, host_width, host_height);
    return RECOMP_D3D_PRESENTER_OK;
}

void releaseColorTarget(RecompD3dPresenter *presenter, SDL_GPUTexture *&render, SDL_GPUTexture *&resolve)
{
    if (resolve != nullptr && resolve != render) SDL_ReleaseGPUTexture(presenter->device, resolve);
    if (render != nullptr) SDL_ReleaseGPUTexture(presenter->device, render);
    render = resolve = nullptr;
}

/* A colour target and, when multisampled, the texture it resolves to (the
   target itself otherwise). False, keeping neither, when one fails. */
bool createColorTarget(RecompD3dPresenter *presenter, uint32_t width, uint32_t height,
    SDL_GPUSampleCount samples, SDL_GPUTexture *&render, SDL_GPUTexture *&resolve, float clear_alpha = 0.0f)
{
    const bool multisampled = samples != SDL_GPU_SAMPLECOUNT_1;
    render = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | (multisampled ? 0u : SDL_GPU_TEXTUREUSAGE_SAMPLER),
        width, height, 1u, 1u, samples, clear_alpha);
    resolve = !multisampled ? render : createTexture(presenter, SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        width, height);
    if (render != nullptr && resolve != nullptr) return true;
    releaseColorTarget(presenter, render, resolve);
    return false;
}

/* The main colour target, its resolve and its depth. */
bool createMainTargets(RecompD3dPresenter *presenter, uint32_t width, uint32_t height, SDL_GPUSampleCount msaa,
    SDL_GPUTexture *&color, SDL_GPUTexture *&resolve, SDL_GPUTexture *&depth)
{
    depth = nullptr;
    // The X8R8G8B8 back buffer clears with alpha 1 (recomp_d3d8_submit); its colour varies.
    if (!createColorTarget(presenter, width, height, msaa, color, resolve, 1.0f)) return false;
    // Ambient occlusion samples the depth, which needs a single sample to bind.
    depth = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, presenter->depth_format,
        SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET |
            (msaa == SDL_GPU_SAMPLECOUNT_1 ? SDL_GPU_TEXTUREUSAGE_SAMPLER : 0u),
        width, height, 1u, 1u, msaa);
    if (depth != nullptr) return true;
    releaseColorTarget(presenter, color, resolve);
    return false;
}

/* The samples of an offscreen colour target. Full-frame targets match the
   main depth's dimensions and samples only when bound with depth; depthless
   full-frame targets (post-process / back-buffer snapshots) stay 1x to avoid
   wasted 4K MSAA storage and resolves. */
SDL_GPUSampleCount targetSamples(const RecompD3dPresenter *presenter, bool host_main, bool uses_depth)
{
    return host_main && uses_depth ? presenter->msaa : SDL_GPU_SAMPLECOUNT_1;
}

/* Moves a colour clear queued for old_texture onto new_texture. False when none was queued. */
bool retargetPendingClear(RecompD3dPresenter *presenter, SDL_GPUTexture *old_texture, SDL_GPUTexture *new_texture)
{
    for (auto &clear : presenter->pending_color_clears) {
        if (clear.texture == old_texture) {
            clear.texture = new_texture;
            return true;
        }
    }
    return false;
}

void releaseMsaaCopy(RecompD3dPresenter *presenter)
{
    if (presenter->msaa_copy_pipeline != nullptr) {
        SDL_ReleaseGPUGraphicsPipeline(presenter->device, presenter->msaa_copy_pipeline);
        presenter->msaa_copy_pipeline = nullptr;
    }
    presenter->msaa_copy_samples = SDL_GPU_SAMPLECOUNT_1;
    presenter->msaa_copy_failed = false;
}

/* Copies a 1x target into all samples of a newly upgraded MSAA target and its
   resolve texture so a subsequent LOADOP_LOAD segment preserves old pixels.
   False, writing neither, when the copy pass is unavailable. */
bool seedMsaaTarget(RecompD3dPresenter *presenter, SDL_GPUTexture *source,
    SDL_GPUTexture *render, SDL_GPUTexture *resolve)
{
    if (presenter->msaa_copy_samples != presenter->msaa) releaseMsaaCopy(presenter);
    if (presenter->msaa_copy_failed) return false;
    if (presenter->msaa_copy_pipeline == nullptr) {
        static const char kMsaaCopy[] =
            "[[vk::binding(0, 2)]] Texture2D<float4> src_tex : register(t0);\n"
            "[[vk::binding(0, 2)]] SamplerState src_smp : register(s0);\n"
            RECOMP_FULLSCREEN_TRIANGLE_VS
            "float4 ps_main(float4 p : SV_Position) : SV_Target { return src_tex.Load(int3(int2(p.xy), 0)); }\n";
        presenter->msaa_copy_pipeline = createFullscreenPipeline(presenter, kMsaaCopy, 1u, 0u,
            SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, nullptr, presenter->msaa);
        presenter->msaa_copy_samples = presenter->msaa;
        if (presenter->msaa_copy_pipeline == nullptr) {
            presenter->msaa_copy_failed = true;
            return false;
        }
    }
    SDL_GPUCommandBuffer *commands = commandBuffer(presenter);
    if (commands == nullptr) return false;
    SDL_GPUColorTargetInfo color{};
    color.texture = render;
    color.resolve_texture = resolve;
    color.load_op = SDL_GPU_LOADOP_DONT_CARE;
    color.store_op = SDL_GPU_STOREOP_RESOLVE_AND_STORE;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &color, 1u, nullptr);
    if (pass == nullptr) return false;
    SDL_BindGPUGraphicsPipeline(pass, presenter->msaa_copy_pipeline);
    const SDL_GPUTextureSamplerBinding binding{source, presenter->point_sampler};
    SDL_BindGPUFragmentSamplers(pass, 0u, &binding, 1u);
    SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
    SDL_EndGPURenderPass(pass);
    return true;
}

/* A target that started depthless at 1x and is now bound with main-sized
   depth: its colour moves to MSAA textures, keeping its picture or the clear
   queued for it. The depth it is bound with is multisampled, so a target
   that cannot be seeded fails the bind and stays 1x, never left undefined. */
RecompD3dPresenterError upgradeTargetMsaa(RecompD3dPresenter *presenter, RenderTargetEntry &entry)
{
    if (presenter->segment.color == entry.render) flushSegment(presenter);
    SDL_GPUTexture *render = nullptr, *resolve = nullptr;
    if (!createColorTarget(presenter, entry.host_width, entry.host_height, presenter->msaa, render, resolve)) {
        std::fprintf(stderr, "recomp d3d presenter: render target msaa upgrade failed data=0x%08X: %s\n",
            entry.desc.data, SDL_GetError());
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    const bool retargeted = retargetPendingClear(presenter, entry.render, render);
    if (!retargeted && !seedMsaaTarget(presenter, entry.resolve, render, resolve)) {
        std::fprintf(stderr, "recomp d3d presenter: render target msaa upgrade cannot copy data=0x%08X: %s\n",
            entry.desc.data, SDL_GetError());
        releaseColorTarget(presenter, render, resolve);
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    if (entry.resolve != nullptr && entry.resolve != entry.render) retireTexture(presenter, entry.resolve);
    if (entry.render != nullptr) retireTexture(presenter, entry.render);
    entry.render = render;
    entry.resolve = resolve;
    entry.multisampled = true;
    entry.samples = presenter->msaa;
    entry.resolved = !retargeted;
    entry.draw_logged = false;
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError bindTarget(RecompD3dPresenter *presenter,
    const RecompD3dPresenterTarget &target, BoundTarget &bound)
{
    bound = {};
    bound.color = presenter->main_color;
    uint32_t width = presenter->config.width, height = presenter->config.height;
    uint32_t host_width = mainWidth(presenter), host_height = mainHeight(presenter);

    if (target.offscreen) {
        const RecompD3dTextureDesc &desc = target.color;
        if (desc.depth || desc.data == 0u || desc.width == 0u || desc.height == 0u ||
            desc.width > kMaxTextureSize || desc.height > kMaxTextureSize ||
            (desc.format_byte != RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8 && desc.format_byte != 0x07u &&
             desc.format_byte != 0x12u)) {
            std::fprintf(stderr,
                "recomp d3d presenter: unsupported target data=0x%08X fmt=0x%02X size=%ux%u no_depth=%d\n",
                desc.data, desc.format_byte, desc.width, desc.height, target.no_depth ? 1 : 0);
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
        const bool host_main = desc.width == width && desc.height == height;
        const SDL_GPUSampleCount samples = targetSamples(presenter, host_main, !target.no_depth);
        RenderTargetEntry *entry = findRenderTarget(presenter, desc);
        if (entry == nullptr) {
            const bool scaled = !host_main && target.custom_depth;
            host_width = scaled ? scaledSize(presenter, desc.width) : host_main ? host_width : desc.width;
            host_height = scaled ? scaledSize(presenter, desc.height) : host_main ? host_height : desc.height;
            // Budget guest storage, as with main-sized depth; quality must not reduce capacity.
            const uint64_t bytes = static_cast<uint64_t>(desc.width) * desc.height * 4u;
            if (bytes > kTargetByteLimit - presenter->target_bytes) {
                std::fprintf(stderr, "recomp d3d presenter: target memory budget exhausted\n");
                return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
            }
            RenderTargetEntry created{};
            created.desc = desc;
            created.multisampled = samples != SDL_GPU_SAMPLECOUNT_1;
            created.samples = samples;
            created.bytes = bytes;
            created.host_width = host_width;
            created.host_height = host_height;
            created.scaled = scaled;
            created.uses_depth = !target.no_depth;
            if (!createColorTarget(presenter, host_width, host_height, samples, created.render, created.resolve)) {
                std::fprintf(stderr,
                    "recomp d3d presenter: render target create failed data=0x%08X fmt=0x%02X size=%ux%u: %s\n",
                    desc.data, desc.format_byte, desc.width, desc.height, SDL_GetError());
                return RECOMP_D3D_PRESENTER_HOST_FAILURE;
            }
            presenter->render_targets.push_back(created);
            presenter->target_bytes += bytes;
            ++presenter->resource_generation;  // a cached draw may sample this address
            entry = &presenter->render_targets.back();
            // X8R8G8B8 samples alpha as 1, even before the guest's first clear.
            if (desc.format_byte == 0x07u) {
                const SDL_FColor opaque = {0.0f, 0.0f, 0.0f, 1.0f};
                queueColorClear(presenter, entry->render, opaque);
            }
            std::fprintf(stderr, "recomp d3d presenter: render target data=0x%08X fmt=0x%02X size=%ux%u\n",
                desc.data, desc.format_byte, desc.width, desc.height);
        } else {
            if (!target.no_depth) entry->uses_depth = true;
            if (samples != SDL_GPU_SAMPLECOUNT_1 && !entry->multisampled) {
                const RecompD3dPresenterError upgraded = upgradeTargetMsaa(presenter, *entry);
                if (upgraded != RECOMP_D3D_PRESENTER_OK) return upgraded;
            }
        }
        bound.color = entry->render;
        bound.entry = entry;
        width = desc.width;
        height = desc.height;
        host_width = entry->host_width;
        host_height = entry->host_height;
    }
    const RecompD3dPresenterError depth = lookupDepthTarget(presenter, target, width, height,
        host_width, host_height, bound.depth);
    if (depth != RECOMP_D3D_PRESENTER_OK) return depth;
    bound.guest_width = width;
    bound.guest_height = height;
    bound.host_width = host_width;
    bound.host_height = host_height;
    bound.samples = target.offscreen ? bound.entry->samples : presenter->msaa;
    bound.scale_x = static_cast<float>(host_width) / width;
    bound.scale_y = static_cast<float>(host_height) / height;
    return RECOMP_D3D_PRESENTER_OK;
}

#endif
