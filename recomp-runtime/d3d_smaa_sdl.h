// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDL_GPU presenter's SMAA passes, included inside its anonymous
   namespace after the helpers they reuse. */
#ifndef DOA2U_RECOMP_D3D_SMAA_SDL_H
#define DOA2U_RECOMP_D3D_SMAA_SDL_H

void releaseSmaa(RecompD3dPresenter *presenter)
{
    for (SDL_GPUGraphicsPipeline *&pipeline : presenter->smaa_pipelines) {
        if (pipeline != nullptr) SDL_ReleaseGPUGraphicsPipeline(presenter->device, pipeline);
        pipeline = nullptr;
    }
    for (SDL_GPUTexture *&texture : presenter->smaa_textures) {
        if (texture != nullptr) SDL_ReleaseGPUTexture(presenter->device, texture);
        texture = nullptr;
    }
    if (presenter->smaa_stencil != nullptr) SDL_ReleaseGPUTexture(presenter->device, presenter->smaa_stencil);
    presenter->smaa_stencil = nullptr;
    presenter->smaa_stencil_format = SDL_GPU_TEXTUREFORMAT_INVALID;
}

/* SMAA 1x (iryoku/smaa, ultra preset) on the final resolved image, from the
   same HLSL as the Direct3D 11 presenter. Textures 0-4 are color, edges,
   area, search and weights; slots 0 and 1 also carry the linear and point
   samplers the shader names. */
bool createSmaa(RecompD3dPresenter *presenter)
{
#ifdef RECOMP_SMAA
    const uint32_t width = mainWidth(presenter), height = mainHeight(presenter);
    std::string source;
    std::vector<std::string> defines;
    d3d_backend_smaa_source(width, height, source, defines);
    static const char *const passes[3] = {"edges", "weights", "blend"};
    const SDL_GPUTextureFormat formats[3] = {SDL_GPU_TEXTUREFORMAT_R8G8_UNORM,
        SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM};
    /* Edges keep the pixels they find an edge in, as stencil 1; weights then
       shades only those. With no stencil format both run unmasked. */
    presenter->smaa_stencil_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    for (const SDL_GPUTextureFormat fmt : {SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT,
            SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT}) {
        if (!SDL_GPUTextureSupportsFormat(presenter->device, fmt, SDL_GPU_TEXTURETYPE_2D,
                SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET)) continue;
        presenter->smaa_stencil = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, fmt,
            SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET, width, height);
        presenter->smaa_stencil_format = presenter->smaa_stencil != nullptr ? fmt : SDL_GPU_TEXTUREFORMAT_INVALID;
        if (presenter->smaa_stencil != nullptr) break;
    }
    const SDL_GPUTextureFormat stencil = presenter->smaa_stencil_format;
    const auto stencilState = [](SDL_GPUStencilOp pass_op, SDL_GPUCompareOp compare, uint8_t write_mask) {
        SDL_GPUStencilOpState face{};
        face.fail_op = SDL_GPU_STENCILOP_KEEP;
        face.pass_op = pass_op;
        face.depth_fail_op = SDL_GPU_STENCILOP_KEEP;
        face.compare_op = compare;
        SDL_GPUDepthStencilState state{};
        state.compare_op = SDL_GPU_COMPAREOP_ALWAYS;  // depth test is off
        state.front_stencil_state = face;
        state.back_stencil_state = face;
        state.compare_mask = 0xffu;
        state.write_mask = write_mask;
        state.enable_stencil_test = true;
        return state;
    };
    const SDL_GPUDepthStencilState edges_stencil = stencilState(SDL_GPU_STENCILOP_REPLACE, SDL_GPU_COMPAREOP_ALWAYS, 0xffu);
    const SDL_GPUDepthStencilState weights_stencil = stencilState(SDL_GPU_STENCILOP_KEEP, SDL_GPU_COMPAREOP_EQUAL, 0u);
    const SDL_GPUDepthStencilState *const stencil_states[3] = {&edges_stencil, &weights_stencil, nullptr};
    bool ready = true;
    for (unsigned pass = 0u; pass < 3u && ready; ++pass) {
        const std::string vs = std::string("vs_") + passes[pass];
        const std::string ps = std::string("ps_") + passes[pass];
        presenter->smaa_pipelines[pass] = createFullscreenPipeline(presenter, source, 5u, pass == 2u ? 1u : 0u,
            formats[pass], nullptr, SDL_GPU_SAMPLECOUNT_1, defines, vs.c_str(), ps.c_str(),
            pass < 2u ? stencil : SDL_GPU_TEXTUREFORMAT_INVALID, stencil_states[pass]);
        ready = presenter->smaa_pipelines[pass] != nullptr;
    }
    const SDL_GPUTextureUsageFlags target = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    if (ready) {
        auto &textures = presenter->smaa_textures;
        textures[0] = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, formats[0], target, width, height);
        textures[1] = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREFORMAT_R8G8_UNORM,
            SDL_GPU_TEXTUREUSAGE_SAMPLER, AREATEX_WIDTH, AREATEX_HEIGHT);
        textures[2] = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREFORMAT_R8_UNORM,
            SDL_GPU_TEXTUREUSAGE_SAMPLER, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT);
        textures[3] = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, formats[1], target, width, height);
        textures[4] = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, formats[2], target, width, height);
        for (SDL_GPUTexture *texture : textures) ready &= texture != nullptr;
        ready = ready &&
            uploadTexture(presenter, textures[1], areaTexBytes, sizeof areaTexBytes, 0u, AREATEX_WIDTH,
                AREATEX_HEIGHT, 1u, AREATEX_PITCH / 2u) &&
            uploadTexture(presenter, textures[2], searchTexBytes, sizeof searchTexBytes, 0u, SEARCHTEX_WIDTH,
                SEARCHTEX_HEIGHT, 1u, SEARCHTEX_PITCH);
    }
    if (!ready) {
        std::fprintf(stderr, "recomp d3d presenter: smaa unavailable: %s\n", SDL_GetError());
        releaseSmaa(presenter);
        return false;
    }
    std::fprintf(stderr, "recomp d3d presenter: smaa ultra %ux%u%s\n", width, height,
        presenter->smaa_stencil != nullptr ? " (stencil)" : "");
    return true;
#else
    (void)presenter;
    return false;
#endif
}

/* Runs SMAA's three passes over the resolved back buffer into its output,
   optionally applying the gamma ramp in-register on pass 3 (skipping applyGamma). */
SDL_GPUTexture *runSmaa(RecompD3dPresenter *presenter, SDL_GPUCommandBuffer *commands, SDL_GPUTexture *color,
    bool apply_gamma = false)
{
    auto &textures = presenter->smaa_textures;
    SDL_GPUTexture *const targets[3] = {textures[0], textures[3], textures[4]};
    for (unsigned pass = 0u; pass < 3u; ++pass) {
        SDL_GPUColorTargetInfo target{};
        target.texture = targets[pass];
        target.load_op = pass < 2u ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_DONT_CARE;
        target.store_op = SDL_GPU_STOREOP_STORE;
        /* Edges clear the stencil and mark the pixels they keep; weights shades only those. */
        SDL_GPUDepthStencilTargetInfo stencil{};
        const bool masked = pass < 2u && presenter->smaa_stencil != nullptr;
        if (masked) {
            stencil.texture = presenter->smaa_stencil;
            stencil.load_op = SDL_GPU_LOADOP_DONT_CARE;
            stencil.store_op = SDL_GPU_STOREOP_DONT_CARE;
            stencil.stencil_load_op = pass == 0u ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
            stencil.stencil_store_op = pass == 0u ? SDL_GPU_STOREOP_STORE : SDL_GPU_STOREOP_DONT_CARE;
            stencil.clear_stencil = 0u;
        }
        SDL_GPURenderPass *render = SDL_BeginGPURenderPass(commands, &target, 1, masked ? &stencil : nullptr);
        if (render == nullptr) return color;
        if (masked) SDL_SetGPUStencilReference(render, 1u);
        // Never sample the target being drawn: unused slots get the white texture.
        const SDL_GPUTextureSamplerBinding bindings[5] = {
            {color, presenter->filter_sampler},
            {pass == 1u ? textures[0] : presenter->white_texture, presenter->point_sampler},
            {textures[1], presenter->filter_sampler},
            {textures[2], presenter->point_sampler},
            {pass == 2u ? textures[3] : presenter->white_texture, presenter->filter_sampler}};
        SDL_BindGPUGraphicsPipeline(render, presenter->smaa_pipelines[pass]);
        SDL_BindGPUFragmentSamplers(render, 0u, bindings, 5u);
        if (pass == 2u) {
            const RecompOutputPass constants = recomp_output_pass(presenter->gamma_ramp, apply_gamma,
                0.0f, mainWidth(presenter), mainHeight(presenter));
            SDL_PushGPUFragmentUniformData(commands, 0u, &constants, sizeof constants);
        }
        SDL_DrawGPUPrimitives(render, 3u, 1u, 0u, 0u);
        SDL_EndGPURenderPass(render);
    }
    return textures[4];
}

#endif
